#include "kx/win/timer.hpp"

#include "kx/win/clock.hpp"
#include "kx/win/error.hpp"

#include <limits>
#include <stdexcept>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace kx::win {

HighResTimer HighResTimer::create() {
    HighResTimer t;
    t.h_.reset(::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                        TIMER_ALL_ACCESS));
    if (t.h_) {
        t.high_res_ = true;
        return t;
    }
    // Older Windows: fall back to a normal timer (~1 ms or 15.6 ms resolution).
    t.h_.reset(::CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS));
    if (!t.h_) {
        throw_last_error("CreateWaitableTimerEx");
    }
    return t;
}

void HighResTimer::arm_after_ns(std::uint64_t delay_ns) {
    // Negative due time = relative, in 100 ns units. Round up so we never fire early.
    std::uint64_t units = (delay_ns + 99) / 100;
    if (units == 0) {
        units = 1;
    }
    if (units > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw std::out_of_range("timer delay too large");
    }
    LARGE_INTEGER due{};
    due.QuadPart = -static_cast<std::int64_t>(units);
    if (!::SetWaitableTimerEx(h_.get(), &due, 0, nullptr, nullptr, nullptr, 0)) {
        throw_last_error("SetWaitableTimerEx");
    }
}

void HighResTimer::cancel() {
    if (!::CancelWaitableTimer(h_.get())) {
        throw_last_error("CancelWaitableTimer");
    }
}

bool HighResTimer::wait(std::uint32_t timeout_ms) const {
    const DWORD rc = ::WaitForSingleObject(h_.get(), timeout_ms);
    if (rc == WAIT_OBJECT_0) {
        return true;
    }
    if (rc == WAIT_TIMEOUT) {
        return false;
    }
    throw_last_error("WaitForSingleObject(timer)");
}

PeriodicTicker::PeriodicTicker(std::uint64_t period_ns)
    : timer_(HighResTimer::create()), period_ns_(period_ns), start_ns_(now_ns()) {
    if (period_ns == 0) {
        throw std::invalid_argument("PeriodicTicker period must be > 0");
    }
}

std::uint64_t PeriodicTicker::wait_next() {
    const std::uint64_t deadline = start_ns_ + (tick_ + 1) * period_ns_;
    const std::uint64_t now = now_ns();
    if (now < deadline) {
        timer_.arm_after_ns(deadline - now);
        timer_.wait();
    }
    // Work out how many whole periods have elapsed, which may be more than one if we overslept.
    const std::uint64_t after = now_ns();
    const std::uint64_t reached = (after - start_ns_) / period_ns_;
    const std::uint64_t passed = reached > tick_ ? reached - tick_ : 1;
    missed_ += passed - 1;
    tick_ += passed;
    return passed;
}

}  // namespace kx::win
