#include "kx/core/timer_wheel.hpp"

#include <algorithm>
#include <bit>

namespace kx::core {

namespace {

constexpr u64 shift_of(int level) noexcept {
    return static_cast<u64>(6 * level);
}

// Slot distance from 'from' to the first occupied slot strictly after 'from' (1..64), or 0.
int first_after(u64 mask, u64 from_index) noexcept {
    if (mask == 0) {
        return 0;
    }
    const int r = static_cast<int>((from_index + 1) & 63);
    const u64 rotated = std::rotr(mask, r);  // bit 0 = slot (from+1)
    return std::countr_zero(rotated) + 1;
}

}  // namespace

void TimerWheel::insert(u64 expire_ns, u64 key) {
    ++size_;
    place(TimerEntry{expire_ns, key});
}

void TimerWheel::place(const TimerEntry& e) {
    const u64 tick = tick_of(e.expire_ns);
    if (tick <= now_tick_) {
        due_.push_back(e);
        return;
    }
    for (int level = 0; level < kLevels; ++level) {
        const u64 sh = shift_of(level);
        if ((tick >> sh) - (now_tick_ >> sh) < static_cast<u64>(kSlots)) {
            const u64 idx = (tick >> sh) & 63;
            slots_[static_cast<std::size_t>(level)][idx].push_back(e);
            occupied_[static_cast<std::size_t>(level)] |= 1ULL << idx;
            return;
        }
    }
    overflow_.emplace(tick, e);
}

u64 TimerWheel::next_event_tick() const noexcept {
    u64 best = kNever;
    if (!due_.empty()) {
        return now_tick_;  // callers in tick units: due now
    }
    for (int level = 0; level < kLevels; ++level) {
        const u64 sh = shift_of(level);
        const u64 cur = now_tick_ >> sh;
        const int d = first_after(occupied_[static_cast<std::size_t>(level)], cur & 63);
        if (d == 0) {
            continue;
        }
        // Level 0: the slot's own tick. Higher levels: the start of the slot (cascade point).
        const u64 t = (cur + static_cast<u64>(d)) << sh;
        best = std::min(best, t);
    }
    if (!overflow_.empty()) {
        // Pull overflow entries into the wheel once they are within the top level's reach.
        const u64 top_span = static_cast<u64>(kSlots - 1) << shift_of(kLevels - 1);
        const u64 tick = overflow_.begin()->first;
        const u64 migrate = tick > top_span ? tick - top_span : 0;
        best = std::min(best, std::max(migrate, now_tick_ + 1));
    }
    return best;
}

void TimerWheel::process_tick(u64 tick, std::vector<TimerEntry>& out) {
    now_tick_ = tick;
    // Cascade higher levels whose slot starts exactly now (highest first).
    for (int level = kLevels - 1; level >= 1; --level) {
        const u64 sh = shift_of(level);
        if ((tick & ((1ULL << sh) - 1)) != 0) {
            continue;
        }
        const u64 idx = (tick >> sh) & 63;
        auto& slot = slots_[static_cast<std::size_t>(level)][idx];
        if (slot.empty()) {
            continue;
        }
        std::vector<TimerEntry> moving;
        moving.swap(slot);
        occupied_[static_cast<std::size_t>(level)] &= ~(1ULL << idx);
        for (const auto& e : moving) {
            place(e);
        }
    }
    // Overflow entries that are now within reach.
    const u64 top_span = static_cast<u64>(kSlots - 1) << shift_of(kLevels - 1);
    while (!overflow_.empty() && overflow_.begin()->first <= tick + top_span) {
        const TimerEntry e = overflow_.begin()->second;
        overflow_.erase(overflow_.begin());
        place(e);
    }
    // Level 0 slot for this tick.
    const u64 idx = tick & 63;
    auto& slot = slots_[0][idx];
    if (!slot.empty()) {
        std::vector<TimerEntry> firing;
        firing.swap(slot);
        occupied_[0] &= ~(1ULL << idx);
        for (const auto& e : firing) {
            if (tick_of(e.expire_ns) <= tick) {
                out.push_back(e);
                --size_;
            } else {
                place(e);  // defensive: never fire early
            }
        }
    }
}

void TimerWheel::advance(u64 now_ns, std::vector<TimerEntry>& out) {
    const std::size_t first = out.size();
    // Process through the tick that contains now_ns (rounded up), then hand back only entries
    // that are really due; the rest of that tick's entries wait in due_ for the next advance.
    const u64 target = (now_ns + kTickNs - 1) / kTickNs;
    while (true) {
        if (!due_.empty()) {
            for (const auto& e : due_) {
                out.push_back(e);
                --size_;
            }
            due_.clear();
            continue;
        }
        const u64 next = next_event_tick();
        if (next == kNever || next > target) {
            break;
        }
        process_tick(next, out);
    }
    if (target > now_tick_) {
        now_tick_ = target;
    }
    // Entries can only be due if expire_ns <= now_ns; anything later stays pending.
    std::size_t keep = first;
    std::vector<TimerEntry> later;
    for (std::size_t i = first; i < out.size(); ++i) {
        if (out[i].expire_ns <= now_ns) {
            out[keep++] = out[i];
        } else {
            later.push_back(out[i]);
        }
    }
    out.resize(keep);
    for (const auto& e : later) {
        ++size_;
        place(e);
    }
    std::sort(out.begin() + static_cast<std::ptrdiff_t>(first), out.end(),
              [](const TimerEntry& a, const TimerEntry& b) {
                  return a.expire_ns != b.expire_ns ? a.expire_ns < b.expire_ns : a.key < b.key;
              });
}

u64 TimerWheel::next_deadline_ns() const noexcept {
    if (!due_.empty()) {
        u64 t = kNever;
        for (const auto& e : due_) {
            t = std::min(t, e.expire_ns);
        }
        return t;
    }
    const u64 t = next_event_tick();
    if (t == kNever) {
        return kNever;
    }
    // The slot's tick ends at t * kTickNs; an entry in it may expire up to one tick earlier.
    return t * kTickNs >= kTickNs ? t * kTickNs - kTickNs + 1 : 0;
}

std::vector<TimerEntry> TimerWheel::entries() const {
    std::vector<TimerEntry> all(due_.begin(), due_.end());
    for (const auto& level : slots_) {
        for (const auto& slot : level) {
            all.insert(all.end(), slot.begin(), slot.end());
        }
    }
    for (const auto& [tick, e] : overflow_) {
        all.push_back(e);
    }
    std::sort(all.begin(), all.end(), [](const TimerEntry& a, const TimerEntry& b) {
        return a.expire_ns != b.expire_ns ? a.expire_ns < b.expire_ns : a.key < b.key;
    });
    return all;
}

void TimerWheel::reset(u64 now_ns) noexcept {
    for (auto& level : slots_) {
        for (auto& slot : level) {
            slot.clear();
        }
    }
    occupied_.fill(0);
    overflow_.clear();
    due_.clear();
    size_ = 0;
    now_tick_ = now_ns / kTickNs;
}

}  // namespace kx::core
