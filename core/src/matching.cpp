// Matching: continuous price-time priority, self-trade prevention, icebergs, stops,
// FOK, circuit breakers, frequent batch auctions, timers.

#include "kx/core/exchange.hpp"

#include <algorithm>

namespace kx::core {

using namespace kx::schema;

namespace {

bool crosses(Side taker_side, Price taker_price, Price maker_price) noexcept {
    return taker_side == Side::Buy ? maker_price <= taker_price : maker_price >= taker_price;
}

}  // namespace

// ----------------------------------------------------------------------------- book links

void ExchangeCore::rest(Book& b, u32 idx, Outputs& out) {
    Order& o = b.pool[idx];
    PriceLadder& lad = b.side_ladder(o.side);
    if (!lad.ensure_contains(o.price)) {
        finish(b, idx, ExecType::Canceled, RejectReason::PriceOutsideBand, out);
        return;
    }
    // Iceberg: show display_size, keep the rest in reserve.
    if (o.display_size > 0 && o.hidden == 0 && o.leaves > o.display_size) {
        o.hidden = o.leaves - o.display_size;
        o.leaves = o.display_size;
    }
    Level& lvl = lad.open(o.price);
    o.prev = lvl.tail;
    o.next = kNil;
    if (lvl.tail != kNil) {
        b.pool[lvl.tail].next = idx;
    } else {
        lvl.head = idx;
    }
    lvl.tail = idx;
    lvl.total += o.leaves;
    ++lvl.count;
    if (lvl.count == 1) {
        lad.on_level_filled(o.price);
    }
    o.state = OrderState::Resting;
    mark_dirty(b, out);
}

void ExchangeCore::unlink(Book& b, u32 idx) {
    Order& o = b.pool[idx];
    PriceLadder& lad = b.side_ladder(o.side);
    Level* lvl = lad.find(o.price);
    if (lvl == nullptr) {
        o.state = OrderState::Pending;
        return;  // defensive; check_invariants would report the inconsistency
    }
    if (o.prev != kNil) {
        b.pool[o.prev].next = o.next;
    } else {
        lvl->head = o.next;
    }
    if (o.next != kNil) {
        b.pool[o.next].prev = o.prev;
    } else {
        lvl->tail = o.prev;
    }
    lvl->total -= o.leaves;
    --lvl->count;
    o.prev = kNil;
    o.next = kNil;
    o.state = OrderState::Pending;
    if (lvl->count == 0) {
        lad.on_level_emptied(o.price);
    }
}

void ExchangeCore::refill_iceberg(Book& b, u32 idx) {
    Order& o = b.pool[idx];
    if (o.leaves != 0 || o.hidden <= 0) {
        return;
    }
    // The refreshed slice goes to the back of the queue: displayed size has priority,
    // reserve does not (same rule as every major venue).
    PriceLadder& lad = b.side_ladder(o.side);
    unlink(b, idx);
    o.leaves = std::min(o.display_size, o.hidden);
    o.hidden -= o.leaves;
    o.seq = current_seq_;
    Level& lvl = lad.open(o.price);
    o.prev = lvl.tail;
    o.next = kNil;
    if (lvl.tail != kNil) {
        b.pool[lvl.tail].next = idx;
    } else {
        lvl.head = idx;
    }
    lvl.tail = idx;
    lvl.total += o.leaves;
    ++lvl.count;
    if (lvl.count == 1) {
        lad.on_level_filled(o.price);
    }
    o.state = OrderState::Resting;
}

void ExchangeCore::finish(Book& b, u32 idx, ExecType type, RejectReason reason, Outputs& out) {
    Order& o = b.pool[idx];
    if (o.state == OrderState::Free) {
        return;
    }
    if (o.state == OrderState::Resting) {
        unlink(b, idx);
    } else if (o.state == OrderState::Stop) {
        if (o.side == Side::Buy) {
            b.buy_stops.erase(std::make_pair(o.stop_price, o.seq));
        } else {
            b.sell_stops.erase(std::make_pair(-o.stop_price, o.seq));
        }
    }
    // Return whatever is still reserved: the commit charge is released when the order ends.
    if (o.side == Side::Buy) {
        if (o.reserved_cash != 0) {
            ledger_.release_cash(o.account, o.reserved_cash);
            o.reserved_cash = 0;
        }
    } else if (o.open_qty() > 0) {
        ledger_.release_qty(o.account, b.index, o.open_qty());
    }
    touch_account(o.account, b.index);
    if (type != ExecType::Fill) {
        report(o, b, type, out, 0, 0, reason);
    }
    if (type == ExecType::Canceled) {
        ++stats_.cancels;
    }
    const OrderRef ref = make_ref(b.index, o.generation, idx);
    if (o.session < sessions_.size()) {
        Session& s = sessions_[o.session];
        if (s.alive) {
            if (o.owner_handle != 0) {
                free_handle(s, o.owner_handle);
            }
            if (o.client_order_id != 0) {
                if (auto it = s.by_client_id.find(o.client_order_id); it != s.by_client_id.end() && it->second == ref) {
                    s.by_client_id.erase(it);
                }
            }
        }
    }
    b.pool.release(idx);
    mark_dirty(b, out);
}

// ----------------------------------------------------------------------------- submit / match

void ExchangeCore::submit(Book& b, u32 idx, Outputs& out, bool fresh) {
    Order& o = b.pool[idx];
    o.state = OrderState::Pending;
    if (fresh && (o.tif == TimeInForce::GTD || o.tif == TimeInForce::Day)) {
        if (o.tif == TimeInForce::Day) {
            o.expire_ns = (now_ns_ / kNsPerDay + 1) * kNsPerDay;  // next UTC midnight
        }
        timers_.insert(o.expire_ns, make_ref(b.index, o.generation, idx));
    }
    const bool auction_mode = b.model == MarketModel::Batch || b.state == TradingState::Halted;
    if (auction_mode) {
        // Orders accumulate; the next auction uncrosses them all at one price.
        const bool ioc = o.tif == TimeInForce::IOC;
        const OrderRef ref = make_ref(b.index, o.generation, idx);
        rest(b, idx, out);
        if (ioc && b.pool[idx].state == OrderState::Resting && b.pool[idx].generation == ref_gen(ref)) {
            b.pending_ioc.push_back(ref);
        }
        return;
    }
    if (o.tif == TimeInForce::FOK && fok_available(b, o) < o.open_qty()) {
        finish(b, idx, ExecType::Canceled, RejectReason::FokNotFillable, out);
        return;
    }
    const u32 gen = o.generation;
    match(b, idx, out);
    Order& t = b.pool[idx];
    if (t.state != OrderState::Free && t.generation == gen && t.open_qty() > 0) {
        if (b.state == TradingState::Halted) {
            // The breaker tripped mid-sweep: the remainder waits for the reopening auction.
            const OrderRef ref = make_ref(b.index, gen, idx);
            const bool ioc = t.tif == TimeInForce::IOC || t.tif == TimeInForce::FOK;
            rest(b, idx, out);
            if (ioc && b.pool[idx].state == OrderState::Resting && b.pool[idx].generation == gen) {
                b.pending_ioc.push_back(ref);
            }
        } else if (t.tif == TimeInForce::IOC || t.tif == TimeInForce::FOK) {
            finish(b, idx, ExecType::Canceled, RejectReason::None, out);
        } else {
            rest(b, idx, out);
        }
    }
    check_stops(b, out);
}

Qty ExchangeCore::fok_available(Book& b, const Order& taker) {
    const Qty need = taker.open_qty();
    Qty avail = 0;
    PriceLadder& lad = b.opposite(taker.side);
    for (auto p = lad.best(); p && crosses(taker.side, taker.price, *p); p = lad.next_after(*p)) {
        const Level* lvl = lad.find(*p);
        for (u32 i = lvl->head; i != kNil; i = b.pool[i].next) {
            const Order& m = b.pool[i];
            if (m.account == taker.account) {
                if (taker.stp == StpMode::CancelOldest) {
                    continue;  // will be cancelled, contributes nothing
                }
                return avail;  // matching would stop (or shrink the taker) here
            }
            avail += m.open_qty();
            if (avail >= need) {
                return avail;
            }
        }
    }
    return avail;
}

void ExchangeCore::match(Book& b, u32 idx, Outputs& out) {
    const u32 gen = b.pool[idx].generation;
    auto taker_alive = [&] {
        const Order& t = b.pool[idx];
        return t.state != OrderState::Free && t.generation == gen;
    };
    PriceLadder& opp = b.opposite(b.pool[idx].side);
    while (taker_alive() && b.pool[idx].open_qty() > 0 && b.state == TradingState::Open) {
        Order& t = b.pool[idx];
        const auto best = opp.best();
        if (!best || !crosses(t.side, t.price, *best)) {
            break;
        }
        Level* lvl = opp.find(*best);
        const u32 maker_idx = lvl->head;
        Order& m = b.pool[maker_idx];

        if (m.account == t.account) {
            ++stats_.stp_events;
            switch (t.stp) {
                case StpMode::CancelNewest:
                    finish(b, idx, ExecType::Canceled, RejectReason::SelfTradePrevented, out);
                    return;
                case StpMode::CancelOldest:
                    finish(b, maker_idx, ExecType::Canceled, RejectReason::SelfTradePrevented, out);
                    continue;
                case StpMode::CancelBoth:
                    finish(b, maker_idx, ExecType::Canceled, RejectReason::SelfTradePrevented, out);
                    finish(b, idx, ExecType::Canceled, RejectReason::SelfTradePrevented, out);
                    return;
                case StpMode::Decrement: {
                    // Both shrink by the overlap; nothing trades, nothing is paid.
                    const Qty q = std::min(t.open_qty(), m.leaves);
                    release_reservation(b, m, q);
                    m.leaves -= q;
                    m.original -= q;
                    lvl->total -= q;
                    release_reservation(b, t, q);
                    t.leaves -= q;
                    t.original -= q;
                    report(m, b, ExecType::Restated, out, 0, 0, RejectReason::SelfTradePrevented, true);
                    report(t, b, ExecType::Restated, out, 0, 0, RejectReason::SelfTradePrevented);
                    if (m.leaves == 0) {
                        if (m.hidden > 0) {
                            refill_iceberg(b, maker_idx);
                        } else {
                            finish(b, maker_idx, ExecType::Canceled, RejectReason::SelfTradePrevented, out);
                        }
                    }
                    if (t.open_qty() == 0) {
                        finish(b, idx, ExecType::Canceled, RejectReason::SelfTradePrevented, out);
                        return;
                    }
                    continue;
                }
            }
        }

        const Qty q = std::min(t.open_qty(), m.leaves);
        fill(b, maker_idx, idx, q, m.price, false, out);
        check_breaker(b, out);
    }
}

void ExchangeCore::fill(Book& b, u32 maker_idx, u32 taker_idx, Qty qty, Price price, bool auction, Outputs& out) {
    Order& m = b.pool[maker_idx];
    Order& t = b.pool[taker_idx];
    Order& buyer = m.side == Side::Buy ? m : t;
    Order& seller = m.side == Side::Buy ? t : m;

    const Cash n = notional(b, price, qty);
    const u32 buyer_bps = auction ? maker_fee_bps_ : (&buyer == &m ? maker_fee_bps_ : taker_fee_bps_);
    const u32 seller_bps = auction ? maker_fee_bps_ : (&seller == &m ? maker_fee_bps_ : taker_fee_bps_);
    const Cash buyer_fee = fee(n, buyer_bps);
    const Cash seller_fee = fee(n, seller_bps);

    // The buyer's reservation for this slice (the rest of it if the order is now complete).
    const bool buyer_done = buyer.open_qty() == qty;
    const Cash release = buyer_done ? buyer.reserved_cash
                                    : std::min(buy_reservation(b, buyer.reserve_price, qty), buyer.reserved_cash);
    buyer.reserved_cash -= release;
    ledger_.settle(buyer.account, seller.account, b.index, qty, n, buyer_fee, seller_fee, release);

    // Quantities: displayed first, then the iceberg reserve (auctions can reach into it).
    auto take = [&](Order& o, bool resting) {
        const Qty from_leaves = std::min(qty, o.leaves);
        o.leaves -= from_leaves;
        o.hidden -= qty - from_leaves;
        o.cumulative += qty;
        if (resting && from_leaves > 0) {
            if (Level* lvl = b.side_ladder(o.side).find(o.price)) {
                lvl->total -= from_leaves;
            }
        }
    };
    take(m, m.state == OrderState::Resting);
    take(t, t.state == OrderState::Resting);

    b.last_price = price;
    b.volume += qty;
    b.turnover += n;
    ++b.trade_count;
    ++stats_.trades;

    TradePrint tp{};
    tp.price = price;
    tp.quantity = qty;
    tp.trade_id = next_trade_id_++;
    tp.seq = current_seq_;
    tp.logical_time_ns = now_ns_;
    tp.maker_order_id = m.order_id;
    tp.taker_order_id = t.order_id;
    tp.symbol_id = b.cfg.id;
    tp.aggressor_side = t.side;
    tp.is_auction = auction ? 1 : 0;
    out.msgs.push_back(make_slot(tp, 0));

    report(m, b, m.open_qty() == 0 ? ExecType::Fill : ExecType::PartialFill, out, qty, price, RejectReason::None, true);
    report(t, b, t.open_qty() == 0 ? ExecType::Fill : ExecType::PartialFill, out, qty, price, RejectReason::None,
           false);
    touch_account(m.account, b.index);
    touch_account(t.account, b.index);

    auto settle_order = [&](u32 i) {
        Order& o = b.pool[i];
        if (o.open_qty() == 0) {
            finish(b, i, ExecType::Fill, RejectReason::None, out);
        } else if (o.state == OrderState::Resting && o.leaves == 0) {
            refill_iceberg(b, i);
        }
    };
    settle_order(maker_idx);
    settle_order(taker_idx);
    mark_dirty(b, out);
}

// ----------------------------------------------------------------------------- stops

void ExchangeCore::trigger(Book& b, u32 idx, Outputs& out) {
    Order& o = b.pool[idx];
    o.state = OrderState::Pending;
    if (o.type == OrderType::Stop && o.tif != TimeInForce::FOK) {
        o.tif = TimeInForce::IOC;  // a triggered stop is a market order: it never rests
    }
    report(o, b, ExecType::Triggered, out);
    submit(b, idx, out, false);
}

void ExchangeCore::check_stops(Book& b, Outputs& out) {
    if (in_stops_ || b.last_price <= 0 || b.state != TradingState::Open) {
        return;
    }
    in_stops_ = true;
    // Triggering a stop trades, which can move the price and trigger more: run to a fixpoint.
    // Buy stops fire in (stop price, time) order, sell stops in (highest stop, time) order.
    for (bool again = true; again && b.state == TradingState::Open;) {
        again = false;
        if (!b.buy_stops.empty() && b.buy_stops.begin()->first.first <= b.last_price) {
            const u32 idx = b.buy_stops.begin()->second;
            b.buy_stops.erase(b.buy_stops.begin());
            again = true;
            trigger(b, idx, out);
            continue;
        }
        if (!b.sell_stops.empty() && -b.sell_stops.begin()->first.first >= b.last_price) {
            const u32 idx = b.sell_stops.begin()->second;
            b.sell_stops.erase(b.sell_stops.begin());
            again = true;
            trigger(b, idx, out);
        }
    }
    in_stops_ = false;
}

// ----------------------------------------------------------------------------- circuit breaker

void ExchangeCore::check_breaker(Book& b, Outputs& out) {
    if (b.cfg.breaker_bps == 0 || b.last_price <= 0) {
        return;
    }
    const u64 window = static_cast<u64>(b.cfg.breaker_window_ms) * kNsPerMs;
    if (b.breaker_ref <= 0 || now_ns_ - b.breaker_window_start > window) {
        b.breaker_ref = b.last_price;
        b.breaker_window_start = now_ns_;
        return;
    }
    const __int128 move = static_cast<__int128>(b.last_price > b.breaker_ref ? b.last_price - b.breaker_ref
                                                                              : b.breaker_ref - b.last_price);
    if (move * 10'000 > static_cast<__int128>(b.breaker_ref) * b.cfg.breaker_bps) {
        // Like a watchdog: trading stops, the book keeps accepting orders, and a call auction
        // reopens the market once the halt expires.
        b.state = TradingState::Halted;
        b.halt_until_ns = now_ns_ + static_cast<u64>(b.cfg.breaker_halt_ms) * kNsPerMs;
        ++stats_.halts;
        emit_status(b, out);
    }
}

// ----------------------------------------------------------------------------- auctions

std::pair<Price, Qty> ExchangeCore::clearing_price(const Book& b) const {
    const auto bb = b.bids.best();
    const auto ba = b.asks.best();
    if (!bb || !ba || *bb < *ba) {
        return {0, 0};
    }
    // Aggregate open quantity (displayed + reserve) per level, over the crossed range only.
    struct Lv {
        Price p;
        Qty q;
    };
    auto level_open = [&](const PriceLadder& lad, Price p) {
        Qty q = 0;
        for (u32 i = lad.find(p)->head; i != kNil; i = b.pool[i].next) {
            q += b.pool[i].open_qty();
        }
        return q;
    };
    std::vector<Lv> bids;  // descending
    for (auto p = b.bids.best(); p && *p >= *ba; p = b.bids.next_after(*p)) {
        bids.push_back({*p, level_open(b.bids, *p)});
    }
    std::vector<Lv> asks;  // ascending
    for (auto p = b.asks.best(); p && *p <= *bb; p = b.asks.next_after(*p)) {
        asks.push_back({*p, level_open(b.asks, *p)});
    }
    std::vector<Price> candidates;
    candidates.reserve(bids.size() + asks.size());
    for (const auto& l : bids) {
        candidates.push_back(l.p);
    }
    for (const auto& l : asks) {
        candidates.push_back(l.p);
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());

    Qty total_bid = 0;
    for (const auto& l : bids) {
        total_bid += l.q;
    }
    const Price ref = b.mark() > 0 ? b.mark() : (*bb + *ba) / 2;
    Price best_p = 0;
    Qty best_vol = -1;
    Qty best_imb = 0;
    std::size_t ai = 0;              // asks with price <= p
    Qty sell_cum = 0;
    std::size_t bi = bids.size();    // walk bids from the lowest price up
    Qty buy_below = 0;               // bids with price < p
    for (const Price p : candidates) {
        while (ai < asks.size() && asks[ai].p <= p) {
            sell_cum += asks[ai++].q;
        }
        while (bi > 0 && bids[bi - 1].p < p) {
            buy_below += bids[--bi].q;
        }
        const Qty demand = total_bid - buy_below;
        const Qty vol = std::min(demand, sell_cum);
        const Qty imb = demand > sell_cum ? demand - sell_cum : sell_cum - demand;
        bool better = false;
        if (vol > best_vol) {
            better = true;
        } else if (vol == best_vol) {
            if (imb < best_imb) {
                better = true;
            } else if (imb == best_imb) {
                const Price d_new = p > ref ? p - ref : ref - p;
                const Price d_old = best_p > ref ? best_p - ref : ref - best_p;
                better = d_new < d_old;  // ties keep the lower price (ascending scan)
            }
        }
        if (better) {
            best_p = p;
            best_vol = vol;
            best_imb = imb;
        }
    }
    if (best_vol <= 0) {
        return {0, 0};
    }
    return {best_p, best_vol};
}

void ExchangeCore::run_auction(Book& b, Outputs& out) {
    ++b.auctions;
    ++stats_.auctions;
    const auto [px, vol] = clearing_price(b);
    if (vol > 0) {
        // Allocate 'vol' on each side: full fills from the best price inward, pro-rata on the
        // marginal level (so queue position stops mattering inside one auction).
        struct Alloc {
            u32 idx;
            Qty q;
        };
        auto allocate_side = [&](PriceLadder& lad, bool is_buy) {
            std::vector<Alloc> res;
            Qty remaining = vol;
            for (auto p = lad.best(); p && remaining > 0; p = lad.next_after(*p)) {
                if (is_buy ? *p < px : *p > px) {
                    break;
                }
                std::vector<u32> members;
                Qty level_open = 0;
                for (u32 i = lad.find(*p)->head; i != kNil; i = b.pool[i].next) {
                    members.push_back(i);
                    level_open += b.pool[i].open_qty();
                }
                if (level_open <= remaining) {
                    for (const u32 i : members) {
                        res.push_back({i, b.pool[i].open_qty()});
                    }
                    remaining -= level_open;
                    continue;
                }
                // Marginal level: proportional to size, leftovers one lot at a time in time order.
                std::vector<Qty> share(members.size());
                Qty given = 0;
                for (std::size_t k = 0; k < members.size(); ++k) {
                    share[k] = static_cast<Qty>((static_cast<__int128>(remaining) * b.pool[members[k]].open_qty()) /
                                                level_open);
                    given += share[k];
                }
                for (std::size_t k = 0; given < remaining; k = (k + 1) % members.size()) {
                    if (share[k] < b.pool[members[k]].open_qty()) {
                        ++share[k];
                        ++given;
                    }
                }
                for (std::size_t k = 0; k < members.size(); ++k) {
                    if (share[k] > 0) {
                        res.push_back({members[k], share[k]});
                    }
                }
                remaining = 0;
            }
            return res;
        };
        std::vector<Alloc> buys = allocate_side(b.bids, true);
        std::vector<Alloc> sells = allocate_side(b.asks, false);
        // Pair the two allocation lists in order. Same-account pairs decrement (no trade).
        std::size_t i = 0;
        std::size_t j = 0;
        while (i < buys.size() && j < sells.size()) {
            const Qty q = std::min(buys[i].q, sells[j].q);
            const u32 bi = buys[i].idx;
            const u32 si = sells[j].idx;
            Order& bo = b.pool[bi];
            Order& so = b.pool[si];
            if (bo.account == so.account) {
                ++stats_.stp_events;
                for (const u32 oi : {bi, si}) {
                    Order& o = b.pool[oi];
                    release_reservation(b, o, q);
                    const Qty from_leaves = std::min(q, o.leaves);
                    o.leaves -= from_leaves;
                    o.hidden -= q - from_leaves;
                    o.original -= q;
                    if (Level* lvl = b.side_ladder(o.side).find(o.price)) {
                        lvl->total -= from_leaves;
                    }
                    report(o, b, ExecType::Restated, out, 0, 0, RejectReason::SelfTradePrevented);
                    if (o.open_qty() == 0) {
                        finish(b, oi, ExecType::Canceled, RejectReason::SelfTradePrevented, out);
                    } else if (o.leaves == 0) {
                        refill_iceberg(b, oi);
                    }
                }
            } else {
                // The older order is reported as the maker.
                const bool buy_older = bo.seq < so.seq || (bo.seq == so.seq && bo.order_id < so.order_id);
                if (buy_older) {
                    fill(b, bi, si, q, px, true, out);
                } else {
                    fill(b, si, bi, q, px, true, out);
                }
            }
            buys[i].q -= q;
            sells[j].q -= q;
            if (buys[i].q == 0) {
                ++i;
            }
            if (sells[j].q == 0) {
                ++j;
            }
        }
        b.reference = px;
    }
    // IOC orders that arrived since the last auction had their one chance.
    std::vector<u64> pending;
    pending.swap(b.pending_ioc);
    for (const u64 ref : pending) {
        u32 idx = 0;
        if (deref(ref, &idx) != nullptr) {
            finish(b, idx, ExecType::Canceled, RejectReason::None, out);
        }
    }
    mark_dirty(b, out);
    check_stops(b, out);
}

// ----------------------------------------------------------------------------- time

void ExchangeCore::on_tick(u64 t, Outputs& out) {
    // 1. Order expiry (GTD, DAY) from the timer wheel; stale keys (cancelled orders) are skipped.
    expired_scratch_.clear();
    timers_.advance(t, expired_scratch_);
    for (const TimerEntry& e : expired_scratch_) {
        u32 idx = 0;
        Order* o = deref(e.key, &idx);
        if (o != nullptr && o->expire_ns != 0 && o->expire_ns <= t &&
            (o->tif == TimeInForce::GTD || o->tif == TimeInForce::Day)) {
            finish(*books_[ref_symbol(e.key)], idx, ExecType::Expired, RejectReason::None, out);
        }
    }
    // 2. Per-symbol schedules: halt expiry (reopening auction), batch auctions, breaker windows.
    for (auto& bp : books_) {
        Book& b = *bp;
        if (b.state == TradingState::Halted && t >= b.halt_until_ns) {
            b.state = TradingState::Open;
            b.halt_until_ns = kNever;
            run_auction(b, out);
            b.breaker_ref = b.mark();
            b.breaker_window_start = t;
            if (b.model == MarketModel::Batch) {
                b.next_auction_ns = t + b.batch_interval_ns;
            }
            emit_status(b, out);
            continue;
        }
        if (b.model == MarketModel::Batch && b.state == TradingState::Open && t >= b.next_auction_ns) {
            run_auction(b, out);
            const u64 missed = (t - b.next_auction_ns) / b.batch_interval_ns;
            b.next_auction_ns += (missed + 1) * b.batch_interval_ns;
            emit_status(b, out);
        }
        const u64 window = static_cast<u64>(b.cfg.breaker_window_ms) * kNsPerMs;
        if (b.state == TradingState::Open && t - b.breaker_window_start > window) {
            b.breaker_ref = b.mark();
            b.breaker_window_start = t;
        }
    }
}

}  // namespace kx::core
