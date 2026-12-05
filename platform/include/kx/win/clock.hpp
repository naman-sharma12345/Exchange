#pragma once

#include <cstdint>

namespace kx::win {

// QueryPerformanceCounter: monotonic, invariant across cores on Windows 10+.
std::int64_t qpc_frequency() noexcept;  // ticks per second (cached)
std::int64_t qpc_now() noexcept;        // raw ticks

// Ticks -> nanoseconds without 64-bit overflow (split into whole seconds + remainder).
inline std::uint64_t qpc_to_ns(std::int64_t ticks, std::int64_t freq) noexcept {
    const auto t = static_cast<std::uint64_t>(ticks);
    const auto f = static_cast<std::uint64_t>(freq);
    return (t / f) * 1'000'000'000ULL + ((t % f) * 1'000'000'000ULL) / f;
}

// Monotonic nanoseconds since boot. Only for measuring; the matching core never reads a clock.
std::uint64_t now_ns() noexcept;

// Wall clock: nanoseconds since the Unix epoch (GetSystemTimePreciseAsFileTime).
std::uint64_t wall_clock_ns() noexcept;

class Stopwatch {
public:
    Stopwatch() noexcept : start_(now_ns()) {}
    void restart() noexcept { start_ = now_ns(); }
    std::uint64_t elapsed_ns() const noexcept { return now_ns() - start_; }
    double elapsed_ms() const noexcept { return static_cast<double>(elapsed_ns()) / 1e6; }

private:
    std::uint64_t start_;
};

}  // namespace kx::win
