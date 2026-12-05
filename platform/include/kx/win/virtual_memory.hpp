#pragma once

#include <cstddef>
#include <cstdint>

namespace kx::win {

struct MemoryInfo {
    std::size_t page_size{0};               // commit / protection granularity (4 KiB on x64)
    std::size_t allocation_granularity{0};  // reservation granularity (64 KiB)
    std::size_t large_page_minimum{0};      // 2 MiB on x64, 0 if unsupported
};

MemoryInfo memory_info() noexcept;

// A reserved range of address space that is committed page by page on demand.
// Reserving costs no RAM and no commit charge; only committed pages count. This is the basis
// of the demand-paged price ladder (PLAN.md 3.2): price -> address is arithmetic, and memory
// follows where the market actually trades.
class VirtualReservation {
public:
    static VirtualReservation reserve(std::size_t bytes);

    VirtualReservation() noexcept = default;
    ~VirtualReservation();
    VirtualReservation(VirtualReservation&& other) noexcept;
    VirtualReservation& operator=(VirtualReservation&& other) noexcept;
    VirtualReservation(const VirtualReservation&) = delete;
    VirtualReservation& operator=(const VirtualReservation&) = delete;

    std::byte* base() const noexcept { return base_; }
    std::size_t size() const noexcept { return size_; }
    std::size_t page_size() const noexcept { return page_size_; }

    // Range is rounded out to whole pages. Committed memory is zero-filled. Committing an
    // already-committed page is a no-op (contents kept).
    void commit(std::size_t offset, std::size_t length);
    // Releases physical memory and commit charge; the address range stays reserved.
    // A later commit gives zero-filled pages again.
    void decommit(std::size_t offset, std::size_t length);
    // Asks the kernel (VirtualQuery) whether the page containing offset is committed.
    bool is_committed(std::size_t offset) const;

private:
    void release() noexcept;
    void check_range(std::size_t offset, std::size_t length) const;

    std::byte* base_{nullptr};
    std::size_t size_{0};
    std::size_t page_size_{0};
};

}  // namespace kx::win
