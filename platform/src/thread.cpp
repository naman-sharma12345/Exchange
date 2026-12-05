#include "kx/win/thread.hpp"

#include "kx/win/error.hpp"
#include "kx/win/win.hpp"

#include <avrt.h>

#include <stdexcept>
#include <string>

namespace kx::win {

void set_current_thread_name(std::string_view name) {
    const std::wstring wname = widen(name);
    const HRESULT hr = ::SetThreadDescription(::GetCurrentThread(), wname.c_str());
    if (FAILED(hr)) {
        throw_error("SetThreadDescription", static_cast<unsigned long>(hr));
    }
}

void pin_current_thread(std::uint32_t cpu) {
    if (cpu >= 64) {
        throw std::out_of_range("pin_current_thread: cpu must be < 64 (processor group 0)");
    }
    const DWORD_PTR mask = static_cast<DWORD_PTR>(1) << cpu;
    if (::SetThreadAffinityMask(::GetCurrentThread(), mask) == 0) {
        throw_last_error("SetThreadAffinityMask(cpu " + std::to_string(cpu) + ")");
    }
}

void set_current_thread_priority(ThreadPriority priority) {
    int p = THREAD_PRIORITY_NORMAL;
    switch (priority) {
        case ThreadPriority::Normal:
            p = THREAD_PRIORITY_NORMAL;
            break;
        case ThreadPriority::AboveNormal:
            p = THREAD_PRIORITY_ABOVE_NORMAL;
            break;
        case ThreadPriority::Highest:
            p = THREAD_PRIORITY_HIGHEST;
            break;
        case ThreadPriority::TimeCritical:
            p = THREAD_PRIORITY_TIME_CRITICAL;
            break;
    }
    if (!::SetThreadPriority(::GetCurrentThread(), p)) {
        throw_last_error("SetThreadPriority");
    }
}

std::uint32_t current_cpu() noexcept {
    return ::GetCurrentProcessorNumber();
}

MmcssRegistration::MmcssRegistration(std::wstring_view task) {
    const std::wstring t(task);
    DWORD index = 0;
    handle_ = ::AvSetMmThreadCharacteristicsW(t.c_str(), &index);
}

MmcssRegistration::~MmcssRegistration() {
    if (handle_ != nullptr) {
        ::AvRevertMmThreadCharacteristics(handle_);
    }
}

}  // namespace kx::win
