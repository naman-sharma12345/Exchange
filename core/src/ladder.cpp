#include "kx/core/ladder.hpp"

#include <algorithm>
#include <stdexcept>

namespace kx::core {

PriceLadder::PriceLadder(u32 bits, bool descending, Price center)
    : bits_(bits),
      window_(std::size_t{1} << bits),
      mask_((std::uint64_t{1} << bits) - 1),
      descending_(descending),
      low_(0),
      mem_(kx::win::VirtualReservation::reserve((std::size_t{1} << bits) * sizeof(Level))),
      occupied_(std::size_t{1} << bits),
      pages_(((std::size_t{1} << bits) + kLevelsPerPage - 1) / kLevelsPerPage) {
    if (bits < 10 || bits > 26) {
        throw std::invalid_argument("ladder bits must be 10..26");
    }
    const Price half = static_cast<Price>(window_ / 2);
    low_ = std::max<Price>(1, center - half);
}

bool PriceLadder::ensure_contains(Price p) {
    if (p <= 0) {
        return false;
    }
    if (in_window(p)) {
        return true;
    }
    const Price w = static_cast<Price>(window_);
    if (empty()) {
        low_ = std::max<Price>(1, p - w / 2);
        return true;
    }
    const Price lo = std::min(p, *lowest());
    const Price hi = std::max(p, *highest());
    if (hi - lo >= w) {
        return false;
    }
    // Centre the new window on the live range, then clamp so both ends fit. Slots keep their
    // meaning (slot = price mod W), so moving the window is O(1): nothing is copied.
    Price new_low = lo - (w - (hi - lo + 1)) / 2;
    new_low = std::max<Price>(1, new_low);
    if (new_low > lo) {
        new_low = lo;
    }
    if (new_low + w - 1 < hi) {
        new_low = hi - w + 1;
    }
    low_ = new_low;
    return true;
}

Level* PriceLadder::find(Price p) noexcept {
    if (!in_window(p)) {
        return nullptr;
    }
    const std::size_t s = slot(p);
    return occupied_.test(s) ? level_at(s) : nullptr;
}

const Level* PriceLadder::find(Price p) const noexcept {
    return const_cast<PriceLadder*>(this)->find(p);
}

Level& PriceLadder::open(Price p) {
    const std::size_t s = slot(p);
    Level* lvl = level_at(s);
    if (occupied_.test(s)) {
        return *lvl;
    }
    PageState& page = pages_[s / kLevelsPerPage];
    if (!page.committed) {
        mem_.commit((s / kLevelsPerPage) * 4096, 4096);
        page.committed = 1;
        ++committed_pages_;
        ++commits_;
    }
    *lvl = Level{};
    lvl->price = p;
    return *lvl;
}

void PriceLadder::on_level_filled(Price p) noexcept {
    const std::size_t s = slot(p);
    if (!occupied_.test(s)) {
        occupied_.set(s);
        PageState& page = pages_[s / kLevelsPerPage];
        ++page.live;
        page.idle = 0;
        ++live_levels_;
    }
}

void PriceLadder::on_level_emptied(Price p) noexcept {
    const std::size_t s = slot(p);
    if (occupied_.test(s)) {
        occupied_.clear(s);
        --pages_[s / kLevelsPerPage].live;
        --live_levels_;
    }
}

std::optional<std::size_t> PriceLadder::next_rank_ge(std::size_t s) const noexcept {
    const std::size_t a = slot(low_);
    if (s >= a) {
        std::size_t x = occupied_.find_next(s);
        if (x != HierBitmap::npos) {
            return x;
        }
        x = occupied_.find_next(0);
        if (x != HierBitmap::npos && x < a) {
            return x;
        }
        return std::nullopt;
    }
    const std::size_t x = occupied_.find_next(s);
    if (x != HierBitmap::npos && x < a) {
        return x;
    }
    return std::nullopt;
}

std::optional<std::size_t> PriceLadder::prev_rank_le(std::size_t s) const noexcept {
    const std::size_t a = slot(low_);
    if (s >= a) {
        const std::size_t x = occupied_.find_prev(s);
        if (x != HierBitmap::npos && x >= a) {
            return x;
        }
        return std::nullopt;
    }
    std::size_t x = occupied_.find_prev(s);
    if (x != HierBitmap::npos) {
        return x;
    }
    x = occupied_.find_prev(window_ - 1);
    if (x != HierBitmap::npos && x >= a) {
        return x;
    }
    return std::nullopt;
}

std::optional<Price> PriceLadder::lowest() const noexcept {
    if (live_levels_ == 0) {
        return std::nullopt;
    }
    const auto s = next_rank_ge(slot(low_));
    return s ? std::optional<Price>(price_of(*s)) : std::nullopt;
}

std::optional<Price> PriceLadder::highest() const noexcept {
    if (live_levels_ == 0) {
        return std::nullopt;
    }
    const auto s = prev_rank_le(slot(window_high()));
    return s ? std::optional<Price>(price_of(*s)) : std::nullopt;
}

std::optional<Price> PriceLadder::best() const noexcept {
    return descending_ ? highest() : lowest();
}

std::optional<Price> PriceLadder::worst() const noexcept {
    return descending_ ? lowest() : highest();
}

std::optional<Price> PriceLadder::next_after(Price p) const noexcept {
    if (descending_) {
        if (p <= low_) {
            return std::nullopt;
        }
        const auto s = prev_rank_le(slot(p - 1));
        return s ? std::optional<Price>(price_of(*s)) : std::nullopt;
    }
    if (p >= window_high()) {
        return std::nullopt;
    }
    const auto s = next_rank_ge(slot(p + 1));
    return s ? std::optional<Price>(price_of(*s)) : std::nullopt;
}

void PriceLadder::sweep(u32 idle_sweeps) {
    for (std::size_t i = 0; i < pages_.size(); ++i) {
        PageState& page = pages_[i];
        if (!page.committed || page.live != 0) {
            continue;
        }
        if (page.idle < 255) {
            ++page.idle;
        }
        if (page.idle >= idle_sweeps) {
            mem_.decommit(i * 4096, 4096);
            page.committed = 0;
            page.idle = 0;
            --committed_pages_;
            ++decommits_;
        }
    }
}

LadderStats PriceLadder::stats() const noexcept {
    LadderStats s;
    s.committed_pages = committed_pages_;
    s.total_pages = pages_.size();
    s.live_levels = live_levels_;
    s.commits = commits_;
    s.decommits = decommits_;
    return s;
}

std::vector<std::uint8_t> PriceLadder::page_map() const {
    std::vector<std::uint8_t> m(pages_.size());
    for (std::size_t i = 0; i < pages_.size(); ++i) {
        m[i] = pages_[i].committed ? (pages_[i].live ? 2 : 1) : 0;
    }
    return m;
}

}  // namespace kx::core
