#pragma once
// Single-producer / single-consumer ring of 128-byte message slots in shared memory.
//
// The two indices live on separate cache lines and only ever grow (index & mask = slot), so
// the producer and the consumer never write the same line: no locks, no CAS, one release
// store per batch. Each side caches the other's index and only re-reads it when the ring
// looks full / empty, which keeps the cross-core traffic to roughly one line per batch.
//
// Sleeping is the producer's job to notice: a parked consumer sets its 'waiting' flag, then
// re-checks the ring, then blocks on a named kernel Event. The producer publishes, issues a
// full fence, and signals the Event only if the flag is set - so the common case (consumer
// busy) costs no system call at all. This is the same "check, announce, re-check, sleep"
// handshake futexes use, done across processes with an Event.

#include "kx/schema/messages.hpp"
#include "kx/win/sync.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>

namespace kx::ipc {

using schema::Slot;

inline constexpr std::uint64_t kRingMagic = 0x474E'4952'5858'4B00ULL;  // "\0KXXRING"

struct alignas(64) RingHeader {
    std::uint64_t magic{0};
    std::uint32_t capacity{0};  // slots, a power of two
    std::uint32_t slot_size{0};
    alignas(64) std::atomic<std::uint64_t> head{0};  // next slot the producer writes
    std::atomic<std::uint32_t> producer_waiting{0};  // producer parked on a full ring
    alignas(64) std::atomic<std::uint64_t> tail{0};  // next slot the consumer reads
    std::atomic<std::uint32_t> consumer_waiting{0};  // consumer parked on an empty ring
    alignas(64) std::atomic<std::uint64_t> full_events{0};  // pushes that found the ring full
    std::atomic<std::uint64_t> high_water{0};               // deepest the ring has been
};
static_assert(sizeof(RingHeader) == 256);

// A view over a ring that lives in some shared memory. Not thread-safe per side: exactly one
// producer thread and one consumer thread (possibly in different processes).
class SpscRing {
public:
    static std::size_t bytes_for(std::uint32_t capacity) noexcept {
        return sizeof(RingHeader) + static_cast<std::size_t>(capacity) * sizeof(Slot);
    }

    SpscRing() noexcept = default;
    // init = true formats the memory (creator); false attaches and validates.
    SpscRing(void* memory, std::uint32_t capacity, bool init);

    bool valid() const noexcept { return hdr_ != nullptr; }
    std::uint32_t capacity() const noexcept { return capacity_; }
    RingHeader& header() const noexcept { return *hdr_; }

    // ---- producer side
    bool try_push(const Slot& s) noexcept { return try_push(std::span<const Slot>(&s, 1)) == 1; }
    std::size_t try_push(std::span<const Slot> slots) noexcept;

    // ---- consumer side
    bool try_pop(Slot& s) noexcept { return try_pop(std::span<Slot>(&s, 1)) == 1; }
    std::size_t try_pop(std::span<Slot> out) noexcept;
    // Zero-copy: look at up to max ready slots in place, then release(n) them.
    std::span<const Slot> peek(std::size_t max) noexcept;
    void release(std::size_t n) noexcept;

    // Two-cursor consumption (the engine): read ahead with peek_next()/consume(), but hand
    // slots back to the producer only with release_to() once they are durable. Until then a
    // crashed engine's successor finds every not-yet-journaled message still in the ring.
    std::span<const Slot> peek_next(std::size_t max) noexcept;
    void consume(std::size_t n) noexcept { read_pos_ += n; }
    std::uint64_t read_pos() const noexcept { return read_pos_; }
    void release_to(std::uint64_t pos) noexcept;
    void set_read_pos(std::uint64_t pos) noexcept { read_pos_ = pos; }
    std::uint64_t unread() const noexcept { return hdr_->head.load(std::memory_order_acquire) - read_pos_; }

    // ---- either side (approximate when called from the other side)
    std::uint64_t size() const noexcept;
    bool empty() const noexcept { return size() == 0; }

private:
    RingHeader* hdr_{nullptr};
    Slot* slots_{nullptr};
    std::uint32_t capacity_{0};
    std::uint64_t mask_{0};
    std::uint64_t cached_tail_{0};  // producer's view of tail
    std::uint64_t cached_head_{0};  // consumer's view of head
    std::uint64_t read_pos_{0};     // consumer's read-ahead cursor (>= tail)
};

// The waking half of the handshake. 'flag' is the waiter's announcement word (in shared
// memory); 'event' is the named auto-reset Event the waiter blocks on.
class Doorbell {
public:
    Doorbell() noexcept = default;
    Doorbell(std::atomic<std::uint32_t>* flag, kx::win::Event event) noexcept
        : flag_(flag), event_(std::move(event)) {}

    // Producer: call after publishing. Costs one fence + one load unless the waiter sleeps.
    bool ring() {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (flag_ != nullptr && flag_->load(std::memory_order_relaxed) != 0) {
            event_.set();
            ++rings_;
            return true;
        }
        return false;
    }
    std::uint64_t rings() const noexcept { return rings_; }
    explicit operator bool() const noexcept { return flag_ != nullptr; }

private:
    std::atomic<std::uint32_t>* flag_{nullptr};
    kx::win::Event event_;
    std::uint64_t rings_{0};
};

// Consumer: park until ready() is true, the timeout passes, or the event fires.
// Returns true if ready() became true.
template <class Ready>
bool park(std::atomic<std::uint32_t>& flag, const kx::win::Event& event, std::uint32_t timeout_ms, Ready ready) {
    if (ready()) {
        return true;
    }
    flag.store(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (ready()) {  // re-check after announcing: closes the lost-wakeup window
        flag.store(0, std::memory_order_relaxed);
        return true;
    }
    event.wait(timeout_ms);
    flag.store(0, std::memory_order_relaxed);
    return ready();
}

}  // namespace kx::ipc
