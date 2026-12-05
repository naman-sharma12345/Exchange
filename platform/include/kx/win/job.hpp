#pragma once

#include "kx/win/handle.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace kx::win {

class CompletionPort;

// Resource limits for a group of processes. In KernelX every trader / component process
// runs inside a Job Object: the OS enforces its quotas, and killing the job kills the group.
struct JobLimits {
    bool kill_on_close{true};                   // closing the last job handle kills every member
    bool die_on_unhandled_exception{true};      // no WER dialog: a crash ends the process at once
    std::optional<std::size_t> process_memory;  // committed bytes per process
    std::optional<std::size_t> job_memory;      // committed bytes for the whole job
    std::optional<std::uint32_t> active_processes;
    std::optional<std::uint32_t> cpu_rate_percent;  // hard cap, 1..100 (% of the whole machine)
};

struct JobAccounting {
    std::uint64_t user_time_100ns{0};
    std::uint64_t kernel_time_100ns{0};
    std::uint32_t active_processes{0};
    std::uint32_t total_processes{0};
    std::uint32_t total_terminated_processes{0};
    std::size_t peak_process_memory{0};
    std::size_t peak_job_memory{0};
};

// Messages the kernel posts to an associated completion port (JOB_OBJECT_MSG_*).
enum class JobMessage : std::uint32_t {
    EndOfJobTime = 1,
    EndOfProcessTime = 2,
    ActiveProcessLimit = 3,
    ActiveProcessZero = 4,
    NewProcess = 6,
    ExitProcess = 7,
    AbnormalExitProcess = 8,
    ProcessMemoryLimit = 9,
    JobMemoryLimit = 10,
};

class JobObject {
public:
    static JobObject create(std::string_view name = {});

    JobObject() noexcept = default;

    void set_limits(const JobLimits& limits);
    void assign(HANDLE process);
    void terminate(std::uint32_t exit_code);
    JobAccounting accounting() const;
    bool contains(HANDLE process) const;

    // Ask the kernel to post JobMessage notifications (process exits, limit hits) to the port.
    // The completion key is `key`; the OVERLAPPED* field carries the process id.
    void associate_completion_port(const CompletionPort& port, ULONG_PTR key);

    HANDLE native() const noexcept { return h_.get(); }
    explicit operator bool() const noexcept { return static_cast<bool>(h_); }

private:
    explicit JobObject(HANDLE h) noexcept : h_(h) {}
    UniqueHandle h_;
};

}  // namespace kx::win
