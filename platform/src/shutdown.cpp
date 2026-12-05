#include "kx/win/shutdown.hpp"

#include "kx/win/error.hpp"
#include "kx/win/names.hpp"

#include <string>

namespace kx::win {

namespace {

HANDLE g_shutdown_event = nullptr;

BOOL WINAPI console_handler(DWORD ctrl_type) {
    switch (ctrl_type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            ::SetEvent(g_shutdown_event);
            return TRUE;  // handled: let the main thread drain and exit cleanly
        default:
            return FALSE;
    }
}

}  // namespace

ShutdownSignal& ShutdownSignal::instance() {
    static ShutdownSignal signal;  // thread-safe initialization
    return signal;
}

ShutdownSignal::ShutdownSignal() {
    event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (event_ == nullptr) {
        throw_last_error("CreateEvent(shutdown)");
    }
    g_shutdown_event = event_;
    if (!::SetConsoleCtrlHandler(console_handler, TRUE)) {
        throw_last_error("SetConsoleCtrlHandler");
    }
    // Graceful stop from a supervisor (no console needed): a thread-pool wait on a named event.
    const std::wstring name = object_name(ObjectKind::Event, "stop." + std::to_string(::GetCurrentProcessId()));
    named_ = ::CreateEventW(nullptr, TRUE, FALSE, name.c_str());
    if (named_ != nullptr) {
        ::RegisterWaitForSingleObject(
            &wait_, named_, [](PVOID ctx, BOOLEAN) { ::SetEvent(static_cast<HANDLE>(ctx)); }, event_, INFINITE,
            WT_EXECUTEONLYONCE);
    }
}

bool ShutdownSignal::request_stop(unsigned long pid) noexcept {
    try {
        const std::wstring name = object_name(ObjectKind::Event, "stop." + std::to_string(pid));
        HANDLE h = ::OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str());
        if (h == nullptr) {
            return false;
        }
        const BOOL ok = ::SetEvent(h);
        ::CloseHandle(h);
        return ok != FALSE;
    } catch (...) {
        return false;
    }
}

bool ShutdownSignal::requested() const noexcept {
    return ::WaitForSingleObject(event_, 0) == WAIT_OBJECT_0;
}

void ShutdownSignal::request() noexcept {
    ::SetEvent(event_);
}

bool ShutdownSignal::wait(unsigned long timeout_ms) const noexcept {
    return ::WaitForSingleObject(event_, timeout_ms) == WAIT_OBJECT_0;
}

}  // namespace kx::win
