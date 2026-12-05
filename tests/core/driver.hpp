#pragma once
// Test driver: plays the sequencer for an ExchangeCore (stamps seq + logical time).

#include "kx/core/exchange.hpp"

#include <string_view>
#include <vector>

namespace kx::test {

using namespace kx::core;
using namespace kx::schema;

struct Driver {
    ExchangeCore core;
    u64 seq{0};
    u64 time_ns{1'700'000'000ULL * kNsPerSec};  // some day in Nov 2023
    Outputs out;
    std::vector<Slot> journal;  // every input, for replay tests
    u32 next_ring{1};
    u64 next_request{1};

    template <class M>
    Outputs& send(const M& msg, SessionId session = 0) {
        Slot s = make_slot(msg, session);
        s.header.seq = ++seq;
        s.header.logical_time_ns = time_ns;
        journal.push_back(s);
        out.clear();
        core.apply(s, out);
        return out;
    }

    void advance(u64 ns) {
        time_ns += ns;
        Tick t{};
        t.logical_time_ns = time_ns;
        send(t);
    }

    void genesis(u32 taker_bps = 0, u32 maker_bps = 0, Cash default_cash = 1'000'000 * kCashPerQuote) {
        Genesis g{};
        g.default_cash = default_cash;
        g.epoch_time_ns = time_ns;
        g.taker_fee_bps = taker_bps;
        g.maker_fee_bps = maker_bps;
        send(g);
    }

    SymbolId add_symbol(SymbolId id, std::string_view name, Price ref, Qty inventory = 1'000'000,
                        MarketModel model = MarketModel::Continuous, u64 batch_ns = 0, u32 breaker_bps = 0) {
        AddSymbol a{};
        set_str(a.name, name);
        a.symbol_id = id;
        a.tick_value = 1;
        a.price_scale = 100;
        a.qty_scale = 1;
        a.reference_price = ref;
        a.max_order_quantity = 1'000'000'000;
        a.default_inventory = inventory;
        a.ladder_bits = 16;
        a.max_orders = 1u << 16;
        a.collar_bps = 500;
        a.breaker_bps = breaker_bps;
        a.breaker_window_ms = 60'000;
        a.breaker_halt_ms = 5'000;
        a.model = model;
        a.batch_interval_ns = batch_ns;
        send(a);
        return id;
    }

    SessionId logon(std::string_view user, u32 privileges = static_cast<u32>(Privilege::Trade), u32 ring = 0,
                    bool cancel_on_disconnect = true) {
        Logon l{};
        l.request_id = next_request++;
        set_str(l.username, user);
        l.ring_slot = ring == 0 ? next_ring++ : ring;
        l.privileges = privileges;
        l.scheduler_tickets = 100;
        l.cancel_on_disconnect = cancel_on_disconnect ? 1 : 0;
        send(l);
        for (const Slot& s : out.msgs) {
            if (s.type() == MsgType::LogonReply) {
                return s.get<LogonReply>().session_id;
            }
        }
        return 0;
    }

    Outputs& order(SessionId s, SymbolId sym, Side side, Price px, Qty qty, TimeInForce tif = TimeInForce::GTC,
                   OrderType type = OrderType::Limit, u64 cl_id = 0) {
        NewOrder o{};
        o.price = px;
        o.quantity = qty;
        o.client_order_id = cl_id;
        o.symbol_id = sym;
        o.side = side;
        o.order_type = type;
        o.time_in_force = tif;
        o.stp_mode = StpMode::CancelNewest;
        return send(o, s);
    }

    Outputs& send_order(SessionId s, const NewOrder& o) { return send(o, s); }

    // The handle the last Ack in 'out' carried (0 if none).
    Handle last_handle() const {
        for (const Slot& s : out.msgs) {
            if (s.type() == MsgType::ExecReport && s.get<ExecReport>().exec_type == ExecType::Ack) {
                return s.get<ExecReport>().handle;
            }
        }
        return 0;
    }

    std::vector<ExecReport> reports(SessionId s, ExecType t) const {
        std::vector<ExecReport> v;
        for (const Slot& m : out.msgs) {
            if (m.type() == MsgType::ExecReport && m.header.session_id == s && m.get<ExecReport>().exec_type == t) {
                v.push_back(m.get<ExecReport>());
            }
        }
        return v;
    }

    std::vector<TradePrint> trades() const {
        std::vector<TradePrint> v;
        for (const Slot& m : out.msgs) {
            if (m.type() == MsgType::TradePrint) {
                v.push_back(m.get<TradePrint>());
            }
        }
        return v;
    }

    RejectReason last_reject() const {
        for (const Slot& m : out.msgs) {
            if (m.type() == MsgType::ExecReport && m.get<ExecReport>().exec_type == ExecType::Reject) {
                return m.get<ExecReport>().reject_reason;
            }
        }
        return RejectReason::None;
    }
};

}  // namespace kx::test
