#pragma once
// Broadcast ring: one writer, any number of readers, and the writer never waits for anyone.
//
// Every slot carries its own sequence stamp (a per-slot seqlock). A reader at position n
// checks that slot n % capacity is stamped for n; if the stamp is newer, the writer has lapped
// it and the reader learns exactly how many messages it lost (it then resynchronises from the
// market-data pages, like a TCP receiver after a gap). A slow reader therefore costs the
// exchange nothing - the opposite of a socket send buffer that fills and blocks the sender.
//
// Readers that run dry park on their own named Event; they announce it in a reader table in
// the header so the writer signals only readers that are actually asleep.

#include "kx/schema/messages.hpp"
#include "kx/win/sync.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace kx::ipc {

using schema::Slot;

inline constexpr std::uint32_t kMaxBroadcastReaders = 16;
inline constexpr std::uint64_t kBroadcastMagic = 0x5453'4143'4258'4B01ULL;

struct alignas(64) BroadcastReaderSlot {
    std::atomic<std::uint32_t> state{0};    // 0 free, 1 active
    std::atomic<std::uint32_t> waiting{0};  // parked on its event
    std::uint32_t generation{0};
    std::uint32_t pid{0};
    std::atomic<std::uint64_t> position{0};  // for lag telemetry only
    std::atomic<std::uint64_t> overruns{0};
};

struct alignas(64) BroadcastHeader {
    std::uint64_t magic{0};
    std::uint32_t capacity{0};
    std::uint32_t pad{0};
    alignas(64) std::atomic<std::uint64_t> write_seq{0};  // number of messages ever published
    alignas(64) BroadcastReaderSlot readers[kMaxBroadcastReaders];
};

struct alignas(64) BroadcastCell {
    std::atomic<std::uint64_t> stamp{0};  // 2n+1 while writing message n, 2n+2 when done
    std::uint64_t pad[7]{};
    Slot slot;
};
static_assert(sizeof(BroadcastCell) == 192);

std::string broadcast_reader_event_name(std::string_view inst, std::uint32_t reader, std::uint32_t gen);

class BroadcastWriter {
public:
    static std::size_t bytes_for(std::uint32_t capacity) noexcept {
        return sizeof(BroadcastHeader) + static_cast<std::size_t>(capacity) * sizeof(BroadcastCell);
    }
    BroadcastWriter() noexcept = default;
    BroadcastWriter(void* memory, std::uint32_t capacity, std::string inst, bool init);

    void publish(std::span<const Slot> slots) noexcept;
    // Wake parked readers (call once per batch).
    void wake();
    std::uint64_t published() const noexcept { return hdr_->write_seq.load(std::memory_order_relaxed); }
    BroadcastHeader& header() const noexcept { return *hdr_; }

private:
    BroadcastHeader* hdr_{nullptr};
    BroadcastCell* cells_{nullptr};
    std::uint64_t mask_{0};
    std::string inst_;
    std::array<kx::win::Event, kMaxBroadcastReaders> events_{};
    std::array<std::uint32_t, kMaxBroadcastReaders> event_gen_{};
};

class BroadcastReader {
public:
    BroadcastReader() noexcept = default;
    // Joins at the current end of the stream (history is in the market-data pages).
    BroadcastReader(void* memory, std::string inst);
    ~BroadcastReader();
    BroadcastReader(BroadcastReader&&) noexcept;
    BroadcastReader& operator=(BroadcastReader&&) noexcept;

    struct Result {
        std::size_t count{0};
        std::uint64_t lost{0};  // messages overwritten before this reader got to them
    };
    Result poll(std::span<Slot> out) noexcept;
    // Steps back over up to n messages still in the ring (a late joiner's recent history).
    void rewind(std::uint64_t n) noexcept;
    // Parks until data arrives or the timeout expires.
    bool wait(std::uint32_t timeout_ms);
    std::uint64_t position() const noexcept { return next_; }
    std::uint64_t lag() const noexcept { return hdr_->write_seq.load(std::memory_order_acquire) - next_; }

private:
    void leave() noexcept;
    BroadcastHeader* hdr_{nullptr};
    BroadcastCell* cells_{nullptr};
    std::uint64_t mask_{0};
    std::uint64_t next_{0};
    std::int32_t reader_{-1};
    kx::win::Event event_;
};

}  // namespace kx::ipc
