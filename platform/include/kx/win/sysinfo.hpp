#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace kx::win {

struct SystemInfo {
    std::string cpu_brand;
    std::uint32_t logical_cpus{0};
    std::uint32_t physical_cores{0};
    std::size_t l1d_cache_line{0};  // bytes
    std::size_t l2_cache{0};        // bytes per core
    std::size_t l3_cache{0};        // bytes total
    std::size_t page_size{0};
    std::size_t allocation_granularity{0};
    std::size_t large_page_minimum{0};
    std::uint64_t total_physical_memory{0};
    std::int64_t qpc_frequency{0};
    bool high_res_timer{false};
    std::string windows_version;    // e.g. "10.0.26300"
};

SystemInfo query_system_info();

}  // namespace kx::win
