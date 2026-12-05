#pragma once

#include "kx/win/handle.hpp"
#include "kx/win/sync.hpp"

#include <cstdint>

namespace kx::win {

// Waitable timer. Uses CREATE_WAITABLE_TIMER_HIGH_RESOLUTION (Windows 10 1803+) when the
// system supports it, which gives sub-millisecond wake-ups without timeBeginPeriod().
class HighResTimer {
public:
    static HighResTimer create();

    HighResTimer() noexcept = default;

    bool is_high_resolution() const noexcept { return high_res_; }

    // One-shot, relative to now. Resolution is 100 ns in the API.
    void arm_after_ns(std::uint64_t delay_ns);
    void cancel();
    bool wait(std::uint32_t timeout_ms = kInfinite) const;

    HANDLE native() const noexcept { return h_.get(); }

private:
    UniqueHandle h_;
    bool high_res_{false};
};

// Drift-free periodic ticker: deadlines are absolute (start + n * period), so a late wake-up
// shortens the next sleep instead of pushing every later tick back. Missed ticks are counted,
// never replayed in a burst.
class PeriodicTicker {
public:
    explicit PeriodicTicker(std::uint64_t period_ns);

    // Blocks until the next deadline. Returns how many deadlines passed (1 = on time, >1 = we
    // overslept and skipped some).
    std::uint64_t wait_next();

    std::uint64_t period_ns() const noexcept { return period_ns_; }
    std::uint64_t ticks() const noexcept { return tick_; }
    std::uint64_t missed() const noexcept { return missed_; }
    bool is_high_resolution() const noexcept { return timer_.is_high_resolution(); }

private:
    HighResTimer timer_;
    std::uint64_t period_ns_;
    std::uint64_t start_ns_;
    std::uint64_t tick_{0};
    std::uint64_t missed_{0};
};

}  // namespace kx::win
