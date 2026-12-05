#pragma once
// Hierarchical bitmap: find the next / previous set bit among 2^20 bits in at most a handful
// of 64-bit word scans. Each level-k bit says "word i of level k-1 is non-zero" - the same
// summary trick the NT dispatcher uses (KiReadySummary) to find the highest-priority ready
// thread without scanning every queue.

#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace kx::core {

class HierBitmap {
public:
    static constexpr std::size_t npos = static_cast<std::size_t>(-1);

    explicit HierBitmap(std::size_t nbits = 0) { resize(nbits); }

    void resize(std::size_t nbits) {
        nbits_ = nbits;
        levels_.clear();
        std::size_t bits = nbits;
        do {
            const std::size_t words = (bits + 63) / 64;
            levels_.emplace_back(words == 0 ? 1 : words, 0ULL);
            bits = words;
        } while (bits > 1);
    }

    std::size_t size() const noexcept { return nbits_; }
    std::size_t depth() const noexcept { return levels_.size(); }

    bool test(std::size_t i) const noexcept { return (levels_[0][i >> 6] >> (i & 63)) & 1ULL; }

    void set(std::size_t i) noexcept {
        for (auto& level : levels_) {
            std::uint64_t& w = level[i >> 6];
            const bool was_zero = (w == 0);
            w |= 1ULL << (i & 63);
            if (!was_zero) {
                return;  // parents already know this word is non-zero
            }
            i >>= 6;
        }
    }

    void clear(std::size_t i) noexcept {
        for (auto& level : levels_) {
            std::uint64_t& w = level[i >> 6];
            w &= ~(1ULL << (i & 63));
            if (w != 0) {
                return;  // word still non-zero: parents unchanged
            }
            i >>= 6;
        }
    }

    bool any() const noexcept { return levels_.back()[0] != 0; }

    // Lowest set bit >= from, or npos.
    std::size_t find_next(std::size_t from) const noexcept {
        if (from >= nbits_) {
            return npos;
        }
        std::size_t word = from >> 6;
        std::uint64_t bits = levels_[0][word] & (~0ULL << (from & 63));
        if (bits != 0) {
            return (word << 6) + static_cast<std::size_t>(std::countr_zero(bits));
        }
        std::size_t idx = word + 1;  // bit index at level 1
        for (std::size_t k = 1; k < levels_.size(); ++k) {
            const auto& level = levels_[k];
            const std::size_t w = idx >> 6;
            if (w >= level.size()) {
                return npos;
            }
            bits = level[w] & (~0ULL << (idx & 63));
            if (bits != 0) {
                idx = (w << 6) + static_cast<std::size_t>(std::countr_zero(bits));
                for (std::size_t d = k; d-- > 0;) {
                    idx = (idx << 6) + static_cast<std::size_t>(std::countr_zero(levels_[d][idx]));
                }
                return idx;
            }
            idx = w + 1;
        }
        return npos;
    }

    // Highest set bit <= from, or npos.
    std::size_t find_prev(std::size_t from) const noexcept {
        if (nbits_ == 0) {
            return npos;
        }
        if (from >= nbits_) {
            from = nbits_ - 1;
        }
        std::size_t word = from >> 6;
        std::uint64_t bits = levels_[0][word] & (~0ULL >> (63 - (from & 63)));
        if (bits != 0) {
            return (word << 6) + 63 - static_cast<std::size_t>(std::countl_zero(bits));
        }
        if (word == 0) {
            return npos;
        }
        std::size_t idx = word - 1;
        for (std::size_t k = 1; k < levels_.size(); ++k) {
            const auto& level = levels_[k];
            const std::size_t w = idx >> 6;
            bits = level[w] & (~0ULL >> (63 - (idx & 63)));
            if (bits != 0) {
                idx = (w << 6) + 63 - static_cast<std::size_t>(std::countl_zero(bits));
                for (std::size_t d = k; d-- > 0;) {
                    idx = (idx << 6) + 63 - static_cast<std::size_t>(std::countl_zero(levels_[d][idx]));
                }
                return idx;
            }
            if (w == 0) {
                return npos;
            }
            idx = w - 1;
        }
        return npos;
    }

private:
    std::size_t nbits_{0};
    std::vector<std::vector<std::uint64_t>> levels_;
};

}  // namespace kx::core
