#include "kx/win/iocp.hpp"

#include "kx/win/error.hpp"

#include <limits>

namespace kx::win {

CompletionPort CompletionPort::create(std::uint32_t concurrency) {
    HANDLE h = ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, concurrency);
    if (h == nullptr) {
        throw_last_error("CreateIoCompletionPort");
    }
    return CompletionPort(h);
}

void CompletionPort::associate(HANDLE file_or_socket, ULONG_PTR key) {
    if (::CreateIoCompletionPort(file_or_socket, h_.get(), key, 0) == nullptr) {
        throw_last_error("CreateIoCompletionPort(associate)");
    }
}

void CompletionPort::post(ULONG_PTR key, std::uint32_t bytes, OVERLAPPED* overlapped) {
    if (!::PostQueuedCompletionStatus(h_.get(), bytes, key, overlapped)) {
        throw_last_error("PostQueuedCompletionStatus");
    }
}

std::optional<Completion> CompletionPort::get(std::uint32_t timeout_ms) {
    DWORD bytes = 0;
    ULONG_PTR key = 0;
    OVERLAPPED* ov = nullptr;
    const BOOL ok = ::GetQueuedCompletionStatus(h_.get(), &bytes, &key, &ov, timeout_ms);
    if (ok) {
        return Completion{key, ov, bytes, true, 0};
    }
    const DWORD err = ::GetLastError();
    if (ov == nullptr) {
        // Nothing was dequeued: timeout, or the port itself failed.
        if (err == WAIT_TIMEOUT) {
            return std::nullopt;
        }
        throw_error("GetQueuedCompletionStatus", err);
    }
    // A completion was dequeued for an I/O that failed.
    return Completion{key, ov, bytes, false, err};
}

std::size_t CompletionPort::get_many(std::span<OVERLAPPED_ENTRY> entries, std::uint32_t timeout_ms) {
    if (entries.empty()) {
        return 0;
    }
    const auto max = static_cast<ULONG>(
        entries.size() > std::numeric_limits<ULONG>::max() ? std::numeric_limits<ULONG>::max() : entries.size());
    ULONG removed = 0;
    if (!::GetQueuedCompletionStatusEx(h_.get(), entries.data(), max, &removed, timeout_ms, FALSE)) {
        const DWORD err = ::GetLastError();
        if (err == WAIT_TIMEOUT) {
            return 0;
        }
        throw_error("GetQueuedCompletionStatusEx", err);
    }
    return removed;
}

}  // namespace kx::win
