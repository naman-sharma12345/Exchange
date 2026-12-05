#include "kx/ipc/spsc_ring.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <stdexcept>

namespace kx::ipc {

SpscRing::SpscRing(void* memory, std::uint32_t capacity, bool init) {
    if (capacity == 0 || !std::has_single_bit(capacity)) {
        throw std::invalid_argument("ring capacity must be a power of two");
    }
    hdr_ = static_cast<RingHeader*>(memory);
    slots_ = reinterpret_cast<Slot*>(static_cast<std::byte*>(memory) + sizeof(RingHeader));
    capacity_ = capacity;
    mask_ = capacity - 1;
    if (init) {
        new (hdr_) RingHeader{};
        hdr_->capacity = capacity;
        hdr_->slot_size = sizeof(Slot);
        std::atomic_thread_fence(std::memory_order_release);
        hdr_->magic = kRingMagic;
    } else {
        std::atomic_thread_fence(std::memory_order_acquire);
        if (hdr_->magic != kRingMagic || hdr_->capacity != capacity || hdr_->slot_size != sizeof(Slot)) {
            hdr_ = nullptr;
            throw std::runtime_error("shared ring has the wrong format");
        }
    }
    cached_tail_ = hdr_->tail.load(std::memory_order_acquire);
    cached_head_ = hdr_->head.load(std::memory_order_acquire);
    read_pos_ = cached_tail_;
}

std::span<const Slot> SpscRing::peek_next(std::size_t max) noexcept {
    if (cached_head_ <= read_pos_) {
        cached_head_ = hdr_->head.load(std::memory_order_acquire);
    }
    std::uint64_t avail = cached_head_ - read_pos_;
    const std::uint64_t until_wrap = capacity_ - (read_pos_ & mask_);
    avail = std::min<std::uint64_t>({avail, until_wrap, static_cast<std::uint64_t>(max)});
    return {&slots_[read_pos_ & mask_], static_cast<std::size_t>(avail)};
}

void SpscRing::release_to(std::uint64_t pos) noexcept {
    if (pos > hdr_->tail.load(std::memory_order_relaxed)) {
        hdr_->tail.store(pos, std::memory_order_release);
    }
}

std::size_t SpscRing::try_push(std::span<const Slot> slots) noexcept {
    const std::uint64_t head = hdr_->head.load(std::memory_order_relaxed);
    std::uint64_t free_slots = capacity_ - (head - cached_tail_);
    if (free_slots < slots.size()) {
        cached_tail_ = hdr_->tail.load(std::memory_order_acquire);
        free_slots = capacity_ - (head - cached_tail_);
    }
    const std::size_t n = std::min<std::size_t>(slots.size(), static_cast<std::size_t>(free_slots));
    if (n < slots.size()) {
        hdr_->full_events.fetch_add(1, std::memory_order_relaxed);
    }
    for (std::size_t i = 0; i < n; ++i) {
        std::memcpy(&slots_[(head + i) & mask_], &slots[i], sizeof(Slot));
    }
    if (n > 0) {
        hdr_->head.store(head + n, std::memory_order_release);
        const std::uint64_t depth = head + n - cached_tail_;
        if (depth > hdr_->high_water.load(std::memory_order_relaxed)) {
            hdr_->high_water.store(depth, std::memory_order_relaxed);
        }
    }
    return n;
}

std::size_t SpscRing::try_pop(std::span<Slot> out) noexcept {
    const auto ready = peek(out.size());
    if (!ready.empty()) {
        std::memcpy(out.data(), ready.data(), ready.size() * sizeof(Slot));
    }
    // peek() never wraps, so a second call picks up the part after the wrap point.
    std::size_t n = ready.size();
    release(n);
    if (n < out.size()) {
        const auto more = peek(out.size() - n);
        if (!more.empty()) {
            std::memcpy(out.data() + n, more.data(), more.size() * sizeof(Slot));
            release(more.size());
            n += more.size();
        }
    }
    return n;
}

std::span<const Slot> SpscRing::peek(std::size_t max) noexcept {
    const std::uint64_t tail = hdr_->tail.load(std::memory_order_relaxed);
    if (cached_head_ == tail) {
        cached_head_ = hdr_->head.load(std::memory_order_acquire);
    }
    std::uint64_t avail = cached_head_ - tail;
    const std::uint64_t until_wrap = capacity_ - (tail & mask_);
    avail = std::min<std::uint64_t>({avail, until_wrap, static_cast<std::uint64_t>(max)});
    return {&slots_[tail & mask_], static_cast<std::size_t>(avail)};
}

void SpscRing::release(std::size_t n) noexcept {
    if (n > 0) {
        const std::uint64_t t = hdr_->tail.load(std::memory_order_relaxed) + n;
        hdr_->tail.store(t, std::memory_order_release);
        read_pos_ = std::max(read_pos_, t);
    }
}

std::uint64_t SpscRing::size() const noexcept {
    const std::uint64_t tail = hdr_->tail.load(std::memory_order_acquire);
    const std::uint64_t head = hdr_->head.load(std::memory_order_acquire);
    return head - tail;
}

}  // namespace kx::ipc
