#pragma once

#include "kx/win/handle.hpp"

#include <atomic>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace kx::win {

inline constexpr std::uint32_t kInfinite = 0xFFFFFFFFu;

enum class ResetMode { Auto, Manual };

// Kernel event. Named events work across processes (used to wake a process that is parked
// waiting on a shared-memory ring). An empty name gives a private, unnamed event.
class Event {
public:
    static Event create(ResetMode mode, bool initially_set, std::string_view name = {});
    static Event open(std::string_view name);

    Event() noexcept = default;

    void set();
    void reset();
    // true = signaled, false = timed out.
    bool wait(std::uint32_t timeout_ms = kInfinite) const;

    HANDLE native() const noexcept { return h_.get(); }
    explicit operator bool() const noexcept { return static_cast<bool>(h_); }

private:
    explicit Event(HANDLE h) noexcept : h_(h) {}
    UniqueHandle h_;
};

// Kernel counting semaphore, optionally named.
class Semaphore {
public:
    static Semaphore create(std::int32_t initial, std::int32_t maximum, std::string_view name = {});
    static Semaphore open(std::string_view name);

    Semaphore() noexcept = default;

    // Returns the previous count.
    std::int32_t release(std::int32_t count = 1);
    bool wait(std::uint32_t timeout_ms = kInfinite) const;

    HANDLE native() const noexcept { return h_.get(); }

private:
    explicit Semaphore(HANDLE h) noexcept : h_(h) {}
    UniqueHandle h_;
};

// WaitForMultipleObjects (at most 64 handles). Returns the index of the signaled handle,
// or std::nullopt on timeout. An abandoned mutex is reported as signaled.
std::optional<std::size_t> wait_any(std::span<const HANDLE> handles, std::uint32_t timeout_ms = kInfinite);

// Futex-style wait on a 32-bit word (WaitOnAddress / WakeByAddress*).
// IMPORTANT: WaitOnAddress only works between threads of ONE process. Cross-process wake-ups
// must use a named Event or Semaphore. Returns false on timeout.
bool wait_on_address(const std::atomic<std::uint32_t>& word, std::uint32_t expected,
                     std::uint32_t timeout_ms = kInfinite) noexcept;
void wake_one(std::atomic<std::uint32_t>& word) noexcept;
void wake_all(std::atomic<std::uint32_t>& word) noexcept;

}  // namespace kx::win
