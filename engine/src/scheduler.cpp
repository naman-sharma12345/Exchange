#include "scheduler.hpp"

#include <algorithm>

namespace kx::engine {

std::optional<SchedPolicy> parse_policy(std::string_view s) {
    if (s == "fifo") return SchedPolicy::Fifo;
    if (s == "drr") return SchedPolicy::Drr;
    if (s == "stride") return SchedPolicy::Stride;
    if (s == "cancel-first") return SchedPolicy::CancelFirst;
    return std::nullopt;
}

std::string_view to_string(SchedPolicy p) noexcept {
    switch (p) {
        case SchedPolicy::Fifo: return "fifo";
        case SchedPolicy::Drr: return "drr";
        case SchedPolicy::Stride: return "stride";
        case SchedPolicy::CancelFirst: return "cancel-first";
    }
    return "?";
}

void Scheduler::add(u32 ring, u32 tickets) noexcept {
    Entry& e = e_[ring];
    e = Entry{};
    e.present = true;
    e.tickets = std::clamp<u32>(tickets, 1, 10'000);
    e.pass = global_pass_;
}

void Scheduler::remove(u32 ring) noexcept { e_[ring].present = false; }

void Scheduler::set_tickets(u32 ring, u32 tickets) noexcept { e_[ring].tickets = std::clamp<u32>(tickets, 1, 10'000); }

std::optional<Scheduler::Pick> Scheduler::pick(const std::array<u64, kMaxRings>& backlog,
                                               const std::array<bool, kMaxRings>& head_is_cancel) noexcept {
    bool any = false;
    for (u32 i = 0; i < kMaxRings; ++i) {
        if (e_[i].present && backlog[i] > 0) {
            e_[i].window_backlogged = true;
            any = true;
        }
    }
    if (!any) {
        return std::nullopt;
    }
    auto lowest_pass = [&]() -> u32 {
        u32 best = kMaxRings;
        for (u32 i = 0; i < kMaxRings; ++i) {
            if (!e_[i].present || backlog[i] == 0) {
                continue;
            }
            // A ring that was idle re-enters at the current virtual time: no hoarded credit.
            if (e_[i].pass < global_pass_) {
                e_[i].pass = global_pass_;
            }
            if (best == kMaxRings || e_[i].pass < e_[best].pass) {
                best = i;
            }
        }
        return best;
    };
    switch (policy_) {
        case SchedPolicy::Fifo: {
            for (u32 k = 0; k < kMaxRings; ++k) {
                const u32 i = (rr_ + k) % kMaxRings;
                if (e_[i].present && backlog[i] > 0) {
                    rr_ = (i + 1) % kMaxRings;
                    return Pick{i, 256};  // drain like a socket read loop
                }
            }
            break;
        }
        case SchedPolicy::Drr: {
            for (u32 k = 0; k < kMaxRings; ++k) {
                const u32 i = (rr_ + k) % kMaxRings;
                if (!e_[i].present || backlog[i] == 0) {
                    continue;
                }
                Entry& e = e_[i];
                if (e.deficit <= 0) {
                    e.deficit += std::max<std::int64_t>(1, e.tickets / 10);  // 10 msgs per round per 100 tickets
                }
                rr_ = (i + 1) % kMaxRings;
                return Pick{i, static_cast<u32>(e.deficit)};
            }
            break;
        }
        case SchedPolicy::CancelFirst: {
            for (u32 i = 0; i < kMaxRings; ++i) {
                if (e_[i].present && backlog[i] > 0 && head_is_cancel[i]) {
                    return Pick{i, 1};
                }
            }
            [[fallthrough]];
        }
        case SchedPolicy::Stride: {
            const u32 i = lowest_pass();
            if (i < kMaxRings) {
                return Pick{i, 4};
            }
            break;
        }
    }
    return std::nullopt;
}

void Scheduler::charge(u32 ring, u32 n, bool now_empty) noexcept {
    Entry& e = e_[ring];
    e.served += n;
    e.window_served += n;
    e.pass += stride_of(ring) * n;
    global_pass_ = std::max(global_pass_, e.pass - stride_of(ring) * n);
    if (policy_ == SchedPolicy::Drr) {
        e.deficit -= n;
        if (now_empty) {
            e.deficit = 0;  // DRR: an emptied queue forfeits its remaining deficit
        }
    }
}

u64 Scheduler::fairness_ppm_and_roll() noexcept {
    double sum = 0;
    double sum_sq = 0;
    int n = 0;
    for (auto& e : e_) {
        if (e.present && e.window_backlogged) {
            const double x = static_cast<double>(e.window_served) / static_cast<double>(e.tickets);
            sum += x;
            sum_sq += x * x;
            ++n;
        }
        e.window_served = 0;
        e.window_backlogged = false;
    }
    if (n == 0 || sum_sq == 0) {
        return 1'000'000;
    }
    return static_cast<u64>((sum * sum) / (n * sum_sq) * 1e6);
}

}  // namespace kx::engine
