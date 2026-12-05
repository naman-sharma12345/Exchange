#include "kx/win/clock.hpp"

#include "kx/win/win.hpp"

namespace kx::win {

namespace {

std::int64_t read_frequency() noexcept {
    LARGE_INTEGER f{};
    ::QueryPerformanceFrequency(&f);  // Cannot fail on Windows XP and later.
    return f.QuadPart;
}

}  // namespace

std::int64_t qpc_frequency() noexcept {
    // Function-local static: safe even if called from another file's static initializer.
    static const std::int64_t frequency = read_frequency();
    return frequency;
}

std::int64_t qpc_now() noexcept {
    LARGE_INTEGER c{};
    ::QueryPerformanceCounter(&c);
    return c.QuadPart;
}

std::uint64_t now_ns() noexcept {
    return qpc_to_ns(qpc_now(), qpc_frequency());
}

std::uint64_t wall_clock_ns() noexcept {
    FILETIME ft{};
    ::GetSystemTimePreciseAsFileTime(&ft);
    const std::uint64_t ticks_100ns =
        (static_cast<std::uint64_t>(ft.dwHighDateTime) << 32) | static_cast<std::uint64_t>(ft.dwLowDateTime);
    constexpr std::uint64_t kUnixEpochIn100ns = 116'444'736'000'000'000ULL;  // 1601-01-01 -> 1970-01-01
    return (ticks_100ns - kUnixEpochIn100ns) * 100ULL;
}

}  // namespace kx::win
