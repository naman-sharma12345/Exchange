// Randomized tests:
//  1. Differential: the paged-ladder engine against a 60-line std::map reference book.
//  2. Chaos: every message type at random, invariants checked after every single message.
//  3. Determinism: journal replay and snapshot+tail replay reproduce the exact state hash
//     and the exact output bytes.

#include "driver.hpp"
#include "kx_test.hpp"

#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <random>

using namespace kx::test;

namespace {

constexpr SymbolId kSym = 3;

// ----------------------------------------------------------------------------- reference book

struct RefOrder {
    u64 id;
    u32 account;
    Qty qty;
};

struct RefTrade {
    Price price;
    Qty qty;
    u64 maker;
    u64 taker;
};

class RefBook {
public:
    // Returns trades; the remainder rests unless ioc. STP: cancel the newest (taker remainder).
    std::vector<RefTrade> submit(u64 id, u32 account, Side side, Price px, Qty qty, bool ioc) {
        std::vector<RefTrade> trades;
        auto run = [&](auto& opp, auto crosses) {
            while (qty > 0 && !opp.empty() && crosses(opp.begin()->first)) {
                auto& q = opp.begin()->second;
                RefOrder& m = q.front();
                if (m.account == account) {
                    qty = 0;  // CancelNewest
                    return;
                }
                const Qty x = std::min(qty, m.qty);
                trades.push_back({opp.begin()->first, x, m.id, id});
                m.qty -= x;
                qty -= x;
                if (m.qty == 0) {
                    q.pop_front();
                    if (q.empty()) {
                        opp.erase(opp.begin());
                    }
                }
            }
        };
        if (side == Side::Buy) {
            run(asks_, [&](Price p) { return p <= px; });
            if (qty > 0 && !ioc) {
                bids_[px].push_back({id, account, qty});
                where_[id] = {Side::Buy, px};
            }
        } else {
            run(bids_, [&](Price p) { return p >= px; });
            if (qty > 0 && !ioc) {
                asks_[px].push_back({id, account, qty});
                where_[id] = {Side::Sell, px};
            }
        }
        return trades;
    }

    bool cancel(u64 id) {
        auto it = where_.find(id);
        if (it == where_.end()) {
            return false;
        }
        const auto [side, px] = it->second;
        where_.erase(it);
        auto erase_from = [&](auto& book) {
            auto lv = book.find(px);
            if (lv == book.end()) {
                return false;
            }
            auto& q = lv->second;
            for (auto o = q.begin(); o != q.end(); ++o) {
                if (o->id == id) {
                    q.erase(o);
                    if (q.empty()) {
                        book.erase(lv);
                    }
                    return true;
                }
            }
            return false;
        };
        return side == Side::Buy ? erase_from(bids_) : erase_from(asks_);
    }

    std::vector<DepthLevel> depth(Side side) const {
        std::vector<DepthLevel> v;
        auto add = [&](const auto& book) {
            for (const auto& [p, q] : book) {
                Qty t = 0;
                for (const auto& o : q) {
                    t += o.qty;
                }
                v.push_back({p, t, static_cast<u32>(q.size())});
            }
        };
        if (side == Side::Buy) {
            add(bids_);
        } else {
            add(asks_);
        }
        return v;
    }

    bool live(u64 id) const {
        auto it = where_.find(id);
        if (it == where_.end()) {
            return false;
        }
        // where_ is not cleaned on fills: check the queue.
        const auto [side, px] = it->second;
        auto find_in = [&](const auto& book) {
            auto lv = book.find(px);
            if (lv == book.end()) {
                return false;
            }
            for (const auto& o : lv->second) {
                if (o.id == id) {
                    return true;
                }
            }
            return false;
        };
        return side == Side::Buy ? find_in(bids_) : find_in(asks_);
    }

private:
    std::map<Price, std::deque<RefOrder>, std::greater<>> bids_;
    std::map<Price, std::deque<RefOrder>> asks_;
    std::map<u64, std::pair<Side, Price>> where_;
};

}  // namespace

KX_TEST(differential_against_reference_book) {
    for (const u64 seed : {1ULL, 2ULL, 3ULL}) {
        Driver d;
        d.genesis();
        d.add_symbol(kSym, "DIFF", 10'000, 1'000'000'000);
        std::vector<SessionId> traders;
        for (int i = 0; i < 6; ++i) {
            traders.push_back(d.logon("t" + std::to_string(i)));
        }
        RefBook ref;
        std::mt19937_64 rng(seed);
        std::map<u64, std::pair<SessionId, Handle>> handles;  // order id -> owner, handle
        std::vector<u64> ids;
        u64 next_id = 1;
        for (int step = 0; step < 6'000; ++step) {
            if (rng() % 4 == 0 && !ids.empty()) {
                const u64 id = ids[rng() % ids.size()];
                const auto [owner, h] = handles[id];
                CancelOrder c{};
                c.handle = h;
                c.symbol_id = kSym;
                d.send(c, owner);
                const bool ref_ok = ref.cancel(id);
                const bool core_ok = !d.reports(owner, ExecType::Canceled).empty();
                REQUIRE_EQ(core_ok, ref_ok);
            } else {
                const std::size_t ti = rng() % traders.size();
                const Side side = rng() % 2 ? Side::Buy : Side::Sell;
                // Prices cluster around 10'000 so the book crosses often.
                const Price px = 10'000 + static_cast<Price>(rng() % 41) - 20 + (side == Side::Buy ? -3 : 3);
                const Qty qty = 1 + static_cast<Qty>(rng() % 50);
                const bool ioc = rng() % 5 == 0;
                d.order(traders[ti], kSym, side, px, qty, ioc ? TimeInForce::IOC : TimeInForce::GTC);
                const u64 id = next_id++;
                REQUIRE_EQ(d.last_reject(), RejectReason::None);
                handles[id] = {traders[ti], d.last_handle()};
                ids.push_back(id);
                const auto want = ref.submit(id, static_cast<u32>(ti), side, px, qty, ioc);
                const auto got = d.trades();
                REQUIRE_EQ(got.size(), want.size());
                for (std::size_t i = 0; i < got.size(); ++i) {
                    REQUIRE_EQ(got[i].price, want[i].price);
                    REQUIRE_EQ(got[i].quantity, want[i].qty);
                    REQUIRE_EQ(got[i].maker_order_id, want[i].maker);
                    REQUIRE_EQ(got[i].taker_order_id, want[i].taker);
                }
            }
            if (step % 50 == 0) {
                const auto v = d.core.view(kSym, 1'000);
                const auto rb = ref.depth(Side::Buy);
                const auto ra = ref.depth(Side::Sell);
                REQUIRE_EQ(v.bids.size(), rb.size());
                REQUIRE_EQ(v.asks.size(), ra.size());
                for (std::size_t i = 0; i < rb.size(); ++i) {
                    REQUIRE_EQ(v.bids[i].price, rb[i].price);
                    REQUIRE_EQ(v.bids[i].quantity, rb[i].quantity);
                    REQUIRE_EQ(v.bids[i].orders, rb[i].orders);
                }
                for (std::size_t i = 0; i < ra.size(); ++i) {
                    REQUIRE_EQ(v.asks[i].price, ra[i].price);
                    REQUIRE_EQ(v.asks[i].quantity, ra[i].quantity);
                    REQUIRE_EQ(v.asks[i].orders, ra[i].orders);
                }
                const std::string inv = d.core.check_invariants();
                REQUIRE_EQ(inv, std::string());
                // Forget dead ids so cancels mostly target live orders.
                std::erase_if(ids, [&](u64 id) { return !ref.live(id); });
            }
        }
    }
}

namespace {

// Generates one random message of any kind against the world in 'd'.
void chaos_step(Driver& d, std::mt19937_64& rng, const std::vector<SessionId>& traders,
                std::vector<std::pair<SessionId, Handle>>& handles, const std::vector<SymbolId>& syms) {
    const SymbolId sym = syms[rng() % syms.size()];
    const SessionId who = traders[rng() % traders.size()];
    const int kind = static_cast<int>(rng() % 100);
    if (kind < 55) {
        NewOrder o{};
        o.symbol_id = sym;
        o.side = rng() % 2 ? Side::Buy : Side::Sell;
        o.quantity = 1 + static_cast<Qty>(rng() % 80);
        o.price = 10'000 + static_cast<Price>(rng() % 201) - 100;
        o.client_order_id = rng() % 3 == 0 ? rng() % 50 : 0;
        const int t = static_cast<int>(rng() % 20);
        o.order_type = t < 13 ? OrderType::Limit : t < 15 ? OrderType::Market : t < 17 ? OrderType::Stop
                                                                                       : OrderType::StopLimit;
        if (o.order_type == OrderType::Stop || o.order_type == OrderType::StopLimit) {
            o.stop_price = 10'000 + static_cast<Price>(rng() % 201) - 100;
        }
        const int tif = static_cast<int>(rng() % 10);
        o.time_in_force = tif < 5 ? TimeInForce::GTC : tif < 7 ? TimeInForce::IOC : tif < 8 ? TimeInForce::FOK
                                                       : tif < 9 ? TimeInForce::Day : TimeInForce::GTD;
        o.expire_time_ns = d.time_ns + (rng() % 3'000) * kNsPerMs;
        if (rng() % 8 == 0) {
            o.display_quantity = 1 + static_cast<Qty>(rng() % 10);
        }
        if (rng() % 10 == 0) {
            o.flags = static_cast<u8>(OrderFlag::PostOnly);
        }
        o.stp_mode = static_cast<StpMode>(rng() % 4);
        d.send(o, who);
        const Handle h = d.last_handle();
        if (h != 0) {
            handles.emplace_back(who, h);
        }
    } else if (kind < 70 && !handles.empty()) {
        const auto [s, h] = handles[rng() % handles.size()];
        CancelOrder c{};
        c.handle = h;
        c.symbol_id = sym;
        d.send(c, s);
    } else if (kind < 82 && !handles.empty()) {
        const auto [s, h] = handles[rng() % handles.size()];
        AmendOrder a{};
        a.handle = h;
        a.symbol_id = sym;
        a.new_quantity = 1 + static_cast<Qty>(rng() % 80);
        a.new_price = rng() % 2 ? 10'000 + static_cast<Price>(rng() % 201) - 100 : 0;
        d.send(a, s);
    } else if (kind < 90) {
        d.advance((rng() % 400) * kNsPerMs);
    } else if (kind < 92) {
        SetMarketModel m{};
        m.symbol_id = sym;
        m.model = rng() % 2 ? MarketModel::Batch : MarketModel::Continuous;
        m.batch_interval_ns = (10 + rng() % 200) * kNsPerMs;
        d.send(m);
    } else if (kind < 94) {
        CancelAll c{};
        c.symbol_id = rng() % 2 ? sym : 0;
        d.send(c, who);
    } else if (kind < 96 && !handles.empty()) {
        const auto [s, h] = handles[rng() % handles.size()];
        DuplicateHandle dup{};
        dup.handle = h;
        dup.target_session = traders[rng() % traders.size()];
        dup.access = static_cast<u32>(rng() % 8);
        d.send(dup, s);
        for (const Slot& m : d.out.msgs) {
            if (m.type() == MsgType::HandleReply && m.get<HandleReply>().request_id == 0) {
                handles.emplace_back(m.header.session_id, m.get<HandleReply>().new_handle);
            }
        }
    } else if (kind < 97) {
        ExpireDayOrders e{};
        e.symbol_id = sym;
        d.send(e);
    } else if (kind < 98 && !handles.empty()) {
        const auto [s, h] = handles[rng() % handles.size()];
        CloseHandle c{};
        c.handle = h;
        d.send(c, s);
    } else {
        // Garbage: an unknown message type must be rejected without touching state.
        Slot s{};
        s.header.type = 999;
        s.header.length = 8;
        s.header.session_id = who;
        s.header.seq = ++d.seq;
        s.header.logical_time_ns = d.time_ns;
        d.journal.push_back(s);
        d.out.clear();
        d.core.apply(s, d.out);
    }
}

struct ChaosWorld {
    Driver d;
    std::vector<SessionId> traders;
    std::vector<SymbolId> syms{11, 12};
    std::vector<std::pair<SessionId, Handle>> handles;

    explicit ChaosWorld(u32 taker_bps, u32 maker_bps) {
        d.genesis(taker_bps, maker_bps, 20'000 * kCashPerQuote);  // small balances: collateral rejects happen
        d.add_symbol(11, "CHA", 10'000, 500, MarketModel::Continuous, 0, 300);
        d.add_symbol(12, "OS", 10'000, 500, MarketModel::Batch, 50 * kNsPerMs, 0);
        for (int i = 0; i < 5; ++i) {
            traders.push_back(d.logon("c" + std::to_string(i)));
        }
    }
};

}  // namespace

KX_TEST(chaos_invariants_hold_after_every_message) {
    for (const u64 seed : {11ULL, 12ULL, 13ULL, 14ULL}) {
        ChaosWorld w(static_cast<u32>(seed % 3) * 5, static_cast<u32>(seed % 2) * 2);
        std::mt19937_64 rng(seed);
        for (int step = 0; step < 4'000; ++step) {
            chaos_step(w.d, rng, w.traders, w.handles, w.syms);
            const std::string inv = w.d.core.check_invariants();
            if (!inv.empty()) {
                record_failure(__FILE__, __LINE__,
                               "seed " + std::to_string(seed) + " step " + std::to_string(step) + ": " + inv);
                return;
            }
        }
        CHECK(w.d.core.stats().trades > 0);
        CHECK(w.d.core.stats().orders_rejected > 0);
    }
}

KX_TEST(replay_and_snapshot_reproduce_state_and_outputs_exactly) {
    ChaosWorld w(5, 1);
    std::mt19937_64 rng(99);
    std::vector<u8> snap;
    std::size_t snap_at = 0;
    std::vector<std::vector<Slot>> outputs;
    for (int step = 0; step < 3'000; ++step) {
        const std::size_t before = w.d.journal.size();
        chaos_step(w.d, rng, w.traders, w.handles, w.syms);
        (void)before;
        if (step == 1'500) {
            snap = w.d.core.snapshot();
            snap_at = w.d.journal.size();
        }
    }
    const u64 want = w.d.core.state_hash();

    // 1. Full journal replay into a fresh core: same hash.
    ExchangeCore replay;
    std::vector<Slot> replay_out_all;
    Outputs out;
    for (const Slot& s : w.d.journal) {
        out.clear();
        replay.apply(s, out);
        replay_out_all.insert(replay_out_all.end(), out.msgs.begin(), out.msgs.end());
    }
    CHECK_EQ(replay.state_hash(), want);

    // 2. Snapshot + tail: same hash, and the tail produces byte-identical outputs.
    ExchangeCore resumed;
    resumed.restore(snap);
    ExchangeCore reference;
    std::vector<Slot> ref_tail;
    std::vector<Slot> res_tail;
    for (std::size_t i = 0; i < w.d.journal.size(); ++i) {
        out.clear();
        reference.apply(w.d.journal[i], out);
        if (i >= snap_at) {
            ref_tail.insert(ref_tail.end(), out.msgs.begin(), out.msgs.end());
            out.clear();
            resumed.apply(w.d.journal[i], out);
            res_tail.insert(res_tail.end(), out.msgs.begin(), out.msgs.end());
        }
    }
    CHECK_EQ(resumed.state_hash(), want);
    REQUIRE_EQ(res_tail.size(), ref_tail.size());
    CHECK(std::memcmp(res_tail.data(), ref_tail.data(), res_tail.size() * sizeof(Slot)) == 0);
    CHECK(resumed.check_invariants().empty());
}
