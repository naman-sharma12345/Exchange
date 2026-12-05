// Snapshots, state hashing and invariant checking.
//
// A snapshot is the complete logical state in a canonical byte form: two cores that applied
// the same journal produce byte-identical snapshots, so state_hash() (FNV-1a over the bytes)
// is the cheap way for a replica, a replay or a test to prove it agrees with the primary.
// Physical details (which ladder pages are committed, map bucket order) are left out.

#include "kx/core/exchange.hpp"
#include "kx/core/hash.hpp"
#include "kx/core/serialize.hpp"

#include <algorithm>
#include <sstream>
#include <stdexcept>

namespace kx::core {

using namespace kx::schema;

namespace {

constexpr u64 kSnapshotMagic = 0x3230'5041'4E53'584BULL;  // "KXSNAP02"

void put_config(ByteWriter& w, const SymbolConfig& c) {
    w.put(c.id);
    w.put_string(c.name);
    w.put(c.tick_value);
    w.put(c.price_scale);
    w.put(c.qty_scale);
    w.put(c.reference_price);
    w.put(c.max_order_quantity);
    w.put(c.default_inventory);
    w.put(c.ladder_bits);
    w.put(c.max_orders);
    w.put(c.collar_bps);
    w.put(c.breaker_bps);
    w.put(c.breaker_window_ms);
    w.put(c.breaker_halt_ms);
    w.put(c.model);
    w.put(c.batch_interval_ns);
}

SymbolConfig get_config(ByteReader& r) {
    SymbolConfig c;
    c.id = r.get<SymbolId>();
    c.name = r.get_string();
    c.tick_value = r.get<i64>();
    c.price_scale = r.get<u32>();
    c.qty_scale = r.get<u32>();
    c.reference_price = r.get<Price>();
    c.max_order_quantity = r.get<Qty>();
    c.default_inventory = r.get<Qty>();
    c.ladder_bits = r.get<u32>();
    c.max_orders = r.get<u32>();
    c.collar_bps = r.get<u32>();
    c.breaker_bps = r.get<u32>();
    c.breaker_window_ms = r.get<u32>();
    c.breaker_halt_ms = r.get<u32>();
    c.model = r.get<MarketModel>();
    c.batch_interval_ns = r.get<u64>();
    return c;
}

template <class Map>
void put_stops(ByteWriter& w, const Map& m) {
    w.put(static_cast<u64>(m.size()));
    for (const auto& [k, idx] : m) {
        w.put(k.first);
        w.put(k.second);
        w.put(idx);
    }
}

template <class Map>
void get_stops(ByteReader& r, Map& m) {
    const auto n = r.get<u64>();
    for (u64 i = 0; i < n; ++i) {
        const auto p = r.get<Price>();
        const auto s = r.get<u64>();
        const auto idx = r.get<u32>();
        m.emplace(std::make_pair(p, s), idx);
    }
}

}  // namespace

std::vector<std::uint8_t> ExchangeCore::snapshot() const {
    ByteWriter w;
    w.put(kSnapshotMagic);
    w.put(static_cast<u32>(kSchemaVersion));

    // ---- scalars
    w.put(default_cash_);
    w.put(taker_fee_bps_);
    w.put(maker_fee_bps_);
    w.put(max_handles_);
    w.put(static_cast<u8>(genesis_done_ ? 1 : 0));
    w.put(now_ns_);
    w.put(last_seq_);
    w.put(next_order_id_);
    w.put(next_trade_id_);
    w.put(next_session_id_);
    w.put(stats_);

    // ---- timers (canonical order)
    w.put_vector(timers_.entries());

    // ---- ledger
    const auto& accounts = ledger_.accounts();
    w.put(static_cast<u64>(accounts.size()));
    for (const Account& a : accounts) {
        w.put(a.id);
        w.put(a.name);
        w.put(a.cash);
        w.put(a.reserved_cash);
        w.put(a.fees_paid);
        w.put(a.trade_count);
        w.put_vector(a.positions);
        w.put_vector(a.sessions);
    }
    w.put(ledger_.minted_cash());
    w.put_vector(ledger_.minted_qty_all());

    // ---- sessions
    w.put(static_cast<u64>(sessions_.size()));
    for (const Session& s : sessions_) {
        w.put(s.id);
        w.put(s.account);
        w.put(s.ring_slot);
        w.put(s.privileges);
        w.put(s.tickets);
        w.put(static_cast<u8>(s.alive ? 1 : 0));
        w.put(static_cast<u8>(s.cancel_on_disconnect ? 1 : 0));
        w.put_vector(s.handles);
        w.put_vector(s.free_handles);
        w.put(s.live_handles);
        std::vector<std::pair<u64, OrderRef>> ids(s.by_client_id.begin(), s.by_client_id.end());
        std::sort(ids.begin(), ids.end());
        w.put(static_cast<u64>(ids.size()));
        for (const auto& [k, v] : ids) {
            w.put(k);
            w.put(v);
        }
    }

    // ---- books
    w.put(static_cast<u64>(books_.size()));
    for (const auto& bp : books_) {
        const Book& b = *bp;
        put_config(w, b.cfg);
        w.put(b.index);
        w.put(b.last_price);
        w.put(b.reference);
        w.put(b.volume);
        w.put(b.turnover);
        w.put(b.trade_count);
        w.put(b.model);
        w.put(b.batch_interval_ns);
        w.put(b.next_auction_ns);
        w.put(b.state);
        w.put(b.halt_until_ns);
        w.put(b.breaker_ref);
        w.put(b.breaker_window_start);
        w.put(b.auctions);
        w.put(b.bids.window_low());
        w.put(b.asks.window_low());
        // Order pool: every slot ever used (free ones carry generations that future refs depend on).
        w.put(b.pool.high_water());
        w.put(b.pool.used());
        w.put_bytes(&b.pool[0], static_cast<std::size_t>(b.pool.high_water()) * sizeof(Order));
        w.put_vector(b.pool.free_stack());
        // Levels, best to worst.
        for (const PriceLadder* lad : {&b.bids, &b.asks}) {
            w.put(static_cast<u64>(lad->live_levels()));
            for (auto p = lad->best(); p; p = lad->next_after(*p)) {
                w.put(*lad->find(*p));
            }
        }
        put_stops(w, b.buy_stops);
        put_stops(w, b.sell_stops);
        w.put_vector(b.pending_ioc);
    }
    return w.take();
}

void ExchangeCore::restore(const std::vector<std::uint8_t>& bytes) {
    ByteReader r(bytes.data(), bytes.size());
    if (r.get<u64>() != kSnapshotMagic) {
        throw std::runtime_error("not a KernelX snapshot");
    }
    if (r.get<u32>() != kSchemaVersion) {
        throw std::runtime_error("snapshot schema version mismatch");
    }
    default_cash_ = r.get<Cash>();
    taker_fee_bps_ = r.get<u32>();
    maker_fee_bps_ = r.get<u32>();
    max_handles_ = r.get<u32>();
    genesis_done_ = r.get<u8>() != 0;
    now_ns_ = r.get<u64>();
    last_seq_ = r.get<u64>();
    next_order_id_ = r.get<u64>();
    next_trade_id_ = r.get<u64>();
    next_session_id_ = r.get<SessionId>();
    stats_ = r.get<ExchangeStats>();
    current_seq_ = last_seq_;

    timers_.reset(now_ns_);
    for (const TimerEntry& e : r.get_vector<TimerEntry>()) {
        timers_.insert(e.expire_ns, e.key);
    }

    // ---- ledger
    ledger_ = Ledger();
    auto& accounts = ledger_.mutable_accounts();
    accounts.clear();
    const auto n_accounts = r.get<u64>();
    for (u64 i = 0; i < n_accounts; ++i) {
        Account a;
        a.id = r.get<AccountId>();
        a.name = r.get<std::array<char, 24>>();
        a.cash = r.get<Cash>();
        a.reserved_cash = r.get<Cash>();
        a.fees_paid = r.get<Cash>();
        a.trade_count = r.get<u64>();
        a.positions = r.get_vector<Position>();
        a.sessions = r.get_vector<SessionId>();
        accounts.push_back(std::move(a));
    }
    const Cash minted = r.get<Cash>();
    ledger_.set_minted(minted, r.get_vector<Qty>());
    ledger_.rebuild_index();

    // ---- sessions
    sessions_.clear();
    const auto n_sessions = r.get<u64>();
    sessions_.resize(static_cast<std::size_t>(n_sessions));
    for (auto& s : sessions_) {
        s.id = r.get<SessionId>();
        s.account = r.get<AccountId>();
        s.ring_slot = r.get<u32>();
        s.privileges = r.get<u32>();
        s.tickets = r.get<u32>();
        s.alive = r.get<u8>() != 0;
        s.cancel_on_disconnect = r.get<u8>() != 0;
        s.handles = r.get_vector<HandleEntry>();
        s.free_handles = r.get_vector<u32>();
        s.live_handles = r.get<u32>();
        const auto n = r.get<u64>();
        for (u64 i = 0; i < n; ++i) {
            const auto k = r.get<u64>();
            s.by_client_id.emplace(k, r.get<OrderRef>());
        }
    }

    // ---- books
    books_.clear();
    book_index_.clear();
    const auto n_books = r.get<u64>();
    for (u64 bi = 0; bi < n_books; ++bi) {
        SymbolConfig cfg = get_config(r);
        const auto index = r.get<u32>();
        auto b = std::make_unique<Book>(cfg, index);
        b->last_price = r.get<Price>();
        b->reference = r.get<Price>();
        b->volume = r.get<Qty>();
        b->turnover = r.get<Cash>();
        b->trade_count = r.get<u64>();
        b->model = r.get<MarketModel>();
        b->batch_interval_ns = r.get<u64>();
        b->next_auction_ns = r.get<u64>();
        b->state = r.get<TradingState>();
        b->halt_until_ns = r.get<u64>();
        b->breaker_ref = r.get<Price>();
        b->breaker_window_start = r.get<u64>();
        b->auctions = r.get<u64>();
        b->bids.set_window_low(r.get<Price>());
        b->asks.set_window_low(r.get<Price>());
        const auto hw = r.get<u32>();
        const auto used = r.get<u32>();
        if (hw > b->pool.capacity()) {
            throw std::runtime_error("snapshot: pool larger than configured capacity");
        }
        std::vector<Order> nodes(hw);
        r.get_bytes(nodes.data(), nodes.size() * sizeof(Order));
        b->pool.restore(hw, r.get_vector<u32>(), used);
        for (u32 i = 0; i < hw; ++i) {
            b->pool[i] = nodes[i];
        }
        for (PriceLadder* lad : {&b->bids, &b->asks}) {
            const auto n_levels = r.get<u64>();
            for (u64 i = 0; i < n_levels; ++i) {
                const auto lvl = r.get<Level>();
                Level& dst = lad->open(lvl.price);
                dst = lvl;
                lad->on_level_filled(lvl.price);
            }
        }
        get_stops(r, b->buy_stops);
        get_stops(r, b->sell_stops);
        b->pending_ioc = r.get_vector<u64>();
        book_index_.emplace(cfg.id, index);
        books_.push_back(std::move(b));
    }
    if (!r.at_end()) {
        throw std::runtime_error("snapshot has trailing bytes");
    }
    touched_.clear();
    in_stops_ = false;
}

u64 ExchangeCore::state_hash() const {
    const auto bytes = snapshot();
    return fnv1a64(bytes.data(), bytes.size());
}

std::string ExchangeCore::check_invariants() const {
    std::ostringstream err;
    const std::size_t n_accounts = ledger_.account_count();
    std::vector<Cash> reserved_cash(n_accounts, 0);
    std::vector<std::vector<Qty>> reserved_qty(n_accounts, std::vector<Qty>(books_.size(), 0));

    for (const auto& bp : books_) {
        const Book& b = *bp;
        u32 live = 0;
        auto account_order = [&](const Order& o) -> bool {
            if (o.account >= n_accounts) {
                err << b.cfg.name << ": order " << o.order_id << " has unknown account";
                return false;
            }
            if (o.side == Side::Buy) {
                reserved_cash[o.account] += o.reserved_cash;
            } else {
                reserved_qty[o.account][b.index] += o.open_qty();
            }
            if (o.leaves < 0 || o.hidden < 0 || o.reserved_cash < 0) {
                err << b.cfg.name << ": order " << o.order_id << " has negative quantity";
                return false;
            }
            return true;
        };
        for (const PriceLadder* lad : {&b.bids, &b.asks}) {
            const Side side = lad == &b.bids ? Side::Buy : Side::Sell;
            std::size_t levels = 0;
            std::optional<Price> prev;
            for (auto p = lad->best(); p; p = lad->next_after(*p)) {
                ++levels;
                if (prev && (side == Side::Buy ? *p >= *prev : *p <= *prev)) {
                    err << b.cfg.name << ": ladder order broken at " << *p;
                    return err.str();
                }
                prev = p;
                const Level* lvl = lad->find(*p);
                if (lvl->price != *p) {
                    err << b.cfg.name << ": level price " << lvl->price << " stored at slot for " << *p;
                    return err.str();
                }
                Qty total = 0;
                u32 count = 0;
                u32 last = kNil;
                for (u32 i = lvl->head; i != kNil; i = b.pool[i].next) {
                    const Order& o = b.pool[i];
                    if (o.state != OrderState::Resting || o.side != side || o.price != *p || o.prev != last) {
                        err << b.cfg.name << ": bad resting order " << o.order_id << " at " << *p;
                        return err.str();
                    }
                    if (o.leaves <= 0) {
                        err << b.cfg.name << ": resting order " << o.order_id << " shows no quantity";
                        return err.str();
                    }
                    if (!account_order(o)) {
                        return err.str();
                    }
                    total += o.leaves;
                    ++count;
                    last = i;
                    if (count > b.pool.used()) {
                        err << b.cfg.name << ": cycle in level " << *p;
                        return err.str();
                    }
                }
                if (lvl->tail != last || lvl->count != count || lvl->total != total || count == 0) {
                    err << b.cfg.name << ": level " << *p << " totals disagree (count " << lvl->count << "/" << count
                        << ", total " << lvl->total << "/" << total << ")";
                    return err.str();
                }
                live += count;
            }
            if (levels != lad->live_levels()) {
                err << b.cfg.name << ": bitmap has " << lad->live_levels() << " levels, walk found " << levels;
                return err.str();
            }
        }
        for (const auto* stops : {&b.buy_stops, &b.sell_stops}) {
            for (const auto& [k, idx] : *stops) {
                const Order& o = b.pool[idx];
                if (o.state != OrderState::Stop) {
                    err << b.cfg.name << ": stop entry points at a non-stop order";
                    return err.str();
                }
                if (!account_order(o)) {
                    return err.str();
                }
                ++live;
            }
        }
        if (live != b.pool.used()) {
            err << b.cfg.name << ": pool says " << b.pool.used() << " live orders, book holds " << live;
            return err.str();
        }
        if (b.model == MarketModel::Continuous && b.state == TradingState::Open) {
            const auto bb = b.bids.best();
            const auto ba = b.asks.best();
            if (bb && ba && *bb >= *ba) {
                err << b.cfg.name << ": continuous book is crossed (" << *bb << " >= " << *ba << ")";
                return err.str();
            }
        }
    }

    Cash cash_sum = 0;
    std::vector<Qty> qty_sum(books_.size(), 0);
    for (const Account& a : ledger_.accounts()) {
        if (a.reserved_cash != reserved_cash[a.id]) {
            err << "account " << a.id << ": reserved cash " << a.reserved_cash << " != orders' " << reserved_cash[a.id];
            return err.str();
        }
        if (a.cash < a.reserved_cash || a.reserved_cash < 0) {
            err << "account " << a.id << ": cash " << a.cash << " below reserved " << a.reserved_cash;
            return err.str();
        }
        cash_sum += a.cash;
        for (std::size_t s = 0; s < books_.size(); ++s) {
            const Position& p = a.positions[s];
            if (p.reserved != reserved_qty[a.id][s]) {
                err << "account " << a.id << " symbol " << s << ": reserved qty " << p.reserved << " != orders' "
                    << reserved_qty[a.id][s];
                return err.str();
            }
            if (p.quantity < p.reserved || p.reserved < 0) {
                err << "account " << a.id << " symbol " << s << ": quantity " << p.quantity << " below reserved "
                    << p.reserved;
                return err.str();
            }
            qty_sum[s] += p.quantity;
        }
    }
    if (cash_sum != ledger_.minted_cash()) {
        err << "cash not conserved: accounts hold " << cash_sum << ", minted " << ledger_.minted_cash();
        return err.str();
    }
    for (std::size_t s = 0; s < books_.size(); ++s) {
        if (qty_sum[s] != ledger_.minted_qty(s)) {
            err << "symbol " << s << " lots not conserved: " << qty_sum[s] << " vs minted " << ledger_.minted_qty(s);
            return err.str();
        }
    }
    return {};
}

}  // namespace kx::core
