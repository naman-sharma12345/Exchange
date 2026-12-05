#include "kx/win/job.hpp"

#include "kx/win/error.hpp"
#include "kx/win/iocp.hpp"
#include "kx/win/names.hpp"

#include <stdexcept>
#include <string>

namespace kx::win {

JobObject JobObject::create(std::string_view name) {
    const std::wstring wname = name.empty() ? std::wstring{} : object_name(ObjectKind::Job, name);
    HANDLE h = ::CreateJobObjectW(nullptr, wname.empty() ? nullptr : wname.c_str());
    if (h == nullptr) {
        throw_last_error("CreateJobObject(" + std::string(name) + ")");
    }
    return JobObject(h);
}

void JobObject::set_limits(const JobLimits& limits) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION ext{};
    DWORD flags = 0;
    if (limits.kill_on_close) {
        flags |= JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    }
    if (limits.die_on_unhandled_exception) {
        flags |= JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
    }
    if (limits.process_memory) {
        flags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        ext.ProcessMemoryLimit = *limits.process_memory;
    }
    if (limits.job_memory) {
        flags |= JOB_OBJECT_LIMIT_JOB_MEMORY;
        ext.JobMemoryLimit = *limits.job_memory;
    }
    if (limits.active_processes) {
        flags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
        ext.BasicLimitInformation.ActiveProcessLimit = *limits.active_processes;
    }
    ext.BasicLimitInformation.LimitFlags = flags;
    if (!::SetInformationJobObject(h_.get(), JobObjectExtendedLimitInformation, &ext, sizeof(ext))) {
        throw_last_error("SetInformationJobObject(extended limits)");
    }

    if (limits.cpu_rate_percent) {
        const std::uint32_t pct = *limits.cpu_rate_percent;
        if (pct == 0 || pct > 100) {
            throw std::invalid_argument("cpu_rate_percent must be 1..100");
        }
        JOBOBJECT_CPU_RATE_CONTROL_INFORMATION cpu{};
        cpu.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
        cpu.CpuRate = pct * 100;  // units of 1/100 percent
        if (!::SetInformationJobObject(h_.get(), JobObjectCpuRateControlInformation, &cpu, sizeof(cpu))) {
            throw_last_error("SetInformationJobObject(cpu rate)");
        }
    }
}

void JobObject::assign(HANDLE process) {
    if (!::AssignProcessToJobObject(h_.get(), process)) {
        throw_last_error("AssignProcessToJobObject");
    }
}

void JobObject::terminate(std::uint32_t exit_code) {
    if (!::TerminateJobObject(h_.get(), exit_code)) {
        throw_last_error("TerminateJobObject");
    }
}

JobAccounting JobObject::accounting() const {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION basic{};
    if (!::QueryInformationJobObject(h_.get(), JobObjectBasicAccountingInformation, &basic, sizeof(basic),
                                     nullptr)) {
        throw_last_error("QueryInformationJobObject(accounting)");
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION ext{};
    if (!::QueryInformationJobObject(h_.get(), JobObjectExtendedLimitInformation, &ext, sizeof(ext), nullptr)) {
        throw_last_error("QueryInformationJobObject(extended)");
    }
    JobAccounting a;
    a.user_time_100ns = static_cast<std::uint64_t>(basic.TotalUserTime.QuadPart);
    a.kernel_time_100ns = static_cast<std::uint64_t>(basic.TotalKernelTime.QuadPart);
    a.active_processes = basic.ActiveProcesses;
    a.total_processes = basic.TotalProcesses;
    a.total_terminated_processes = basic.TotalTerminatedProcesses;
    a.peak_process_memory = ext.PeakProcessMemoryUsed;
    a.peak_job_memory = ext.PeakJobMemoryUsed;
    return a;
}

bool JobObject::contains(HANDLE process) const {
    BOOL result = FALSE;
    if (!::IsProcessInJob(process, h_.get(), &result)) {
        throw_last_error("IsProcessInJob");
    }
    return result != FALSE;
}

void JobObject::associate_completion_port(const CompletionPort& port, ULONG_PTR key) {
    JOBOBJECT_ASSOCIATE_COMPLETION_PORT assoc{};
    assoc.CompletionKey = reinterpret_cast<PVOID>(key);
    assoc.CompletionPort = port.native();
    if (!::SetInformationJobObject(h_.get(), JobObjectAssociateCompletionPortInformation, &assoc,
                                   sizeof(assoc))) {
        throw_last_error("SetInformationJobObject(completion port)");
    }
}

}  // namespace kx::win
