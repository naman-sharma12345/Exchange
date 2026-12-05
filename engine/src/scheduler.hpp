#pragma once
// Fair-share scheduling of client rings - the sequencer is a CPU, clients are processes.
//
// A conventional exchange serves connections first-come-first-served, so one client blasting
// messages delays everyone else (and the fastest socket wins every race). Here every client
// ring is a schedulable entity with a ticket count, and the sequencer picks the next ring the
// way an OS picks the next thread:
//   fifo         - drain each ring in turn (what a socket loop does; the baseline)
//   drr          - deficit round robin: each ring gets a per-round quantum of messages
//   stride       - proportional share: lowest 'pass' wins, pass += stride / tickets
//                  (Waldspurger's stride scheduling; a returning ring is clamped to the
//                  global virtual time, like CFS's min_vruntime, so idling earns no credit)
//   cancel-first - rings whose next message is a cancel jump the queue (a cancel only ever
//                  removes risk), then stride. Per-ring FIFO order is always preserved.

#include "kx/schema/messages.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace kx::engine {

using schema::u32;
using schema::u64;

enum class SchedPolicy : u32 { Fifo = 0, Drr = 1, Stride = 2, CancelFirst = 3 };
std::optional<SchedPolicy> parse_policy(std::string_view s);
std::string_view to_string(SchedPolicy p) noexcept;

inline constexpr u32 kMaxRings = 64;

class Scheduler {
public:
    struct Entry {
        bool present{false};
        u32 tickets{100};
        u64 pass{0};
        std::int64_t deficit{0};
        u64 served{0};
        u64 window_served{0};
        bool window_backlogged{false};
    };

    void set_policy(SchedPolicy p) noexcept { policy_ = p; }
    SchedPolicy policy() const noexcept { return policy_; }

    void add(u32 ring, u32 tickets) noexcept;
    void remove(u32 ring) noexcept;
    void set_tickets(u32 ring, u32 tickets) noexcept;

    // backlog[i] = unread messages in ring i; head_is_cancel[i] = its next message is a cancel.
    // Returns {ring, burst} or nullopt if nothing is backlogged.
    struct Pick {
        u32 ring;
        u32 burst;
    };
    std::optional<Pick> pick(const std::array<u64, kMaxRings>& backlog,
                             const std::array<bool, kMaxRings>& head_is_cancel) noexcept;
    // Report how many messages were actually taken from the picked ring.
    void charge(u32 ring, u32 n, bool now_empty) noexcept;

    // Jain's fairness index (x1e6) of ticket-normalised service among rings that were
    // backlogged during the current window; then starts a new window.
    u64 fairness_ppm_and_roll() noexcept;
    const Entry& entry(u32 ring) const noexcept { return e_[ring]; }

private:
    static constexpr u64 kStride1 = 1ULL << 20;
    u64 stride_of(u32 ring) const noexcept { return kStride1 / (e_[ring].tickets == 0 ? 1 : e_[ring].tickets); }

    SchedPolicy policy_{SchedPolicy::Stride};
    std::array<Entry, kMaxRings> e_{};
    u32 rr_{0};
    u64 global_pass_{0};
};

}  // namespace kx::engine
