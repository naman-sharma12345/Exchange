#pragma once

#include "kx/win/handle.hpp"
#include "kx/win/sync.hpp"

#include <cstdint>
#include <optional>
#include <span>

namespace kx::win {

struct Completion {
    ULONG_PTR key{0};
    OVERLAPPED* overlapped{nullptr};
    std::uint32_t bytes{0};
    bool ok{true};             // false: the I/O itself failed (see error)
    std::uint32_t error{0};
};

// I/O completion port: the kernel queue behind the gateway's sockets, job notifications
// for the supervisor, and plain cross-thread messages (post()).
class CompletionPort {
public:
    // concurrency = 0 lets the kernel run as many threads as there are CPUs.
    static CompletionPort create(std::uint32_t concurrency = 0);

    CompletionPort() noexcept = default;

    void associate(HANDLE file_or_socket, ULONG_PTR key);
    void post(ULONG_PTR key, std::uint32_t bytes = 0, OVERLAPPED* overlapped = nullptr);

    // One completion, or std::nullopt on timeout.
    std::optional<Completion> get(std::uint32_t timeout_ms = kInfinite);
    // Up to entries.size() completions in one system call; returns how many (0 = timeout).
    std::size_t get_many(std::span<OVERLAPPED_ENTRY> entries, std::uint32_t timeout_ms = kInfinite);

    HANDLE native() const noexcept { return h_.get(); }

private:
    explicit CompletionPort(HANDLE h) noexcept : h_(h) {}
    UniqueHandle h_;
};

}  // namespace kx::win
