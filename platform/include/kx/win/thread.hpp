#pragma once

#include <cstdint>
#include <string_view>

namespace kx::win {

// Shows up in debuggers, Process Explorer and ETW traces.
void set_current_thread_name(std::string_view name);

// Pin to one logical CPU (processor group 0). Throws if cpu is out of range.
void pin_current_thread(std::uint32_t cpu);

enum class ThreadPriority { Normal, AboveNormal, Highest, TimeCritical };
void set_current_thread_priority(ThreadPriority priority);

std::uint32_t current_cpu() noexcept;

// Multimedia Class Scheduler Service registration: the OS boosts this thread's priority so
// it is scheduled promptly (used for the sequencer). Reverted on destruction. If MMCSS is
// unavailable, active() is false and nothing changes.
class MmcssRegistration {
public:
    explicit MmcssRegistration(std::wstring_view task = L"Pro Audio");
    ~MmcssRegistration();
    MmcssRegistration(const MmcssRegistration&) = delete;
    MmcssRegistration& operator=(const MmcssRegistration&) = delete;

    bool active() const noexcept { return handle_ != nullptr; }

private:
    void* handle_{nullptr};
};

}  // namespace kx::win
