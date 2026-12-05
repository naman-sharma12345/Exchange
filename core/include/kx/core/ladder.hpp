#pragma once
// Demand-paged, circular price ladder (PLAN.md 3.2).
//
// One side of a book. Every possible price in a window of 2^bits ticks has a fixed 32-byte
// slot in a single reserved range of virtual memory, so price -> level is pure arithmetic:
//     slot = price mod 2^bits,  address = base + slot * 32
// Physical pages are committed the first time a level on them is used and decommitted after
// they have stayed empty for a while (hysteresis), so memory follows where the market trades.
// A hierarchical bitmap of non-empty slots finds the best price in a few word scans.
// The window is circular: it can move to follow the price with no copying, as long as every
// live level still fits inside it.

#include "kx/core/bitmap.hpp"
#include "kx/core/types.hpp"
#include "kx/win/virtual_memory.hpp"

#include <optional>
#include <vector>

namespace kx::core {

struct Level {
    Qty total{0};      // displayed quantity resting at this price
    u32 head{kNil};    // FIFO of order-pool indices
    u32 tail{kNil};
    u32 count{0};
    u32 reserved{0};
    Price price{0};
};
static_assert(sizeof(Level) == 32);

struct LadderStats {
    std::size_t committed_pages{0};
    std::size_t total_pages{0};
    std::size_t live_levels{0};
    std::uint64_t commits{0};
    std::uint64_t decommits{0};
};

class PriceLadder {
public:
    // descending = true for bids (best = highest price).
    PriceLadder(u32 bits, bool descending, Price center);

    PriceLadder(PriceLadder&&) noexcept = default;
    PriceLadder& operator=(PriceLadder&&) noexcept = default;

    u32 bits() const noexcept { return bits_; }
    std::size_t window() const noexcept { return window_; }
    Price window_low() const noexcept { return low_; }
    Price window_high() const noexcept { return low_ + static_cast<Price>(window_) - 1; }
    bool in_window(Price p) const noexcept { return p >= low_ && p <= window_high(); }

    // Moves the window so that it contains p (and every live level). Returns false if that is
    // impossible because the live levels already span (almost) the whole window.
    bool ensure_contains(Price p);

    bool empty() const noexcept { return live_levels_ == 0; }
    std::size_t live_levels() const noexcept { return live_levels_; }

    // nullptr if the level is empty (never touches uncommitted memory).
    Level* find(Price p) noexcept;
    const Level* find(Price p) const noexcept;

    // Returns the level for p, committing its page and initializing it if it was empty.
    // p must be inside the window. Call on_level_filled() after pushing the first order.
    Level& open(Price p);
    void on_level_filled(Price p) noexcept;
    void on_level_emptied(Price p) noexcept;

    std::optional<Price> best() const noexcept;
    std::optional<Price> worst() const noexcept;
    // The next live price after p, moving away from the best price.
    std::optional<Price> next_after(Price p) const noexcept;

    // Decommit pages that have been empty for at least idle_sweeps sweeps.
    void sweep(u32 idle_sweeps);
    LadderStats stats() const noexcept;
    // Committed/uncommitted state of every page (for the kernel view's memory map).
    std::vector<std::uint8_t> page_map() const;

    // Snapshot support: raw window position.
    void set_window_low(Price low) noexcept { low_ = low; }

private:
    std::size_t slot(Price p) const noexcept { return static_cast<std::size_t>(static_cast<std::uint64_t>(p) & mask_); }
    std::size_t rank(std::size_t s) const noexcept { return (s - slot(low_)) & mask_; }
    Price price_of(std::size_t s) const noexcept { return low_ + static_cast<Price>(rank(s)); }
    Level* level_at(std::size_t s) const noexcept { return reinterpret_cast<Level*>(mem_.base()) + s; }

    std::optional<std::size_t> next_rank_ge(std::size_t s) const noexcept;  // lowest price >= price_of(s)
    std::optional<std::size_t> prev_rank_le(std::size_t s) const noexcept;  // highest price <= price_of(s)
    std::optional<Price> lowest() const noexcept;
    std::optional<Price> highest() const noexcept;

    static constexpr std::size_t kLevelsPerPage = 4096 / sizeof(Level);

    struct PageState {
        u16 live{0};
        u8 committed{0};
        u8 idle{0};  // sweeps seen while empty
    };

    u32 bits_;
    std::size_t window_;
    std::uint64_t mask_;
    bool descending_;
    Price low_;
    kx::win::VirtualReservation mem_;
    HierBitmap occupied_;
    std::vector<PageState> pages_;
    std::size_t live_levels_{0};
    std::size_t committed_pages_{0};
    std::uint64_t commits_{0};
    std::uint64_t decommits_{0};
};

}  // namespace kx::core
