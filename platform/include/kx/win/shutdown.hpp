#pragma once

#include "kx/win/win.hpp"

namespace kx::win {

// Process-wide shutdown flag, set by Ctrl+C / Ctrl+Break / console close / logoff / shutdown
// (SetConsoleCtrlHandler), or by request(). Backed by a manual-reset event so it can be waited
// on together with other handles (wait_any).
class ShutdownSignal {
public:
    // Installs the console handler on first call; later calls return the same instance.
    static ShutdownSignal& instance();

    bool requested() const noexcept;
    void request() noexcept;
    HANDLE event() const noexcept { return event_; }
    // true if shutdown was requested within timeout.
    bool wait(unsigned long timeout_ms) const noexcept;
    // Asks another KernelX process to shut down cleanly (as if it got Ctrl+C): every process
    // that created its ShutdownSignal listens on a named event "stop.<pid>".
    static bool request_stop(unsigned long pid) noexcept;

    ShutdownSignal(const ShutdownSignal&) = delete;
    ShutdownSignal& operator=(const ShutdownSignal&) = delete;

private:
    ShutdownSignal();
    HANDLE event_{nullptr};  // lives for the whole process
    HANDLE named_{nullptr};
    HANDLE wait_{nullptr};
};

}  // namespace kx::win
