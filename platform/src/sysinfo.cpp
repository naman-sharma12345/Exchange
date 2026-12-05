#include "kx/win/sysinfo.hpp"

#include "kx/win/clock.hpp"
#include "kx/win/timer.hpp"
#include "kx/win/virtual_memory.hpp"
#include "kx/win/win.hpp"

#include <cpuid.h>

#include <cstring>
#include <memory>
#include <vector>

namespace kx::win {

namespace {

std::string cpu_brand_string() {
    unsigned int regs[12]{};
    unsigned int max_ext = __get_cpuid_max(0x80000000u, nullptr);
    if (max_ext < 0x80000004u) {
        return "unknown CPU";
    }
    for (unsigned int i = 0; i < 3; ++i) {
        __get_cpuid(0x80000002u + i, &regs[i * 4], &regs[i * 4 + 1], &regs[i * 4 + 2], &regs[i * 4 + 3]);
    }
    char brand[49]{};
    std::memcpy(brand, regs, 48);
    std::string s(brand);
    const auto first = s.find_first_not_of(' ');
    const auto last = s.find_last_not_of(' ');
    return first == std::string::npos ? std::string{} : s.substr(first, last - first + 1);
}

void fill_topology(SystemInfo& info) {
    DWORD bytes = 0;
    ::GetLogicalProcessorInformationEx(RelationAll, nullptr, &bytes);
    if (bytes == 0) {
        return;
    }
    std::vector<std::byte> buffer(bytes);
    auto* first = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data());
    if (!::GetLogicalProcessorInformationEx(RelationAll, first, &bytes)) {
        return;
    }
    std::size_t offset = 0;
    while (offset < bytes) {
        const auto* rec = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + offset);
        if (rec->Relationship == RelationProcessorCore) {
            ++info.physical_cores;
        } else if (rec->Relationship == RelationCache) {
            const CACHE_RELATIONSHIP& c = rec->Cache;
            if (c.Level == 1 && (c.Type == CacheData || c.Type == CacheUnified)) {
                info.l1d_cache_line = c.LineSize;
            } else if (c.Level == 2 && info.l2_cache == 0) {
                info.l2_cache = c.CacheSize;
            } else if (c.Level == 3) {
                info.l3_cache += c.CacheSize;
            }
        }
        offset += rec->Size;
    }
}

std::string windows_version() {
    // GetVersionEx lies to unmanifested apps; RtlGetVersion (ntdll) does not.
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) {
        return "unknown";
    }
    FARPROC raw = ::GetProcAddress(ntdll, "RtlGetVersion");
    if (raw == nullptr) {
        return "unknown";
    }
    RtlGetVersionFn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(raw));
    std::memcpy(&fn, &raw, sizeof(fn));  // avoids a function-pointer cast warning
    OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof(v);
    if (fn(&v) != 0) {
        return "unknown";
    }
    return std::to_string(v.dwMajorVersion) + "." + std::to_string(v.dwMinorVersion) + "." +
           std::to_string(v.dwBuildNumber);
}

}  // namespace

SystemInfo query_system_info() {
    SystemInfo info;
    info.cpu_brand = cpu_brand_string();
    info.logical_cpus = ::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    fill_topology(info);

    const MemoryInfo m = memory_info();
    info.page_size = m.page_size;
    info.allocation_granularity = m.allocation_granularity;
    info.large_page_minimum = m.large_page_minimum;

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (::GlobalMemoryStatusEx(&ms)) {
        info.total_physical_memory = ms.ullTotalPhys;
    }

    info.qpc_frequency = qpc_frequency();
    try {
        info.high_res_timer = HighResTimer::create().is_high_resolution();
    } catch (...) {
        info.high_res_timer = false;
    }
    info.windows_version = windows_version();
    return info;
}

}  // namespace kx::win
