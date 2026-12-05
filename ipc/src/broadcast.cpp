#include "kx/ipc/broadcast.hpp"
#include "kx/win/process.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace kx::ipc {

std::string broadcast_reader_event_name(std::string_view inst, std::uint32_t reader, std::uint32_t gen) {
    return std::string(inst) + ".bcast." + std::to_string(reader) + "." + std::to_string(gen);
}

BroadcastWriter::BroadcastWriter(void* memory, std::uint32_t capacity, std::string inst, bool init)
    : hdr_(static_cast<BroadcastHeader*>(memory)),
      cells_(reinterpret_cast<BroadcastCell*>(static_cast<std::byte*>(memory) + sizeof(BroadcastHeader))),
      mask_(capacity - 1),
      inst_(std::move(inst)) {
    if (capacity == 0 || !std::has_single_bit(capacity)) {
        throw std::invalid_argument("broadcast capacity must be a power of two");
    }
    if (init) {
        new (hdr_) BroadcastHeader{};
        hdr_->capacity = capacity;
        std::atomic_thread_fence(std::memory_order_release);
        hdr_->magic = kBroadcastMagic;
    } else if (hdr_->magic != kBroadcastMagic || hdr_->capacity != capacity) {
        throw std::runtime_error("broadcast ring has the wrong format");
    }
}

void BroadcastWriter::publish(std::span<const Slot> slots) noexcept {
    std::uint64_t n = hdr_->write_seq.load(std::memory_order_relaxed);
    for (const Slot& s : slots) {
        BroadcastCell& c = cells_[n & mask_];
        c.stamp.store(2 * n + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        auto* dst = reinterpret_cast<std::uint64_t*>(&c.slot);
        const auto* src = reinterpret_cast<const std::uint64_t*>(&s);
        for (std::size_t w = 0; w < sizeof(Slot) / 8; ++w) {
            std::atomic_ref<std::uint64_t>(dst[w]).store(src[w], std::memory_order_relaxed);
        }
        c.stamp.store(2 * n + 2, std::memory_order_release);
        ++n;
    }
    hdr_->write_seq.store(n, std::memory_order_release);
}

void BroadcastWriter::wake() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    for (std::uint32_t i = 0; i < kMaxBroadcastReaders; ++i) {
        BroadcastReaderSlot& r = hdr_->readers[i];
        if (r.state.load(std::memory_order_acquire) != 1 || r.waiting.load(std::memory_order_relaxed) == 0) {
            continue;
        }
        if (!events_[i] || event_gen_[i] != r.generation) {
            try {
                events_[i] = kx::win::Event::open(broadcast_reader_event_name(inst_, i, r.generation));
                event_gen_[i] = r.generation;
            } catch (...) {
                continue;  // reader is still setting up; it re-checks before sleeping
            }
        }
        events_[i].set();
    }
}

BroadcastReader::BroadcastReader(void* memory, std::string inst)
    : hdr_(static_cast<BroadcastHeader*>(memory)),
      cells_(reinterpret_cast<BroadcastCell*>(static_cast<std::byte*>(memory) + sizeof(BroadcastHeader))) {
    if (hdr_->magic != kBroadcastMagic) {
        throw std::runtime_error("broadcast ring not initialised");
    }
    mask_ = hdr_->capacity - 1;
    next_ = hdr_->write_seq.load(std::memory_order_acquire);
    for (std::uint32_t i = 0; i < kMaxBroadcastReaders; ++i) {
        std::uint32_t expected = 0;
        if (hdr_->readers[i].state.compare_exchange_strong(expected, 2, std::memory_order_acq_rel)) {
            BroadcastReaderSlot& r = hdr_->readers[i];
            r.generation += 1;
            r.pid = kx::win::current_pid();
            r.waiting.store(0, std::memory_order_relaxed);
            r.overruns.store(0, std::memory_order_relaxed);
            event_ = kx::win::Event::create(kx::win::ResetMode::Auto, false,
                                            broadcast_reader_event_name(inst, i, r.generation));
            r.state.store(1, std::memory_order_release);
            reader_ = static_cast<std::int32_t>(i);
            break;
        }
    }
    // With no free reader slot the reader still works; it just polls with timeouts.
}

BroadcastReader::~BroadcastReader() { leave(); }

BroadcastReader::BroadcastReader(BroadcastReader&& o) noexcept
    : hdr_(std::exchange(o.hdr_, nullptr)),
      cells_(o.cells_),
      mask_(o.mask_),
      next_(o.next_),
      reader_(std::exchange(o.reader_, -1)),
      event_(std::move(o.event_)) {}

BroadcastReader& BroadcastReader::operator=(BroadcastReader&& o) noexcept {
    if (this != &o) {
        leave();
        hdr_ = std::exchange(o.hdr_, nullptr);
        cells_ = o.cells_;
        mask_ = o.mask_;
        next_ = o.next_;
        reader_ = std::exchange(o.reader_, -1);
        event_ = std::move(o.event_);
    }
    return *this;
}

void BroadcastReader::leave() noexcept {
    if (hdr_ != nullptr && reader_ >= 0) {
        hdr_->readers[reader_].state.store(0, std::memory_order_release);
        reader_ = -1;
    }
}

void BroadcastReader::rewind(std::uint64_t n) noexcept {
    const std::uint64_t end = hdr_->write_seq.load(std::memory_order_acquire);
    const std::uint64_t back = std::min({n, end, mask_ + 1});
    next_ = std::min(next_, end - back);
}

BroadcastReader::Result BroadcastReader::poll(std::span<Slot> out) noexcept {
    Result res;
    const std::uint64_t end = hdr_->write_seq.load(std::memory_order_acquire);
    const std::uint64_t cap = mask_ + 1;
    if (end - next_ > cap) {
        res.lost = end - next_ - cap;  // lapped: skip to the oldest message still present
        next_ = end - cap;
    }
    while (res.count < out.size() && next_ < end) {
        BroadcastCell& c = cells_[next_ & mask_];
        const std::uint64_t want = 2 * next_ + 2;
        const std::uint64_t s1 = c.stamp.load(std::memory_order_acquire);
        if (s1 != want) {
            if (s1 > want) {  // overwritten while we were getting here
                ++res.lost;
                ++next_;
                continue;
            }
            break;  // not written yet (cannot happen below write_seq, but be safe)
        }
        auto* dst = reinterpret_cast<std::uint64_t*>(&out[res.count]);
        auto* src = reinterpret_cast<std::uint64_t*>(&c.slot);
        for (std::size_t w = 0; w < sizeof(Slot) / 8; ++w) {
            dst[w] = std::atomic_ref<std::uint64_t>(src[w]).load(std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (c.stamp.load(std::memory_order_relaxed) != want) {
            ++res.lost;
            ++next_;
            continue;
        }
        ++res.count;
        ++next_;
    }
    if (reader_ >= 0) {
        hdr_->readers[reader_].position.store(next_, std::memory_order_relaxed);
        if (res.lost > 0) {
            hdr_->readers[reader_].overruns.fetch_add(res.lost, std::memory_order_relaxed);
        }
    }
    return res;
}

bool BroadcastReader::wait(std::uint32_t timeout_ms) {
    auto ready = [&] { return hdr_->write_seq.load(std::memory_order_acquire) != next_; };
    if (ready()) {
        return true;
    }
    if (reader_ < 0) {
        ::Sleep(std::min<std::uint32_t>(timeout_ms, 1));
        return ready();
    }
    BroadcastReaderSlot& r = hdr_->readers[reader_];
    r.waiting.store(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (ready()) {
        r.waiting.store(0, std::memory_order_relaxed);
        return true;
    }
    event_.wait(timeout_ms);
    r.waiting.store(0, std::memory_order_relaxed);
    return ready();
}

}  // namespace kx::ipc
