#pragma once
// The journal pipeline: the sequencer hands sealed-to-be records to a dedicated journal
// thread through a lock-free queue and never waits for the disk. The journal thread commits
// whatever has accumulated (group commit), advances durable_seq, and mirrors the now-durable
// records into a shared-memory ring that the hot standby tails.
//
// Output gate ("external synchrony"): the engine publishes a message's results only once
// durable_seq has passed its sequence number, so no client ever observes an effect that a
// crash could undo - without making the sequencer itself wait on I/O.

#include "kx/journal/journal.hpp"
#include "kx/win/shared_section.hpp"
#include "kx/win/sync.hpp"

#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace kx::journal {

// Bounded single-producer / single-consumer queue for one process.
template <class T>
class SpscQueue {
public:
    explicit SpscQueue(std::size_t capacity_pow2) : buf_(capacity_pow2), mask_(capacity_pow2 - 1) {}

    bool push(const T& v) noexcept {
        const u64 h = head_.load(std::memory_order_relaxed);
        if (h - cached_tail_ == buf_.size()) {
            cached_tail_ = tail_.load(std::memory_order_acquire);
            if (h - cached_tail_ == buf_.size()) {
                return false;
            }
        }
        buf_[h & mask_] = v;
        head_.store(h + 1, std::memory_order_release);
        return true;
    }
    std::size_t pop(T* out, std::size_t max) noexcept {
        const u64 t = tail_.load(std::memory_order_relaxed);
        const u64 h = head_.load(std::memory_order_acquire);
        const std::size_t n = static_cast<std::size_t>(std::min<u64>(h - t, max));
        for (std::size_t i = 0; i < n; ++i) {
            out[i] = buf_[(t + i) & mask_];
        }
        tail_.store(t + n, std::memory_order_release);
        return n;
    }
    std::size_t size() const noexcept {
        return static_cast<std::size_t>(head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire));
    }

private:
    std::vector<T> buf_;
    u64 mask_;
    alignas(64) std::atomic<u64> head_{0};
    u64 cached_tail_{0};
    alignas(64) std::atomic<u64> tail_{0};
};

// ----------------------------------------------------------------------------- replica ring

inline constexpr u64 kJringMagic = 0x474E'4952'4A58'4B01ULL;

struct alignas(64) JringHeader {
    u64 magic{0};
    u32 capacity{0};
    u32 pad{0};
    alignas(64) std::atomic<u64> last_seq{0};      // newest durable record published
    std::atomic<u64> primary_pid{0};
    std::atomic<u64> primary_epoch{0};
    alignas(64) std::atomic<u32> reader_waiting{0};
    std::atomic<u64> reader_seq{0};                // how far the replica has applied
    std::atomic<u64> reader_checkpoint_seq{0};
    std::atomic<u64> reader_state_hash{0};
};

struct alignas(64) JringCell {
    std::atomic<u64> stamp{0};  // 2*seq+1 writing, 2*seq+2 complete
    u64 pad[7]{};
    JournalRecord rec;
};
static_assert(sizeof(JringCell) == 256);

std::string jring_event_name(std::string_view inst);

class JournalRing {
public:
    static std::size_t bytes_for(u32 capacity) noexcept {
        return sizeof(JringHeader) + static_cast<std::size_t>(capacity) * sizeof(JringCell);
    }
    // Writer side (the primary): creates or reformats the section.
    static JournalRing create(std::string_view inst, u32 capacity);
    // Reader side (the replica).
    static JournalRing open(std::string_view inst);

    void publish(const JournalRecord* recs, std::size_t n) noexcept;
    void wake_reader();

    enum class Read { Ok, NotYet, Overrun };
    // Copies record 'seq' if it is still in the ring.
    Read read(u64 seq, JournalRecord& out) const noexcept;
    bool wait(u64 seq, u32 timeout_ms);

    JringHeader& header() const noexcept { return *hdr_; }
    explicit operator bool() const noexcept { return hdr_ != nullptr; }

private:
    kx::win::SharedSection section_;
    JringHeader* hdr_{nullptr};
    JringCell* cells_{nullptr};
    u64 mask_{0};
    kx::win::Event event_;
};

// ----------------------------------------------------------------------------- pipeline

struct PipelineStats {
    std::atomic<u64> records{0};
    std::atomic<u64> commits{0};
    std::atomic<u64> bytes{0};
    std::atomic<u64> group_total{0};
    std::atomic<u64> flush_p50_ns{0};
    std::atomic<u64> flush_p99_ns{0};
    std::atomic<u64> flush_max_ns{0};
    std::atomic<u64> queue_full{0};
};

class JournalPipeline {
public:
    // on_durable runs on the journal thread after each commit (the engine rings its doorbell).
    JournalPipeline(WriterOptions opts, u64 next_seq, const core::Digest256& chain, JournalRing* ring,
                    std::function<void()> on_durable);
    ~JournalPipeline();
    JournalPipeline(const JournalPipeline&) = delete;
    JournalPipeline& operator=(const JournalPipeline&) = delete;

    // Sequencer thread. Spins briefly if the queue is full (the disk is behind).
    void submit(const JournalRecord& r);
    u64 durable_seq() const noexcept { return durable_.load(std::memory_order_acquire); }
    u64 submitted_seq() const noexcept { return submitted_; }
    const PipelineStats& stats() const noexcept { return stats_; }
    core::Digest256 chain() const;
    Durability durability() const noexcept { return durability_; }
    // Blocks until everything submitted is durable (shutdown, checkpoints, tests).
    void drain();
    void stop();

private:
    void run();

    Durability durability_;
    std::unique_ptr<SegmentWriter> writer_;
    JournalRing* ring_;
    std::function<void()> on_durable_;
    SpscQueue<JournalRecord> queue_;
    std::atomic<u64> durable_{0};
    u64 submitted_{0};
    std::atomic<u32> journal_waiting_{0};
    kx::win::Event wake_;
    std::atomic<bool> stop_{false};
    PipelineStats stats_;
    mutable std::atomic<u32> chain_lock_{0};
    core::Digest256 chain_copy_{};
    std::thread thread_;
};

}  // namespace kx::journal
