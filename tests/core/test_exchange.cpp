// Scenario tests for ExchangeCore: one behaviour per test, invariants checked after each.

#include "driver.hpp"

#include <cstring>
#include "kx_test.hpp"

using namespace kx::test;

namespace {

constexpr SymbolId kSym = 7;
constexpr u32 kHouse = static_cast<u32>(Privilege::Trade) | static_cast<u32>(Privilege::MarketDataSource);

struct World {
    Driver d;
    SessionId alice{0};
    SessionId bob{0};
    SessionId carol{0};

    explicit World(MarketModel model = MarketModel::Continuous, u64 batch_ns = 0, u32 breaker_bps = 0,
                   u32 taker_bps = 0, u32 maker_bps = 0) {
        d.genesis(taker_bps, maker_bps);
        d.add_symbol(kSym, "KXT", 10'000, 1'000, model, batch_ns, breaker_bps);
        alice = d.logon("alice");
        bob = d.logon("bob");
        carol = d.logon("carol");
    }
    void ok() {
        const std::string e = d.core.check_invariants();
        if (!e.empty()) {
            ::kx::test::record_failure(__FILE__, __LINE__, "invariant: " + e);
        }
    }
};

}  // namespace

KX_TEST(logon_creates_accounts_with_default_balances) {
    World w;
    CHECK(w.alice != 0);
    CHECK(w.alice != w.bob);
    const Session* s = w.d.core.session(w.alice);
    REQUIRE(s != nullptr);
    const Account& a = w.d.core.ledger().account(s->account);
    CHECK_EQ(a.cash, 1'000'000 * kCashPerQuote);
    CHECK_EQ(a.positions[0].quantity, 1'000);
    w.ok();
}

KX_TEST(limit_orders_rest_then_cross_at_maker_price) {
    World w;
    w.d.order(w.alice, kSym, Side::Sell, 10'010, 50);
    CHECK_EQ(w.d.reports(w.alice, ExecType::Ack).size(), 1u);
    w.d.order(w.alice, kSym, Side::Sell, 10'005, 30);
    w.d.order(w.bob, kSym, Side::Buy, 10'020, 60);
    const auto trades = w.d.trades();
    REQUIRE_EQ(trades.size(), 2u);
    CHECK_EQ(trades[0].price, 10'005);  // best price first, at the maker's price
    CHECK_EQ(trades[0].quantity, 30);
    CHECK_EQ(trades[1].price, 10'010);
    CHECK_EQ(trades[1].quantity, 30);
    CHECK_EQ(trades[1].aggressor_side, Side::Buy);
    const auto v = w.d.core.view(kSym, 5);
    REQUIRE_EQ(v.asks.size(), 1u);
    CHECK_EQ(v.asks[0].quantity, 20);
    CHECK(v.bids.empty());
    CHECK_EQ(v.last_price, 10'010);
    w.ok();
}

KX_TEST(price_time_priority_within_a_level) {
    World w;
    w.d.order(w.alice, kSym, Side::Buy, 9'990, 10, TimeInForce::GTC, OrderType::Limit, 1);
    w.d.order(w.carol, kSym, Side::Buy, 9'990, 10, TimeInForce::GTC, OrderType::Limit, 2);
    w.d.order(w.bob, kSym, Side::Sell, 9'990, 15);
    const auto trades = w.d.trades();
    REQUIRE_EQ(trades.size(), 2u);
    CHECK_EQ(w.d.reports(w.alice, ExecType::Fill).size(), 1u);
    CHECK_EQ(w.d.reports(w.carol, ExecType::PartialFill).size(), 1u);
    CHECK_EQ(w.d.reports(w.carol, ExecType::PartialFill)[0].leaves_quantity, 5);
    w.ok();
}

KX_TEST(ioc_and_fok_semantics) {
    World w;
    w.d.order(w.alice, kSym, Side::Sell, 10'000, 10);
    // IOC takes what it can and cancels the rest.
    w.d.order(w.bob, kSym, Side::Buy, 10'000, 25, TimeInForce::IOC);
    CHECK_EQ(w.d.trades().size(), 1u);
    CHECK_EQ(w.d.reports(w.bob, ExecType::Canceled).size(), 1u);
    CHECK(w.d.core.view(kSym, 5).bids.empty());
    // FOK that cannot fill completely does nothing at all.
    w.d.order(w.alice, kSym, Side::Sell, 10'000, 10);
    w.d.order(w.bob, kSym, Side::Buy, 10'000, 11, TimeInForce::FOK);
    CHECK(w.d.trades().empty());
    REQUIRE_EQ(w.d.reports(w.bob, ExecType::Canceled).size(), 1u);
    CHECK_EQ(w.d.reports(w.bob, ExecType::Canceled)[0].reject_reason, RejectReason::FokNotFillable);
    w.d.order(w.bob, kSym, Side::Buy, 10'000, 10, TimeInForce::FOK);
    CHECK_EQ(w.d.trades().size(), 1u);
    w.ok();
}

KX_TEST(market_orders_are_collared_and_never_rest) {
    World w;
    w.d.order(w.alice, kSym, Side::Sell, 10'100, 5);
    w.d.order(w.alice, kSym, Side::Sell, 20'000, 5);  // far outside the 5% collar
    w.d.order(w.bob, kSym, Side::Buy, 0, 10, TimeInForce::IOC, OrderType::Market);
    const auto t = w.d.trades();
    REQUIRE_EQ(t.size(), 1u);
    CHECK_EQ(t[0].price, 10'100);
    CHECK_EQ(w.d.reports(w.bob, ExecType::Canceled).size(), 1u);  // the remainder
    CHECK_EQ(w.d.core.view(kSym, 5).asks.size(), 1u);
    w.ok();
}

KX_TEST(post_only_rejects_when_it_would_take) {
    World w;
    w.d.order(w.alice, kSym, Side::Sell, 10'000, 5);
    NewOrder o{};
    o.price = 10'000;
    o.quantity = 5;
    o.symbol_id = kSym;
    o.side = Side::Buy;
    o.order_type = OrderType::Limit;
    o.time_in_force = TimeInForce::GTC;
    o.flags = static_cast<u8>(OrderFlag::PostOnly);
    w.d.send_order(w.bob, o);
    CHECK_EQ(w.d.last_reject(), RejectReason::PostOnlyWouldCross);
    o.price = 9'999;
    w.d.send_order(w.bob, o);
    CHECK_EQ(w.d.reports(w.bob, ExecType::Ack).size(), 1u);
    w.ok();
}

KX_TEST(iceberg_shows_display_size_and_refills_at_back) {
    World w;
    NewOrder ice{};
    ice.price = 10'000;
    ice.quantity = 100;
    ice.display_quantity = 10;
    ice.symbol_id = kSym;
    ice.side = Side::Sell;
    ice.order_type = OrderType::Limit;
    ice.time_in_force = TimeInForce::GTC;
    w.d.send_order(w.alice, ice);
    auto v = w.d.core.view(kSym, 5);
    REQUIRE_EQ(v.asks.size(), 1u);
    CHECK_EQ(v.asks[0].quantity, 10);  // only the tip is visible
    w.d.order(w.carol, kSym, Side::Sell, 10'000, 10);
    // Buy 15: iceberg tip (10) then carol (5) - the refill went behind carol.
    w.d.order(w.bob, kSym, Side::Buy, 10'000, 15);
    const auto t = w.d.trades();
    REQUIRE_EQ(t.size(), 2u);
    CHECK_EQ(w.d.reports(w.carol, ExecType::PartialFill).size(), 1u);
    v = w.d.core.view(kSym, 5);
    CHECK_EQ(v.asks[0].quantity, 15);  // carol's 5 + refreshed tip 10
    // A large taker eats through all reserve slices.
    w.d.order(w.bob, kSym, Side::Buy, 10'000, 95);
    Qty traded = 0;
    for (const auto& tp : w.d.trades()) {
        traded += tp.quantity;
    }
    CHECK_EQ(traded, 95);
    CHECK(w.d.core.view(kSym, 5).asks.empty());
    w.ok();
}

KX_TEST(stop_orders_trigger_on_last_trade) {
    World w;
    NewOrder stop{};
    stop.quantity = 5;
    stop.stop_price = 10'050;
    stop.symbol_id = kSym;
    stop.side = Side::Buy;
    stop.order_type = OrderType::Stop;
    stop.time_in_force = TimeInForce::GTC;
    w.d.send_order(w.carol, stop);
    CHECK_EQ(w.d.reports(w.carol, ExecType::Ack).size(), 1u);
    w.d.order(w.alice, kSym, Side::Sell, 10'050, 1);
    w.d.order(w.alice, kSym, Side::Sell, 10'060, 10);
    w.d.order(w.bob, kSym, Side::Buy, 10'050, 1);  // prints 10'050 -> triggers carol
    CHECK_EQ(w.d.reports(w.carol, ExecType::Triggered).size(), 1u);
    const auto t = w.d.trades();
    REQUIRE_EQ(t.size(), 2u);
    CHECK_EQ(t[1].price, 10'060);
    CHECK_EQ(t[1].quantity, 5);
    w.ok();
}

KX_TEST(stop_cascade_runs_to_fixpoint) {
    World w;
    // Sell stops at 9'990 and 9'980; the first one's trade triggers the second.
    for (const Price sp : {Price{9'990}, Price{9'980}}) {
        NewOrder s{};
        s.quantity = 1;
        s.price = sp - 20;
        s.stop_price = sp;
        s.symbol_id = kSym;
        s.side = Side::Sell;
        s.order_type = OrderType::StopLimit;
        s.time_in_force = TimeInForce::GTC;
        w.d.send_order(w.carol, s);
    }
    w.d.order(w.bob, kSym, Side::Buy, 9'990, 1);
    w.d.order(w.bob, kSym, Side::Buy, 9'980, 1);
    w.d.order(w.bob, kSym, Side::Buy, 9'970, 1);
    w.d.order(w.alice, kSym, Side::Sell, 9'990, 1);  // print 9'990
    const auto t = w.d.trades();
    REQUIRE_EQ(t.size(), 3u);
    CHECK_EQ(t[1].price, 9'980);
    CHECK_EQ(t[2].price, 9'970);
    CHECK_EQ(w.d.reports(w.carol, ExecType::Triggered).size(), 2u);
    w.ok();
}

KX_TEST(self_trade_prevention_modes) {
    World w;
    auto self_order = [&](Side side, Price px, Qty q, StpMode mode) {
        NewOrder o{};
        o.price = px;
        o.quantity = q;
        o.symbol_id = kSym;
        o.side = side;
        o.order_type = OrderType::Limit;
        o.time_in_force = TimeInForce::GTC;
        o.stp_mode = mode;
        return w.d.send_order(w.alice, o);
    };
    self_order(Side::Sell, 10'000, 10, StpMode::CancelNewest);
    self_order(Side::Buy, 10'000, 5, StpMode::CancelNewest);
    CHECK(w.d.trades().empty());
    CHECK_EQ(w.d.core.view(kSym, 5).asks[0].quantity, 10);  // resting kept
    self_order(Side::Buy, 10'000, 5, StpMode::CancelOldest);
    CHECK(w.d.core.view(kSym, 5).asks.empty());
    CHECK_EQ(w.d.core.view(kSym, 5).bids[0].quantity, 5);  // newest rests
    self_order(Side::Sell, 10'000, 3, StpMode::Decrement);
    CHECK(w.d.trades().empty());
    CHECK_EQ(w.d.core.view(kSym, 5).bids[0].quantity, 2);
    CHECK(w.d.core.view(kSym, 5).asks.empty());
    self_order(Side::Sell, 10'000, 3, StpMode::CancelBoth);
    CHECK(w.d.core.view(kSym, 5).bids.empty());
    CHECK(w.d.core.view(kSym, 5).asks.empty());
    CHECK(w.d.core.stats().stp_events >= 4);
    w.ok();
}

KX_TEST(amend_down_keeps_priority_amend_up_loses_it) {
    World w;
    w.d.order(w.alice, kSym, Side::Buy, 9'990, 10);
    const Handle ha = w.d.last_handle();
    w.d.order(w.carol, kSym, Side::Buy, 9'990, 10);
    AmendOrder a{};
    a.handle = ha;
    a.symbol_id = kSym;
    a.new_quantity = 6;
    w.d.send(a, w.alice);
    CHECK_EQ(w.d.reports(w.alice, ExecType::Amended).size(), 1u);
    w.d.order(w.bob, kSym, Side::Sell, 9'990, 6);
    CHECK_EQ(w.d.reports(w.alice, ExecType::Fill).size(), 1u);  // still first in line

    w.d.order(w.alice, kSym, Side::Buy, 9'990, 4);
    const Handle hb = w.d.last_handle();
    a.handle = hb;
    a.new_quantity = 8;  // up -> back of the queue (behind carol's remaining 10)
    w.d.send(a, w.alice);
    w.d.order(w.bob, kSym, Side::Sell, 9'990, 10);
    CHECK_EQ(w.d.reports(w.carol, ExecType::Fill).size(), 1u);
    CHECK(w.d.reports(w.alice, ExecType::Fill).empty());
    w.ok();
}

KX_TEST(cancel_by_handle_and_stale_handles) {
    World w;
    w.d.order(w.alice, kSym, Side::Buy, 9'990, 10);
    const Handle h = w.d.last_handle();
    CancelOrder c{};
    c.handle = h;
    c.symbol_id = kSym;
    w.d.send(c, w.alice);
    CHECK_EQ(w.d.reports(w.alice, ExecType::Canceled).size(), 1u);
    w.d.send(c, w.alice);  // the handle died with the order
    CHECK_EQ(w.d.last_reject(), RejectReason::UnknownHandle);
    // Bob cannot use alice's handle value: handles are per-session.
    w.d.order(w.alice, kSym, Side::Buy, 9'990, 10);
    c.handle = w.d.last_handle();
    w.d.send(c, w.bob);
    CHECK_EQ(w.d.last_reject(), RejectReason::UnknownHandle);
    CHECK_EQ(w.d.core.view(kSym, 5).bids.size(), 1u);
    w.ok();
}

KX_TEST(duplicate_handle_with_reduced_access) {
    World w;
    w.d.order(w.alice, kSym, Side::Buy, 9'990, 10);
    const Handle h = w.d.last_handle();
    DuplicateHandle dup{};
    dup.request_id = 77;
    dup.handle = h;
    dup.target_session = w.bob;
    dup.access = static_cast<u32>(Access::Query) | static_cast<u32>(Access::Cancel);
    w.d.send(dup, w.alice);
    Handle bobs = 0;
    for (const Slot& s : w.d.out.msgs) {
        if (s.type() == MsgType::HandleReply && s.header.session_id == w.alice) {
            CHECK_EQ(s.get<HandleReply>().request_id, 77u);
            bobs = s.get<HandleReply>().new_handle;
        }
    }
    REQUIRE(bobs != 0);
    // Bob may cancel but not amend (no Amend right).
    AmendOrder a{};
    a.handle = bobs;
    a.symbol_id = kSym;
    a.new_quantity = 1;
    w.d.send(a, w.bob);
    CHECK_EQ(w.d.last_reject(), RejectReason::AccessDenied);
    CancelOrder c{};
    c.handle = bobs;
    c.symbol_id = kSym;
    w.d.send(c, w.bob);
    CHECK_EQ(w.d.reports(w.alice, ExecType::Canceled).size(), 1u);  // owner hears it
    CHECK_EQ(w.d.reports(w.bob, ExecType::Canceled).size(), 1u);    // and so does the delegate
    w.ok();
}

KX_TEST(insufficient_collateral_is_refused_up_front) {
    World w;
    // 1'000'000 quote of cash; price 10'000 ticks x tick value 1 = 10'000 cash units per lot.
    w.d.order(w.alice, kSym, Side::Sell, 10'000, 1'001);  // owns 1'000 lots
    CHECK_EQ(w.d.last_reject(), RejectReason::InsufficientCollateral);
    w.d.order(w.alice, kSym, Side::Sell, 10'000, 600);
    w.d.order(w.alice, kSym, Side::Sell, 10'000, 401);  // 600 already promised
    CHECK_EQ(w.d.last_reject(), RejectReason::InsufficientCollateral);
    // 1e14 cash units buy 1e10 lots at 10'000: ten orders of 1e9 use it all, the eleventh is refused.
    for (int i = 0; i < 10; ++i) {
        w.d.order(w.bob, kSym, Side::Buy, 10'000, 1'000'000'000);
        REQUIRE_EQ(w.d.last_reject(), RejectReason::None);
    }
    w.d.order(w.bob, kSym, Side::Buy, 10'000, 1);
    CHECK_EQ(w.d.last_reject(), RejectReason::InsufficientCollateral);
    CHECK_EQ(w.d.core.ledger().available_cash(w.d.core.session(w.bob)->account), 0);
    w.ok();
}

KX_TEST(fees_flow_to_the_exchange_account) {
    World w(MarketModel::Continuous, 0, 0, /*taker*/ 10, /*maker*/ 2);
    w.d.order(w.alice, kSym, Side::Sell, 10'000, 100);
    w.d.order(w.bob, kSym, Side::Buy, 10'000, 100);
    const Cash n = 10'000 * 100;
    const Account& ex = w.d.core.ledger().account(Ledger::kExchangeAccount);
    CHECK_EQ(ex.cash, n * 10 / 10'000 + n * 2 / 10'000);
    w.ok();
}

KX_TEST(gtd_and_day_orders_expire_on_logical_time) {
    World w;
    NewOrder o{};
    o.price = 9'000;
    o.quantity = 1;
    o.symbol_id = kSym;
    o.side = Side::Buy;
    o.order_type = OrderType::Limit;
    o.time_in_force = TimeInForce::GTD;
    o.expire_time_ns = w.d.time_ns + 250 * kNsPerMs;
    w.d.send_order(w.alice, o);
    o.time_in_force = TimeInForce::Day;
    w.d.send_order(w.bob, o);
    CHECK_EQ(w.d.core.view(kSym, 5).bids[0].orders, 2u);
    w.d.advance(249 * kNsPerMs);
    CHECK(w.d.reports(w.alice, ExecType::Expired).empty());
    w.d.advance(2 * kNsPerMs);
    CHECK_EQ(w.d.reports(w.alice, ExecType::Expired).size(), 1u);
    w.d.advance(kNsPerDay);
    CHECK_EQ(w.d.reports(w.bob, ExecType::Expired).size(), 1u);
    CHECK(w.d.core.view(kSym, 5).bids.empty());
    // A GTD already in the past is refused.
    o.time_in_force = TimeInForce::GTD;
    o.expire_time_ns = w.d.time_ns - 1;
    w.d.send_order(w.alice, o);
    CHECK_EQ(w.d.last_reject(), RejectReason::InvalidExpireTime);
    w.ok();
}

KX_TEST(deadlines_fire_even_without_an_explicit_tick) {
    World w;
    NewOrder o{};
    o.price = 9'000;
    o.quantity = 1;
    o.symbol_id = kSym;
    o.side = Side::Buy;
    o.order_type = OrderType::Limit;
    o.time_in_force = TimeInForce::GTD;
    o.expire_time_ns = w.d.time_ns + 10 * kNsPerMs;
    w.d.send_order(w.alice, o);
    w.d.time_ns += 20 * kNsPerMs;
    w.d.order(w.bob, kSym, Side::Sell, 9'000, 1);  // arrives after the expiry: must not trade
    CHECK(w.d.trades().empty());
    CHECK_EQ(w.d.reports(w.alice, ExecType::Expired).size(), 1u);
    w.ok();
}

KX_TEST(batch_auction_uncrosses_at_one_price) {
    World w(MarketModel::Batch, 100 * kNsPerMs);
    w.d.order(w.alice, kSym, Side::Sell, 9'990, 10);
    w.d.order(w.alice, kSym, Side::Sell, 10'000, 10);
    w.d.order(w.bob, kSym, Side::Buy, 10'010, 15);
    w.d.order(w.carol, kSym, Side::Buy, 9'995, 10);
    CHECK(w.d.trades().empty());  // nothing trades between auctions
    auto v = w.d.core.view(kSym, 5);
    CHECK(v.indicative_volume > 0);
    w.d.advance(100 * kNsPerMs);
    const auto t = w.d.trades();
    Qty vol = 0;
    for (const auto& tp : t) {
        CHECK_EQ(tp.price, t[0].price);  // uniform price
        CHECK(tp.is_auction == 1);
        vol += tp.quantity;
    }
    CHECK_EQ(vol, 15);  // max executable volume (at 10'000 or 10'010: 15 either way)
    v = w.d.core.view(kSym, 5);
    if (!v.bids.empty() && !v.asks.empty()) {
        CHECK(v.bids[0].price < v.asks[0].price);
    }
    CHECK_EQ(v.indicative_volume, 0);
    w.ok();
}

KX_TEST(batch_auction_pro_rata_on_the_marginal_level) {
    World w(MarketModel::Batch, 100 * kNsPerMs);
    w.d.order(w.alice, kSym, Side::Buy, 10'000, 30);
    w.d.order(w.carol, kSym, Side::Buy, 10'000, 10);
    w.d.order(w.bob, kSym, Side::Sell, 10'000, 20);
    w.d.advance(100 * kNsPerMs);
    Qty alice_q = 0;
    Qty carol_q = 0;
    for (const Slot& s : w.d.out.msgs) {
        if (s.type() != MsgType::ExecReport) {
            continue;
        }
        const auto& r = s.get<ExecReport>();
        if (r.exec_type == ExecType::Fill || r.exec_type == ExecType::PartialFill) {
            (s.header.session_id == w.alice ? alice_q : s.header.session_id == w.carol ? carol_q : alice_q) +=
                s.header.session_id == w.bob ? 0 : r.last_quantity;
        }
    }
    CHECK_EQ(alice_q, 15);  // 30/40 of 20
    CHECK_EQ(carol_q, 5);   // 10/40 of 20
    w.ok();
}

KX_TEST(batch_mode_ioc_lives_for_exactly_one_auction) {
    World w(MarketModel::Batch, 100 * kNsPerMs);
    w.d.order(w.bob, kSym, Side::Buy, 9'000, 10, TimeInForce::IOC);
    w.d.advance(100 * kNsPerMs);
    CHECK_EQ(w.d.reports(w.bob, ExecType::Canceled).size(), 1u);
    CHECK(w.d.core.view(kSym, 5).bids.empty());
    w.d.order(w.bob, kSym, Side::Buy, 9'000, 10, TimeInForce::FOK);
    CHECK_EQ(w.d.last_reject(), RejectReason::InvalidOrderType);
    w.ok();
}

KX_TEST(switching_models_uncrosses_then_trades_continuously) {
    World w(MarketModel::Batch, 1'000 * kNsPerMs);
    w.d.order(w.alice, kSym, Side::Sell, 10'000, 5);
    w.d.order(w.bob, kSym, Side::Buy, 10'000, 5);
    CHECK(w.d.trades().empty());
    SetMarketModel m{};
    m.symbol_id = kSym;
    m.model = MarketModel::Continuous;
    w.d.send(m);
    CHECK_EQ(w.d.trades().size(), 1u);
    w.d.order(w.alice, kSym, Side::Sell, 10'000, 5);
    w.d.order(w.bob, kSym, Side::Buy, 10'000, 5);
    CHECK_EQ(w.d.trades().size(), 1u);
    w.ok();
}

KX_TEST(circuit_breaker_halts_and_reopens_with_an_auction) {
    World w(MarketModel::Continuous, 0, /*breaker*/ 500);  // 5%
    w.d.order(w.alice, kSym, Side::Sell, 10'000, 1);
    w.d.order(w.bob, kSym, Side::Buy, 10'000, 1);  // sets the breaker reference
    w.d.order(w.alice, kSym, Side::Sell, 10'400, 1);
    w.d.order(w.alice, kSym, Side::Sell, 10'600, 5);
    w.d.order(w.bob, kSym, Side::Buy, 10'700, 8);  // 10'400 ok, 10'600 is +6% -> halt, 2 left over
    const auto t = w.d.trades();
    REQUIRE(t.size() >= 2u);
    CHECK_EQ(w.d.core.book(kSym)->state, TradingState::Halted);
    // During the halt orders queue up but nothing trades.
    w.d.order(w.carol, kSym, Side::Sell, 10'500, 3);
    CHECK(w.d.trades().empty());
    w.d.advance(5'001 * kNsPerMs);
    CHECK_EQ(w.d.core.book(kSym)->state, TradingState::Open);
    REQUIRE(!w.d.trades().empty());
    CHECK(w.d.trades()[0].is_auction == 1);
    CHECK_EQ(w.d.trades()[0].quantity, 2);
    CHECK_EQ(w.d.core.stats().halts, 1u);
    w.ok();
}

KX_TEST(ring_death_cancels_every_order_of_that_process) {
    World w;
    const SessionId dave = w.d.logon("dave", static_cast<u32>(Privilege::Trade), 42, /*cod*/ false);
    w.d.order(dave, kSym, Side::Buy, 9'000, 10);
    w.d.order(dave, kSym, Side::Sell, 11'000, 10);
    w.d.order(w.alice, kSym, Side::Buy, 9'000, 10);
    RingDied rd{};
    rd.ring_slot = 42;
    w.d.send(rd);
    const auto v = w.d.core.view(kSym, 5);
    CHECK(v.asks.empty());
    REQUIRE_EQ(v.bids.size(), 1u);
    CHECK_EQ(v.bids[0].orders, 1u);
    CHECK(w.d.core.session(dave)->alive == false);
    // A dead session's orders are refused.
    w.d.order(dave, kSym, Side::Buy, 9'000, 1);
    CHECK(w.d.out.msgs.empty());
    w.ok();
}

KX_TEST(admin_messages_need_privileges) {
    World w;
    Deposit dep{};
    dep.account_id = 1;
    dep.amount = 5;
    const Cash before = w.d.core.ledger().minted_cash();
    w.d.send(dep, w.alice);  // not an admin
    CHECK_EQ(w.d.core.ledger().minted_cash(), before);
    SetReference ref{};
    ref.symbol_id = kSym;
    ref.price = 1;
    w.d.send(ref, w.alice);
    CHECK_EQ(w.d.core.book(kSym)->reference, 10'000);
    const SessionId feed = w.d.logon("BINANCE", kHouse);
    w.d.send(ref, feed);
    CHECK_EQ(w.d.core.book(kSym)->reference, 1);
    w.ok();
}

KX_TEST(validation_rejects_bad_orders) {
    World w;
    w.d.order(w.alice, 999, Side::Buy, 100, 1);
    CHECK_EQ(w.d.last_reject(), RejectReason::UnknownSymbol);
    w.d.order(w.alice, kSym, Side::Buy, 100, 0);
    CHECK_EQ(w.d.last_reject(), RejectReason::InvalidQuantity);
    w.d.order(w.alice, kSym, Side::Buy, 0, 1);
    CHECK_EQ(w.d.last_reject(), RejectReason::InvalidPrice);
    w.d.order(w.alice, kSym, Side::Buy, 9'000, 1, TimeInForce::GTC, OrderType::Limit, 5);
    // A live bid at 9'000 pins the 65536-tick bid ladder: 200'000 ticks away cannot fit.
    w.d.order(w.alice, kSym, Side::Buy, 10'000 + 200'000, 1);
    CHECK_EQ(w.d.last_reject(), RejectReason::PriceOutsideBand);
    w.d.order(w.alice, kSym, Side::Buy, 9'000, 1, TimeInForce::GTC, OrderType::Limit, 5);
    CHECK_EQ(w.d.last_reject(), RejectReason::DuplicateClientOrderId);
    w.ok();
}

KX_TEST(snapshot_restore_is_exact) {
    World w;
    w.d.order(w.alice, kSym, Side::Sell, 10'010, 50, TimeInForce::GTC, OrderType::Limit, 11);
    w.d.order(w.bob, kSym, Side::Buy, 9'990, 40);
    NewOrder s{};
    s.quantity = 3;
    s.price = 10'200;
    s.stop_price = 10'100;
    s.symbol_id = kSym;
    s.side = Side::Buy;
    s.order_type = OrderType::StopLimit;
    s.time_in_force = TimeInForce::GTD;
    s.expire_time_ns = w.d.time_ns + kNsPerSec;
    w.d.send_order(w.carol, s);
    const auto snap = w.d.core.snapshot();
    ExchangeCore copy;
    copy.restore(snap);
    CHECK_EQ(copy.state_hash(), w.d.core.state_hash());
    CHECK(copy.check_invariants().empty());
    // Both continue identically.
    Outputs o1;
    Outputs o2;
    NewOrder take{};
    take.price = 10'100;
    take.quantity = 60;
    take.symbol_id = kSym;
    take.side = Side::Buy;
    take.order_type = OrderType::Limit;
    take.time_in_force = TimeInForce::GTC;
    Slot slot = make_slot(take, w.bob);
    slot.header.seq = w.d.seq + 1;
    slot.header.logical_time_ns = w.d.time_ns + 2 * kNsPerSec;
    w.d.core.apply(slot, o1);
    copy.apply(slot, o2);
    REQUIRE_EQ(o1.msgs.size(), o2.msgs.size());
    for (std::size_t i = 0; i < o1.msgs.size(); ++i) {
        CHECK(std::memcmp(&o1.msgs[i], &o2.msgs[i], sizeof(Slot)) == 0);
    }
    CHECK_EQ(copy.state_hash(), w.d.core.state_hash());
}
