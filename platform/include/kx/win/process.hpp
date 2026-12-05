#pragma once

#include "kx/win/handle.hpp"
#include "kx/win/sync.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace kx::win {

class JobObject;

struct SpawnOptions {
    std::string executable;           // full path (UTF-8)
    std::vector<std::string> args;    // argv[1..]; quoted for CommandLineToArgvW automatically
    std::string working_directory;    // empty = inherit
    JobObject* job{nullptr};          // placed in the job atomically, before its first instruction
    bool suspended{false};
    bool new_console{false};
    // Non-empty: stdout and stderr are appended to this file. Only that one handle is inherited
    // (PROC_THREAD_ATTRIBUTE_HANDLE_LIST), so the child never sees any other handle of ours.
    std::string output_file;
    bool no_window{false};  // CREATE_NO_WINDOW (detached from any console)
};

class Process {
public:
    static Process spawn(const SpawnOptions& options);

    Process() noexcept = default;

    std::uint32_t pid() const noexcept { return pid_; }
    // true = exited, false = still running after timeout.
    bool wait(std::uint32_t timeout_ms = kInfinite) const;
    // std::nullopt while still running.
    std::optional<std::uint32_t> exit_code() const;
    void terminate(std::uint32_t exit_code);
    void resume();

    HANDLE native() const noexcept { return process_.get(); }

private:
    UniqueHandle process_;
    UniqueHandle main_thread_;
    std::uint32_t pid_{0};
};

// Joins arguments into a command line that CommandLineToArgvW / the CRT splits back exactly.
std::wstring build_command_line(const std::wstring& exe, const std::vector<std::string>& args);

std::string current_executable_path();
std::uint32_t current_pid() noexcept;

}  // namespace kx::win
