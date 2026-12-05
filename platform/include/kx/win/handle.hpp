#pragma once

#include "kx/win/win.hpp"

#include <utility>

namespace kx::win {

// Owning kernel handle (CloseHandle on destruction).
// Win32 uses two "null" values: nullptr (most APIs) and INVALID_HANDLE_VALUE (CreateFile and
// friends). Both are stored as nullptr. Never wrap pseudo-handles such as GetCurrentProcess().
class UniqueHandle {
public:
    UniqueHandle() noexcept = default;
    explicit UniqueHandle(HANDLE h) noexcept : h_(normalize(h)) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept : h_(std::exchange(other.h_, nullptr)) {}
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset(std::exchange(other.h_, nullptr));
        }
        return *this;
    }

    HANDLE get() const noexcept { return h_; }
    explicit operator bool() const noexcept { return h_ != nullptr; }

    [[nodiscard]] HANDLE release() noexcept { return std::exchange(h_, nullptr); }

    void reset(HANDLE h = nullptr) noexcept {
        HANDLE old = std::exchange(h_, normalize(h));
        if (old != nullptr) {
            ::CloseHandle(old);
        }
    }

private:
    static HANDLE normalize(HANDLE h) noexcept { return h == INVALID_HANDLE_VALUE ? nullptr : h; }

    HANDLE h_{nullptr};
};

}  // namespace kx::win
