#pragma once
// Hierarchical timing wheel (the Linux kernel / NT KTIMER design), driven by logical time.
//
// 4 levels x 64 slots at 1 ms granularity cover 64^4 ms (about 4.6 hours); later deadlines
// wait in an overflow list. Insert is O(1). Cancellation is lazy: the owner checks whether an
// expired key is still valid (order generation), which keeps cancel O(1) too. advance() jumps
// straight to the next occupied slot using per-level occupancy masks, so a large time jump
// (a replay skipping hours) costs nothing per empty millisecond.

#include "kx/core/types.hpp"

#include <array>
#include <map>
#include <vector>

namespace kx::core {

struct TimerEntry {
    u64 expire_ns{0};
    u64 key{0};
};

class TimerWheel {
public:
    static constexpr u64 kTickNs = kNsPerMs;
    static constexpr int kLevels = 4;
    static constexpr int kSlots = 64;

    explicit TimerWheel(u64 start_ns = 0) noexcept : now_tick_(start_ns / kTickNs) {}

    void insert(u64 expire_ns, u64 key);

    // Moves time forward to now_ns and appends every entry with expire_ns <= now_ns to out,
    // sorted by (expire_ns, key) so expiry order never depends on the wheel's internal layout.
    void advance(u64 now_ns, std::vector<TimerEntry>& out);

    // A time at or before the earliest pending deadline (kNever if empty). Calling advance()
    // at that time either expires something or cascades entries closer.
    u64 next_deadline_ns() const noexcept;

    std::size_t size() const noexcept { return size_; }
    u64 now_tick() const noexcept { return now_tick_; }

    // Every pending entry, in a canonical order (for snapshots).
    std::vector<TimerEntry> entries() const;
    void reset(u64 now_ns) noexcept;

private:
    static u64 tick_of(u64 ns) noexcept { return (ns + kTickNs - 1) / kTickNs; }  // round up: never early
    void place(const TimerEntry& e);
    u64 next_event_tick() const noexcept;
    void process_tick(u64 tick, std::vector<TimerEntry>& out);

    u64 now_tick_;
    std::array<std::array<std::vector<TimerEntry>, kSlots>, kLevels> slots_{};
    std::array<u64, kLevels> occupied_{};  // bit i: slot i of that level is non-empty
    std::multimap<u64, TimerEntry> overflow_;  // keyed by expire tick
    std::vector<TimerEntry> due_;             // already-expired entries waiting for advance()
    std::size_t size_{0};
};

}  // namespace kx::core
