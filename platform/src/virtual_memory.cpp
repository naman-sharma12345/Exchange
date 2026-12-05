#include "kx/win/virtual_memory.hpp"

#include "kx/win/error.hpp"
#include "kx/win/win.hpp"

#include <stdexcept>
#include <utility>

namespace kx::win {

MemoryInfo memory_info() noexcept {
    SYSTEM_INFO si{};
    ::GetSystemInfo(&si);
    MemoryInfo m;
    m.page_size = si.dwPageSize;
    m.allocation_granularity = si.dwAllocationGranularity;
    m.large_page_minimum = ::GetLargePageMinimum();
    return m;
}

VirtualReservation VirtualReservation::reserve(std::size_t bytes) {
    if (bytes == 0) {
        throw std::invalid_argument("VirtualReservation size must be > 0");
    }
    VirtualReservation r;
    r.page_size_ = memory_info().page_size;
    void* p = ::VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
    if (p == nullptr) {
        throw_last_error("VirtualAlloc(MEM_RESERVE)");
    }
    r.base_ = static_cast<std::byte*>(p);
    r.size_ = bytes;
    return r;
}

VirtualReservation::~VirtualReservation() {
    release();
}

VirtualReservation::VirtualReservation(VirtualReservation&& other) noexcept
    : base_(std::exchange(other.base_, nullptr)),
      size_(std::exchange(other.size_, 0)),
      page_size_(std::exchange(other.page_size_, 0)) {}

VirtualReservation& VirtualReservation::operator=(VirtualReservation&& other) noexcept {
    if (this != &other) {
        release();
        base_ = std::exchange(other.base_, nullptr);
        size_ = std::exchange(other.size_, 0);
        page_size_ = std::exchange(other.page_size_, 0);
    }
    return *this;
}

void VirtualReservation::release() noexcept {
    if (base_ != nullptr) {
        ::VirtualFree(base_, 0, MEM_RELEASE);
        base_ = nullptr;
        size_ = 0;
    }
}

void VirtualReservation::check_range(std::size_t offset, std::size_t length) const {
    if (base_ == nullptr || length == 0 || offset >= size_ || length > size_ - offset) {
        throw std::out_of_range("VirtualReservation: range outside the reservation");
    }
}

void VirtualReservation::commit(std::size_t offset, std::size_t length) {
    check_range(offset, length);
    if (::VirtualAlloc(base_ + offset, length, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
        throw_last_error("VirtualAlloc(MEM_COMMIT)");
    }
}

void VirtualReservation::decommit(std::size_t offset, std::size_t length) {
    check_range(offset, length);
    // MEM_DECOMMIT is exactly what VirtualFree is for here; the clang warning about passing
    // MEM_DECOMMIT without MEM_RELEASE does not apply.
    if (!::VirtualFree(base_ + offset, length, MEM_DECOMMIT)) {
        throw_last_error("VirtualFree(MEM_DECOMMIT)");
    }
}

bool VirtualReservation::is_committed(std::size_t offset) const {
    check_range(offset, 1);
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(base_ + offset, &mbi, sizeof(mbi)) == 0) {
        throw_last_error("VirtualQuery");
    }
    return mbi.State == MEM_COMMIT;
}

}  // namespace kx::win
