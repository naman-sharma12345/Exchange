// ExchangeCore: message dispatch, sessions, handles, order entry, cancel/amend, admin.
// Matching, auctions and stops live in matching.cpp; snapshots/invariants in snapshot.cpp.

#include "kx/core/exchange.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <type_traits>

namespace kx::core {

using namespace kx::schema;

// ----------------------------------------------------------------------------- OrderPool

OrderPool::OrderPool(u32 capacity)
    : mem_(kx::win::VirtualReservation::reserve(std::max<std::size_t>(1, capacity) * sizeof(Order))),
      base_(reinterpret_cast<Order*>(mem_.base())),
      capacity_(capacity) {}

bool OrderPool::grow_to(u32 n) noexcept {
    if (n <= committed_) {
        return true;
    }
    // Commit in 64 KiB steps (481 orders), never past the reservation.
    constexpr std::size_t kChunk = 64 * 1024;
    const std::size_t want_bytes = static_cast<std::size_t>(n) * sizeof(Order);
    std::size_t bytes = (want_bytes + kChunk - 1) / kChunk * kChunk;
    bytes = std::min(bytes, mem_.size());
    try {
        mem_.commit(0, bytes);
    } catch (...) {
        return false;
    }
    committed_ = static_cast<u32>(std::min<std::size_t>(bytes / sizeof(Order), capacity_));
    return n <= committed_;
}

u32 OrderPool::allocate() noexcept {
    u32 idx = kNil;
    if (!free_stack_.empty()) {
        idx = free_stack_.back();
        free_stack_.pop_back();
    } else if (high_water_ < capacity_ && grow_to(high_water_ + 1)) {
        idx = high_water_++;
    } else {
        return kNil;
    }
    Order& o = base_[idx];
    const u32 gen = o.generation;
    o = Order{};
    o.generation = gen;
    o.state = OrderState::Pending;
    ++used_;
    return idx;
}

void OrderPool::release(u32 idx) noexcept {
    Order& o = base_[idx];
    const u32 gen = (o.generation + 1) & 0xFFFFFF;
    o = Order{};
    o.generation = gen;
    o.state = OrderState::Free;
    free_stack_.push_back(idx);
    --used_;
}

void OrderPool::restore(u32 high_water, std::vector<u32> free_stack, u32 used) {
    if (high_water > capacity_ || !grow_to(high_water)) {
        throw std::runtime_error("snapshot: order pool does not fit");
    }
    high_water_ = high_water;
    free_stack_ = std::move(free_stack);
    used_ = used;
}

// ----------------------------------------------------------------------------- Book

Book::Book(SymbolConfig c, u32 idx)
    : cfg(std::move(c)),
      index(idx),
      bids(cfg.ladder_bits, true, cfg.reference_price > 0 ? cfg.reference_price : Price{1} << (cfg.ladder_bits - 1)),
      asks(cfg.ladder_bits, false, cfg.reference_price > 0 ? cfg.reference_price : Price{1} << (cfg.ladder_bits - 1)),
      pool(cfg.max_orders) {
    reference = cfg.reference_price;
    model = cfg.model;
    batch_interval_ns = cfg.batch_interval_ns;
    breaker_ref = cfg.reference_price;
}

// ----------------------------------------------------------------------------- core

ExchangeCore::ExchangeCore() : timers_(0) {
    sessions_.resize(1);  // session 0 = the engine itself
}

ExchangeCore::~ExchangeCore() = default;

const Book* ExchangeCore::book(SymbolId id) const noexcept {
    auto it = book_index_.find(id);
    return it == book_index_.end() ? nullptr : books_[it->second].get();
}

Book* ExchangeCore::book_mut(SymbolId id) noexcept {
    auto it = book_index_.find(id);
    return it == book_index_.end() ? nullptr : books_[it->second].get();
}

std::optional<SymbolId> ExchangeCore::find_symbol(std::string_view name) const {
    for (const auto& b : books_) {
        if (b->cfg.name == name) {
            return b->cfg.id;
        }
    }
    return std::nullopt;
}

const Session* ExchangeCore::session(SessionId id) const noexcept {
    return id < sessions_.size() && sessions_[id].id == id && id != 0 ? &sessions_[id] : nullptr;
}

Session* ExchangeCore::live_session(SessionId id) noexcept {
    if (id == 0 || id >= sessions_.size()) {
        return nullptr;
    }
    Session& s = sessions_[id];
    return s.alive ? &s : nullptr;
}

bool ExchangeCore::has_privilege(SessionId id, u32 priv) const noexcept {
    if (id == 0) {
        return true;  // the engine itself (sequencer-injected messages)
    }
    if (id >= sessions_.size() || !sessions_[id].alive) {
        return false;
    }
    return (sessions_[id].privileges & priv) == priv;
}

Order* ExchangeCore::deref(OrderRef ref, u32* idx_out) noexcept {
    const u32 sym_index = ref_symbol(ref);
    if (sym_index >= books_.size()) {
        return nullptr;
    }
    Book& b = *books_[sym_index];
    const u32 idx = ref_index(ref);
    if (idx >= b.pool.high_water()) {
        return nullptr;
    }
    Order& o = b.pool[idx];
    if (o.state == OrderState::Free || (o.generation & 0xFFFFFF) != ref_gen(ref)) {
        return nullptr;
    }
    if (idx_out != nullptr) {
        *idx_out = idx;
    }
    return &o;
}

// ----------------------------------------------------------------------------- money

Cash ExchangeCore::notional(const Book& b, Price price, Qty qty) const {
    const __int128 n = static_cast<__int128>(price) * qty * b.cfg.tick_value;
    return static_cast<Cash>(n);
}

Cash ExchangeCore::fee(Cash n, u32 bps) const noexcept {
    return static_cast<Cash>((static_cast<__int128>(n) * bps) / 10'000);
}

Cash ExchangeCore::buy_reservation(const Book& b, Price price, Qty qty) const {
    const Cash n = notional(b, price, qty);
    return n + fee(n, std::max(taker_fee_bps_, maker_fee_bps_));
}

bool ExchangeCore::reserve_for(Book& b, Order& o, Qty qty, Price reserve_price) {
    if (o.side == Side::Buy) {
        const Cash amount = buy_reservation(b, reserve_price, qty);
        if (!ledger_.reserve_cash(o.account, amount)) {
            return false;
        }
        o.reserved_cash += amount;
        o.reserve_price = reserve_price;
        return true;
    }
    return ledger_.reserve_qty(o.account, b.index, qty);
}

void ExchangeCore::release_reservation(Book& b, Order& o, Qty qty) {
    if (qty <= 0) {
        return;
    }
    if (o.side == Side::Buy) {
        Cash amount = qty >= o.open_qty() ? o.reserved_cash
                                          : std::min(buy_reservation(b, o.reserve_price, qty), o.reserved_cash);
        ledger_.release_cash(o.account, amount);
        o.reserved_cash -= amount;
    } else {
        ledger_.release_qty(o.account, b.index, qty);
    }
    touch_account(o.account, b.index);
}

// ----------------------------------------------------------------------------- handles

Handle ExchangeCore::alloc_handle(Session& s, OrderRef ref, u32 access) {
    u32 index = 0;
    if (!s.free_handles.empty()) {
        index = s.free_handles.back();
        s.free_handles.pop_back();
    } else {
        if (s.handles.empty()) {
            s.handles.resize(1);  // handle index 0 is never valid
        }
        index = static_cast<u32>(s.handles.size());
        s.handles.push_back(HandleEntry{});
    }
    HandleEntry& e = s.handles[index];
    e.ref = ref;
    e.access = access;
    e.used = 1;
    e.gen = static_cast<u16>((e.gen + 1) & 0xFF);
    if (e.gen == 0) {
        e.gen = 1;
    }
    ++s.live_handles;
    return (index << 8) | e.gen;
}

void ExchangeCore::free_handle(Session& s, Handle h) {
    const u32 index = h >> 8;
    if (index == 0 || index >= s.handles.size()) {
        return;
    }
    HandleEntry& e = s.handles[index];
    if (!e.used || e.gen != (h & 0xFF)) {
        return;
    }
    e.used = 0;
    e.ref = 0;
    e.access = 0;
    --s.live_handles;
    s.free_handles.push_back(index);
}

std::optional<OrderRef> ExchangeCore::resolve_handle(Session& s, Handle h, u32 needed, RejectReason& why) {
    const u32 index = h >> 8;
    if (index == 0 || index >= s.handles.size()) {
        why = RejectReason::UnknownHandle;
        return std::nullopt;
    }
    HandleEntry& e = s.handles[index];
    if (!e.used || e.gen != (h & 0xFF)) {
        why = RejectReason::UnknownHandle;
        return std::nullopt;
    }
    if (deref(e.ref) == nullptr) {
        // The order ended; this (duplicated) handle is stale. Reclaim it lazily.
        free_handle(s, h);
        why = RejectReason::UnknownHandle;
        return std::nullopt;
    }
    if ((e.access & needed) != needed) {
        why = RejectReason::AccessDenied;
        return std::nullopt;
    }
    return e.ref;
}

// ----------------------------------------------------------------------------- outputs

void ExchangeCore::report(const Order& o, const Book& b, ExecType type, Outputs& out, Qty last_qty, Price last_px,
                          RejectReason reason, bool is_maker) {
    if (o.session == 0 || o.session >= sessions_.size() || !sessions_[o.session].alive) {
        return;  // the owner is gone; the journal still has the record
    }
    ExecReport r{};
    r.price = o.price;
    r.last_quantity = last_qty;
    r.last_price = last_px;
    r.leaves_quantity = (type == ExecType::Fill || type == ExecType::Canceled || type == ExecType::Expired ||
                         type == ExecType::Reject)
                            ? 0
                            : o.open_qty();
    r.cumulative_quantity = o.cumulative;
    r.client_order_id = o.client_order_id;
    r.order_id = o.order_id;
    r.seq = current_seq_;
    r.handle = o.owner_handle;
    r.symbol_id = b.cfg.id;
    r.reject_reason = reason;
    r.exec_type = type;
    r.side = o.side;
    r.order_type = o.type;
    r.time_in_force = o.tif;
    r.is_maker = is_maker ? 1 : 0;
    out.msgs.push_back(make_slot(r, o.session));
}

void ExchangeCore::reject(const MessageHeader& h, const NewOrder& m, RejectReason why, Outputs& out) {
    ++stats_.orders_rejected;
    if (live_session(h.session_id) == nullptr) {
        return;
    }
    ExecReport r{};
    r.price = m.price;
    r.client_order_id = m.client_order_id;
    r.seq = current_seq_;
    r.symbol_id = m.symbol_id;
    r.reject_reason = why;
    r.exec_type = ExecType::Reject;
    r.side = m.side;
    r.order_type = m.order_type;
    r.time_in_force = m.time_in_force;
    out.msgs.push_back(make_slot(r, h.session_id));
}

void ExchangeCore::reject_simple(SessionId sid, u64 client_order_id, u32 symbol, Handle h, RejectReason why,
                                 Outputs& out) {
    if (live_session(sid) == nullptr) {
        return;
    }
    ExecReport r{};
    r.client_order_id = client_order_id;
    r.seq = current_seq_;
    r.symbol_id = symbol;
    r.handle = h;
    r.reject_reason = why;
    r.exec_type = ExecType::Reject;
    out.msgs.push_back(make_slot(r, sid));
}

void ExchangeCore::touch_account(AccountId a, u32 symbol_index) {
    for (const auto& t : touched_) {
        if (t.first == a && t.second == symbol_index) {
            return;
        }
    }
    touched_.emplace_back(a, symbol_index);
}

void ExchangeCore::flush_account_updates(Outputs& out) {
    for (const auto& [acct, sym] : touched_) {
        const Account& a = ledger_.account(acct);
        if (a.sessions.empty()) {
            continue;
        }
        AccountUpdate au{};
        au.cash = a.cash;
        au.reserved_cash = a.reserved_cash;
        au.fees_paid = a.fees_paid;
        au.account_id = a.id;
        PositionUpdate pu{};
        const bool has_pos = sym != kNil && sym < a.positions.size();
        if (has_pos) {
            const Position& p = a.positions[sym];
            pu.quantity = p.quantity;
            pu.reserved_quantity = p.reserved;
            pu.cost_basis = p.cost_basis;
            pu.realized_pnl = p.realized_pnl;
            pu.account_id = a.id;
            pu.symbol_id = books_[sym]->cfg.id;
        }
        for (const SessionId sid : a.sessions) {
            out.msgs.push_back(make_slot(au, sid));
            if (has_pos) {
                out.msgs.push_back(make_slot(pu, sid));
            }
        }
    }
    touched_.clear();
}

void ExchangeCore::mark_dirty(Book& b, Outputs& out) {
    for (const u32 s : out.dirty_symbols) {
        if (s == b.cfg.id) {
            return;
        }
    }
    out.dirty_symbols.push_back(b.cfg.id);
}

void ExchangeCore::emit_status(Book& b, Outputs& out) {
    SymbolStatus st{};
    st.reference_price = b.reference;
    st.next_auction_ns = b.model == MarketModel::Batch ? b.next_auction_ns : 0;
    st.halt_until_ns = b.state == TradingState::Halted ? b.halt_until_ns : 0;
    st.symbol_id = b.cfg.id;
    st.model = b.model;
    st.state = b.state;
    out.msgs.push_back(make_slot(st, 0));
    mark_dirty(b, out);
}

// ----------------------------------------------------------------------------- apply

void ExchangeCore::apply(const Slot& slot, Outputs& out) {
    const MessageHeader& h = slot.header;
    if (h.seq != 0) {
        last_seq_ = h.seq;
    }
    current_seq_ = h.seq;
    if (h.logical_time_ns > now_ns_) {
        now_ns_ = h.logical_time_ns;
    }
    ++stats_.messages;

    // Deadlines that passed before this message take effect first (auctions, expiries, halts),
    // whether or not the engine injected a Tick for them: time is part of the input.
    if (h.type != static_cast<u16>(MsgType::Tick) && now_ns_ >= next_deadline_ns()) {
        on_tick(now_ns_, out);
    }

    const bool known = dispatch(slot, [&](const auto& m) {
        using T = std::remove_cvref_t<decltype(m)>;
        if constexpr (std::is_same_v<T, NewOrder>) {
            on_new_order(h, m, out);
        } else if constexpr (std::is_same_v<T, CancelOrder>) {
            on_cancel(h, m, out);
        } else if constexpr (std::is_same_v<T, AmendOrder>) {
            on_amend(h, m, out);
        } else if constexpr (std::is_same_v<T, CancelAll>) {
            on_cancel_all(h, m, out);
        } else if constexpr (std::is_same_v<T, Logon>) {
            if (h.session_id == 0) {
                on_logon(h, m, out);
            }
        } else if constexpr (std::is_same_v<T, Logoff>) {
            if (h.session_id == 0 || h.session_id == m.session_id || has_privilege(h.session_id, 0)) {
                if (h.session_id == 0 || h.session_id == m.session_id) {
                    on_logoff(m, out);
                }
            }
        } else if constexpr (std::is_same_v<T, DuplicateHandle>) {
            on_duplicate(h, m, out);
        } else if constexpr (std::is_same_v<T, CloseHandle>) {
            on_close_handle(h, m);
        } else if constexpr (std::is_same_v<T, SetReference>) {
            on_set_reference(h, m, out);
        } else if constexpr (std::is_same_v<T, Genesis>) {
            if (has_privilege(h.session_id, static_cast<u32>(Privilege::Admin))) {
                on_genesis(m, out);
            }
        } else if constexpr (std::is_same_v<T, AddSymbol>) {
            if (has_privilege(h.session_id, static_cast<u32>(Privilege::Admin))) {
                on_add_symbol(m, out);
            }
        } else if constexpr (std::is_same_v<T, SetMarketModel>) {
            if (has_privilege(h.session_id, static_cast<u32>(Privilege::Admin))) {
                on_set_model(m, out);
            }
        } else if constexpr (std::is_same_v<T, Deposit>) {
            if (has_privilege(h.session_id, static_cast<u32>(Privilege::Admin))) {
                on_deposit(m, out);
            }
        } else if constexpr (std::is_same_v<T, ExpireDayOrders>) {
            if (has_privilege(h.session_id, static_cast<u32>(Privilege::Admin)) ||
                has_privilege(h.session_id, static_cast<u32>(Privilege::MarketDataSource))) {
                on_expire_day(m, out);
            }
        } else if constexpr (std::is_same_v<T, Tick>) {
            if (h.session_id == 0 || has_privilege(h.session_id, static_cast<u32>(Privilege::MarketDataSource))) {
                if (m.logical_time_ns > now_ns_) {
                    now_ns_ = m.logical_time_ns;
                }
                on_tick(now_ns_, out);
            }
        } else if constexpr (std::is_same_v<T, RingDied>) {
            if (h.session_id == 0) {
                on_ring_died(m, out);
            }
        } else {
            // SetSchedulerPolicy and outbound-only types: journaled, no effect on the core.
        }
    });
    if (!known) {
        reject_simple(h.session_id, 0, 0, 0, RejectReason::InvalidMessage, out);
    }
    flush_account_updates(out);
}

// ----------------------------------------------------------------------------- admin

void ExchangeCore::on_genesis(const Genesis& m, Outputs& /*out*/) {
    if (genesis_done_) {
        return;
    }
    genesis_done_ = true;
    default_cash_ = m.default_cash;
    taker_fee_bps_ = m.taker_fee_bps;
    maker_fee_bps_ = m.maker_fee_bps;
    max_handles_ = m.max_handles_per_session > 0 ? m.max_handles_per_session : max_handles_;
    if (m.epoch_time_ns > now_ns_) {
        now_ns_ = m.epoch_time_ns;
    }
    timers_.reset(now_ns_);
}

void ExchangeCore::on_add_symbol(const AddSymbol& m, Outputs& out) {
    if (book_index_.contains(m.symbol_id) || m.symbol_id == 0 || books_.size() >= 0xFFFF) {
        return;
    }
    SymbolConfig c;
    c.id = m.symbol_id;
    c.name = std::string(get_str(m.name));
    c.tick_value = m.tick_value > 0 ? m.tick_value : 1;
    c.price_scale = m.price_scale > 0 ? m.price_scale : 1;
    c.qty_scale = m.qty_scale > 0 ? m.qty_scale : 1;
    c.reference_price = m.reference_price;
    c.max_order_quantity = m.max_order_quantity > 0 ? m.max_order_quantity : c.max_order_quantity;
    c.default_inventory = m.default_inventory;
    c.ladder_bits = std::clamp<u32>(m.ladder_bits == 0 ? 20 : m.ladder_bits, 10, 24);
    c.max_orders = std::clamp<u32>(m.max_orders == 0 ? (1u << 18) : m.max_orders, 16, 1u << 24);
    c.collar_bps = m.collar_bps == 0 ? 500 : m.collar_bps;
    c.breaker_bps = m.breaker_bps;
    c.breaker_window_ms = m.breaker_window_ms == 0 ? 60'000 : m.breaker_window_ms;
    c.breaker_halt_ms = m.breaker_halt_ms == 0 ? 5'000 : m.breaker_halt_ms;
    c.model = m.model;
    c.batch_interval_ns = m.batch_interval_ns;

    const auto index = static_cast<u32>(books_.size());
    auto b = std::make_unique<Book>(c, index);
    b->breaker_window_start = now_ns_;
    if (b->model == MarketModel::Batch) {
        if (b->batch_interval_ns == 0) {
            b->batch_interval_ns = 50 * kNsPerMs;
        }
        b->next_auction_ns = now_ns_ + b->batch_interval_ns;
    }
    books_.push_back(std::move(b));
    book_index_.emplace(c.id, index);
    ledger_.add_symbol(c.default_inventory);
    emit_status(*books_.back(), out);
}

void ExchangeCore::on_set_model(const SetMarketModel& m, Outputs& out) {
    Book* b = book_mut(m.symbol_id);
    if (b == nullptr) {
        return;
    }
    if (m.model == MarketModel::Batch) {
        b->batch_interval_ns = m.batch_interval_ns > 0 ? m.batch_interval_ns : 50 * kNsPerMs;
        if (b->model != MarketModel::Batch) {
            b->next_auction_ns = now_ns_ + b->batch_interval_ns;
        }
        b->model = MarketModel::Batch;
    } else if (b->model == MarketModel::Batch) {
        // Uncross whatever accumulated, then trade continuously.
        b->model = MarketModel::Continuous;
        if (b->state == TradingState::Open) {
            run_auction(*b, out);
        }
        b->next_auction_ns = kNever;
    }
    emit_status(*b, out);
}

void ExchangeCore::on_deposit(const Deposit& m, Outputs& /*out*/) {
    if (m.account_id >= ledger_.account_count()) {
        return;
    }
    if (m.symbol_id == 0) {
        ledger_.deposit_cash(m.account_id, m.amount);
        touch_account(m.account_id, kNil);
        return;
    }
    if (const Book* b = book(m.symbol_id)) {
        ledger_.deposit_qty(m.account_id, b->index, m.amount);
        touch_account(m.account_id, b->index);
    }
}

void ExchangeCore::on_expire_day(const ExpireDayOrders& m, Outputs& out) {
    for (auto& bp : books_) {
        Book& b = *bp;
        if (m.symbol_id != 0 && b.cfg.id != m.symbol_id) {
            continue;
        }
        for (const Order* o : orders(b.cfg.id)) {
            if (o->tif == TimeInForce::Day) {
                const u32 idx = b.pool.index_of(o);
                finish(b, idx, ExecType::Expired, RejectReason::None, out);
            }
        }
    }
}

void ExchangeCore::on_set_reference(const MessageHeader& h, const SetReference& m, Outputs& out) {
    if (!has_privilege(h.session_id, static_cast<u32>(Privilege::MarketDataSource))) {
        return;
    }
    Book* b = book_mut(m.symbol_id);
    if (b == nullptr || m.price <= 0) {
        return;
    }
    b->reference = m.price;
    if (b->breaker_ref == 0) {
        b->breaker_ref = m.price;
    }
    mark_dirty(*b, out);
}

// ----------------------------------------------------------------------------- sessions

void ExchangeCore::on_logon(const MessageHeader& /*h*/, const Logon& m, Outputs& out) {
    LogonReply reply{};
    reply.request_id = m.request_id;
    const std::string_view name = get_str(m.username);
    if (name.empty()) {
        // No session to route to; the reply goes to the ring via session 0 handling upstream.
        return;
    }
    const bool house = (m.privileges & static_cast<u32>(Privilege::MarketDataSource)) != 0;
    std::vector<Qty> inventory;
    inventory.reserve(books_.size());
    for (const auto& b : books_) {
        inventory.push_back(house ? Qty{1'000'000'000'000} : b->cfg.default_inventory);
    }
    const Cash cash = house ? Cash{1'000'000'000} * kCashPerQuote : default_cash_;
    const AccountId acct = ledger_.open_account(name, cash, inventory);

    const SessionId sid = next_session_id_++;
    if (sessions_.size() <= sid) {
        sessions_.resize(sid + 1);
    }
    Session& s = sessions_[sid];
    s = Session{};
    s.id = sid;
    s.account = acct;
    s.ring_slot = m.ring_slot;
    s.privileges = m.privileges;
    s.tickets = m.scheduler_tickets == 0 ? 100 : m.scheduler_tickets;
    s.alive = true;
    s.cancel_on_disconnect = m.cancel_on_disconnect != 0;
    ledger_.account(acct).sessions.push_back(sid);

    reply.session_id = sid;
    reply.account_id = acct;
    out.msgs.push_back(make_slot(reply, sid));
    touch_account(acct, kNil);
    for (const auto& b : books_) {
        touch_account(acct, b->index);
    }
}

void ExchangeCore::close_session(Session& s, bool cancel_orders, Outputs& out) {
    if (!s.alive) {
        return;
    }
    if (cancel_orders) {
        std::vector<OrderRef> owned;
        for (const auto& e : s.handles) {
            if (!e.used) {
                continue;
            }
            const Order* o = deref(e.ref);
            if (o != nullptr && o->session == s.id) {
                owned.push_back(e.ref);
            }
        }
        for (const OrderRef ref : owned) {
            u32 idx = 0;
            if (deref(ref, &idx) != nullptr) {
                finish(*books_[ref_symbol(ref)], idx, ExecType::Canceled, RejectReason::None, out);
            }
        }
    }
    s.alive = false;
    s.handles.clear();
    s.free_handles.clear();
    s.live_handles = 0;
    s.by_client_id.clear();
    auto& list = ledger_.account(s.account).sessions;
    list.erase(std::remove(list.begin(), list.end(), s.id), list.end());
}

void ExchangeCore::on_logoff(const Logoff& m, Outputs& out) {
    if (Session* s = live_session(m.session_id)) {
        close_session(*s, s->cancel_on_disconnect, out);
    }
}

void ExchangeCore::on_ring_died(const RingDied& m, Outputs& out) {
    for (auto& s : sessions_) {
        if (s.alive && s.ring_slot == m.ring_slot) {
            close_session(s, true, out);  // the process is gone: always pull its orders
        }
    }
}

void ExchangeCore::on_duplicate(const MessageHeader& h, const DuplicateHandle& m, Outputs& out) {
    Session* src = live_session(h.session_id);
    if (src == nullptr) {
        return;
    }
    HandleReply reply{};
    reply.request_id = m.request_id;
    reply.target_session = m.target_session;
    RejectReason why = RejectReason::None;
    const auto ref = resolve_handle(*src, m.handle, 0, why);
    Session* dst = live_session(m.target_session);
    if (!ref) {
        reply.reject_reason = why;
    } else if (dst == nullptr) {
        reply.reject_reason = RejectReason::UnknownSession;
    } else if (dst->live_handles >= max_handles_) {
        reply.reject_reason = RejectReason::TooManyHandles;
    } else {
        const u32 granted = src->handles[m.handle >> 8].access & m.access;
        reply.new_handle = alloc_handle(*dst, *ref, granted);
        HandleReply notice = reply;
        notice.request_id = 0;
        out.msgs.push_back(make_slot(notice, dst->id));
    }
    out.msgs.push_back(make_slot(reply, src->id));
}

void ExchangeCore::on_close_handle(const MessageHeader& h, const CloseHandle& m) {
    Session* s = live_session(h.session_id);
    if (s == nullptr) {
        return;
    }
    const u32 index = m.handle >> 8;
    if (index > 0 && index < s->handles.size() && s->handles[index].used &&
        s->handles[index].gen == (m.handle & 0xFF)) {
        if (Order* o = deref(s->handles[index].ref); o != nullptr && o->owner_handle == m.handle &&
                                                     o->session == s->id) {
            o->owner_handle = 0;
        }
    }
    free_handle(*s, m.handle);
}

// ----------------------------------------------------------------------------- order entry

void ExchangeCore::on_new_order(const MessageHeader& h, const NewOrder& m, Outputs& out) {
    Session* s = live_session(h.session_id);
    if (s == nullptr) {
        ++stats_.orders_rejected;
        return;
    }
    if ((s->privileges & static_cast<u32>(Privilege::Trade)) == 0) {
        return reject(h, m, RejectReason::NotPermitted, out);
    }
    Book* bp = book_mut(m.symbol_id);
    if (bp == nullptr) {
        return reject(h, m, RejectReason::UnknownSymbol, out);
    }
    Book& b = *bp;
    if (m.side != Side::Buy && m.side != Side::Sell) {
        return reject(h, m, RejectReason::InvalidMessage, out);
    }
    if (m.order_type < OrderType::Limit || m.order_type > OrderType::StopLimit ||
        m.time_in_force < TimeInForce::GTC || m.time_in_force > TimeInForce::GTD ||
        static_cast<u8>(m.stp_mode) > static_cast<u8>(StpMode::Decrement)) {
        return reject(h, m, RejectReason::InvalidOrderType, out);
    }
    if (m.quantity <= 0 || m.quantity > b.cfg.max_order_quantity) {
        return reject(h, m, RejectReason::InvalidQuantity, out);
    }
    const bool limit_priced = m.order_type == OrderType::Limit || m.order_type == OrderType::StopLimit;
    const bool is_stop = m.order_type == OrderType::Stop || m.order_type == OrderType::StopLimit;
    if (limit_priced && m.price <= 0) {
        return reject(h, m, RejectReason::InvalidPrice, out);
    }
    if (is_stop && m.stop_price <= 0) {
        return reject(h, m, RejectReason::InvalidPrice, out);
    }
    TimeInForce tif = m.time_in_force;
    if (m.order_type == OrderType::Market && tif != TimeInForce::FOK) {
        tif = TimeInForce::IOC;  // market orders never rest
    }
    if (m.order_type == OrderType::Stop) {
        // A stop becomes a market order when triggered; its TIF applies only while waiting.
    }
    const bool post_only = (m.flags & static_cast<u8>(OrderFlag::PostOnly)) != 0;
    const bool iceberg = m.display_quantity > 0 && m.display_quantity < m.quantity;
    if (m.display_quantity < 0 || (m.display_quantity > 0 && m.display_quantity > m.quantity)) {
        return reject(h, m, RejectReason::InvalidQuantity, out);
    }
    if ((iceberg || post_only) &&
        (m.order_type != OrderType::Limit || tif == TimeInForce::IOC || tif == TimeInForce::FOK)) {
        return reject(h, m, RejectReason::InvalidOrderType, out);
    }
    if (tif == TimeInForce::GTD && m.expire_time_ns <= now_ns_) {
        return reject(h, m, RejectReason::InvalidExpireTime, out);
    }
    const bool auction_mode = b.model == MarketModel::Batch || b.state == TradingState::Halted;
    if (tif == TimeInForce::FOK && auction_mode) {
        return reject(h, m, RejectReason::InvalidOrderType, out);
    }
    if (m.client_order_id != 0) {
        if (auto it = s->by_client_id.find(m.client_order_id); it != s->by_client_id.end()) {
            if (deref(it->second) != nullptr) {
                return reject(h, m, RejectReason::DuplicateClientOrderId, out);
            }
        }
    }
    // Price band: a limit-priced order must fit on its ladder's window.
    if (limit_priced && !b.side_ladder(m.side).ensure_contains(m.price)) {
        return reject(h, m, RejectReason::PriceOutsideBand, out);
    }
    // Post-only must not take liquidity.
    if (post_only && !auction_mode) {
        const auto opp = b.opposite(m.side).best();
        if (opp && (m.side == Side::Buy ? m.price >= *opp : m.price <= *opp)) {
            return reject(h, m, RejectReason::PostOnlyWouldCross, out);
        }
    }

    // Effective price for market and stop-market orders: collar around the mark.
    Price eff_price = m.price;
    Price reserve_price = m.price;
    if (m.order_type == OrderType::Market || m.order_type == OrderType::Stop) {
        Price mark = m.order_type == OrderType::Stop ? m.stop_price : b.mark();
        if (mark <= 0) {
            const auto opp = b.opposite(m.side).best();
            if (!opp) {
                return reject(h, m, RejectReason::NoLiquidity, out);
            }
            mark = *opp;
        }
        const Price band = std::max<Price>(1, static_cast<Price>((static_cast<__int128>(mark) * b.cfg.collar_bps) / 10'000));
        eff_price = m.side == Side::Buy ? mark + band : std::max<Price>(1, mark - band);
        reserve_price = eff_price;
    }
    // Overflow guard: price x qty x tick value must fit comfortably in 64 bits.
    {
        const __int128 n = static_cast<__int128>(std::max(eff_price, m.stop_price)) * m.quantity * b.cfg.tick_value;
        if (n > static_cast<__int128>(INT64_MAX / 4)) {
            return reject(h, m, RejectReason::InvalidQuantity, out);
        }
    }
    if (s->live_handles >= max_handles_) {
        return reject(h, m, RejectReason::TooManyHandles, out);
    }
    const u32 idx = b.pool.allocate();
    if (idx == kNil) {
        return reject(h, m, RejectReason::BookFull, out);
    }
    Order& o = b.pool[idx];
    o.price = eff_price;
    o.leaves = m.quantity;
    o.hidden = 0;
    o.display_size = iceberg ? m.display_quantity : 0;
    o.original = m.quantity;
    o.stop_price = m.stop_price;
    o.client_order_id = m.client_order_id;
    o.expire_ns = tif == TimeInForce::GTD ? m.expire_time_ns : 0;
    o.seq = current_seq_;
    o.session = s->id;
    o.account = s->account;
    o.side = m.side;
    o.type = m.order_type;
    o.tif = tif;
    o.stp = m.stp_mode;
    o.flags = m.flags;
    o.state = OrderState::Pending;
    if (!reserve_for(b, o, m.quantity, reserve_price)) {
        b.pool.release(idx);
        return reject(h, m, RejectReason::InsufficientCollateral, out);
    }
    o.order_id = next_order_id_++;
    const OrderRef ref = make_ref(b.index, o.generation, idx);
    o.owner_handle = alloc_handle(*s, ref, static_cast<u32>(Access::All));
    if (m.client_order_id != 0) {
        s->by_client_id[m.client_order_id] = ref;
    }
    ++stats_.orders_accepted;
    touch_account(o.account, b.index);
    report(o, b, ExecType::Ack, out);

    if (is_stop) {
        o.state = OrderState::Stop;
        if (o.side == Side::Buy) {
            b.buy_stops.emplace(std::make_pair(o.stop_price, o.seq), idx);
        } else {
            b.sell_stops.emplace(std::make_pair(-o.stop_price, o.seq), idx);
        }
        if (o.tif == TimeInForce::GTD || o.tif == TimeInForce::Day) {
            const u64 exp = o.tif == TimeInForce::GTD ? o.expire_ns : (now_ns_ / kNsPerDay + 1) * kNsPerDay;
            o.expire_ns = exp;
            timers_.insert(exp, ref);
        }
        check_stops(b, out);
        return;
    }
    submit(b, idx, out, true);
}

void ExchangeCore::on_cancel(const MessageHeader& h, const CancelOrder& m, Outputs& out) {
    Session* s = live_session(h.session_id);
    if (s == nullptr) {
        return;
    }
    std::optional<OrderRef> ref;
    RejectReason why = RejectReason::UnknownHandle;
    if (m.handle != 0) {
        ref = resolve_handle(*s, m.handle, static_cast<u32>(Access::Cancel), why);
    } else if (m.client_order_id != 0) {
        if (auto it = s->by_client_id.find(m.client_order_id); it != s->by_client_id.end() && deref(it->second)) {
            ref = it->second;
        }
    }
    u32 idx = 0;
    Order* o = ref ? deref(*ref, &idx) : nullptr;
    if (o == nullptr) {
        reject_simple(s->id, m.client_order_id, m.symbol_id, m.handle, why, out);
        return;
    }
    Book& b = *books_[ref_symbol(*ref)];
    const SessionId owner = o->session;
    // A delegate (duplicated handle) also hears about the cancel it caused.
    if (owner != s->id) {
        ExecReport r{};
        r.price = o->price;
        r.cumulative_quantity = o->cumulative;
        r.client_order_id = o->client_order_id;
        r.order_id = o->order_id;
        r.seq = current_seq_;
        r.handle = m.handle;
        r.symbol_id = b.cfg.id;
        r.exec_type = ExecType::Canceled;
        r.side = o->side;
        r.order_type = o->type;
        r.time_in_force = o->tif;
        out.msgs.push_back(make_slot(r, s->id));
    }
    finish(b, idx, ExecType::Canceled, RejectReason::None, out);
}

void ExchangeCore::on_cancel_all(const MessageHeader& h, const CancelAll& m, Outputs& out) {
    Session* s = live_session(h.session_id);
    if (s == nullptr) {
        return;
    }
    const AccountId acct = s->account;
    for (auto& bp : books_) {
        Book& b = *bp;
        if (m.symbol_id != 0 && b.cfg.id != m.symbol_id) {
            continue;
        }
        std::vector<u32> victims;
        for (const Order* o : orders(b.cfg.id)) {
            if (o->account == acct) {
                victims.push_back(b.pool.index_of(o));
            }
        }
        for (const u32 idx : victims) {
            if (b.pool[idx].state != OrderState::Free) {
                finish(b, idx, ExecType::Canceled, RejectReason::None, out);
            }
        }
    }
}

void ExchangeCore::on_amend(const MessageHeader& h, const AmendOrder& m, Outputs& out) {
    Session* s = live_session(h.session_id);
    if (s == nullptr) {
        return;
    }
    std::optional<OrderRef> ref;
    RejectReason why = RejectReason::UnknownHandle;
    if (m.handle != 0) {
        ref = resolve_handle(*s, m.handle, static_cast<u32>(Access::Amend), why);
    } else if (m.client_order_id != 0) {
        if (auto it = s->by_client_id.find(m.client_order_id); it != s->by_client_id.end() && deref(it->second)) {
            ref = it->second;
        }
    }
    u32 idx = 0;
    Order* op = ref ? deref(*ref, &idx) : nullptr;
    if (op == nullptr) {
        reject_simple(s->id, m.client_order_id, m.symbol_id, m.handle, why, out);
        return;
    }
    Book& b = *books_[ref_symbol(*ref)];
    Order& o = *op;
    if (m.new_quantity <= 0 || m.new_quantity > b.cfg.max_order_quantity) {
        reject_simple(s->id, m.client_order_id, m.symbol_id, m.handle, RejectReason::InvalidQuantity, out);
        return;
    }
    const bool priced = o.type == OrderType::Limit || o.type == OrderType::StopLimit;
    const Price new_price = priced ? (m.new_price > 0 ? m.new_price : o.price) : o.price;
    const Qty open = o.open_qty();

    if (new_price == o.price && m.new_quantity <= open) {
        // Reduce in place: keeps time priority (taken from the hidden reserve first).
        const Qty delta = open - m.new_quantity;
        if (delta > 0) {
            release_reservation(b, o, delta);
            Qty from_hidden = std::min(delta, o.hidden);
            o.hidden -= from_hidden;
            const Qty from_leaves = delta - from_hidden;
            o.leaves -= from_leaves;
            if (o.state == OrderState::Resting && from_leaves > 0) {
                Level* lvl = b.side_ladder(o.side).find(o.price);
                if (lvl != nullptr) {
                    lvl->total -= from_leaves;
                }
            }
            o.original -= delta;
            if (o.state == OrderState::Resting && o.leaves == 0 && o.hidden > 0) {
                refill_iceberg(b, idx);
            }
        }
        report(o, b, ExecType::Amended, out);
        mark_dirty(b, out);
        return;
    }

    // Price change or size increase: re-reserve, lose priority, and re-enter the book.
    if (priced && !b.side_ladder(o.side).ensure_contains(new_price)) {
        reject_simple(s->id, m.client_order_id, m.symbol_id, m.handle, RejectReason::PriceOutsideBand, out);
        return;
    }
    if (o.side == Side::Buy) {
        const Cash needed = buy_reservation(b, priced ? new_price : o.reserve_price, m.new_quantity);
        const Cash delta = needed - o.reserved_cash;
        if (delta > 0 && !ledger_.reserve_cash(o.account, delta)) {
            reject_simple(s->id, m.client_order_id, m.symbol_id, m.handle, RejectReason::InsufficientCollateral, out);
            return;
        }
        if (delta < 0) {
            ledger_.release_cash(o.account, -delta);
        }
        o.reserved_cash = needed;
        if (priced) {
            o.reserve_price = new_price;
        }
    } else {
        const Qty delta = m.new_quantity - open;
        if (delta > 0 && !ledger_.reserve_qty(o.account, b.index, delta)) {
            reject_simple(s->id, m.client_order_id, m.symbol_id, m.handle, RejectReason::InsufficientCollateral, out);
            return;
        }
        if (delta < 0) {
            ledger_.release_qty(o.account, b.index, -delta);
        }
    }
    touch_account(o.account, b.index);

    if (o.state == OrderState::Stop) {
        if (o.side == Side::Buy) {
            b.buy_stops.erase(std::make_pair(o.stop_price, o.seq));
        } else {
            b.sell_stops.erase(std::make_pair(-o.stop_price, o.seq));
        }
        o.price = new_price;
        o.leaves = m.new_quantity;
        o.hidden = 0;
        o.original = o.cumulative + m.new_quantity;
        o.seq = current_seq_;
        if (o.side == Side::Buy) {
            b.buy_stops.emplace(std::make_pair(o.stop_price, o.seq), idx);
        } else {
            b.sell_stops.emplace(std::make_pair(-o.stop_price, o.seq), idx);
        }
        report(o, b, ExecType::Amended, out);
        return;
    }
    if (o.state == OrderState::Resting) {
        unlink(b, idx);
    }
    o.state = OrderState::Pending;
    o.price = new_price;
    o.leaves = m.new_quantity;
    o.hidden = 0;
    o.original = o.cumulative + m.new_quantity;
    o.seq = current_seq_;
    report(o, b, ExecType::Amended, out);
    submit(b, idx, out, false);
}

// ----------------------------------------------------------------------------- queries

std::vector<const Order*> ExchangeCore::orders(SymbolId id) const {
    std::vector<const Order*> list;
    const Book* b = book(id);
    if (b == nullptr) {
        return list;
    }
    for (const PriceLadder* lad : {&b->bids, &b->asks}) {
        for (auto p = lad->best(); p; p = lad->next_after(*p)) {
            const Level* lvl = lad->find(*p);
            for (u32 i = lvl->head; i != kNil; i = b->pool[i].next) {
                list.push_back(&b->pool[i]);
            }
        }
    }
    for (const auto& [k, idx] : b->buy_stops) {
        list.push_back(&b->pool[idx]);
    }
    for (const auto& [k, idx] : b->sell_stops) {
        list.push_back(&b->pool[idx]);
    }
    return list;
}

BookView ExchangeCore::view(SymbolId id, std::size_t depth) const {
    BookView v;
    const Book* b = book(id);
    if (b == nullptr) {
        return v;
    }
    auto collect = [&](const PriceLadder& lad, std::vector<DepthLevel>& outv) {
        for (auto p = lad.best(); p && outv.size() < depth; p = lad.next_after(*p)) {
            const Level* lvl = lad.find(*p);
            outv.push_back(DepthLevel{*p, lvl->total, lvl->count});
        }
    };
    collect(b->bids, v.bids);
    collect(b->asks, v.asks);
    v.last_price = b->last_price;
    v.reference = b->reference;
    v.volume = b->volume;
    v.trade_count = b->trade_count;
    v.model = b->model;
    v.state = b->state;
    v.next_auction_ns = b->next_auction_ns;
    v.halt_until_ns = b->halt_until_ns;
    if (b->model == MarketModel::Batch || b->state == TradingState::Halted) {
        const auto [p, q] = clearing_price(*b);
        v.indicative_price = p;
        v.indicative_volume = q;
    }
    return v;
}

u64 ExchangeCore::next_deadline_ns() const noexcept {
    u64 t = timers_.next_deadline_ns();
    for (const auto& b : books_) {
        if (b->model == MarketModel::Batch && b->state == TradingState::Open) {
            t = std::min(t, b->next_auction_ns);
        }
        if (b->state == TradingState::Halted) {
            t = std::min(t, b->halt_until_ns);
        }
    }
    return t;
}

void ExchangeCore::sweep_ladders(u32 idle_sweeps) {
    for (auto& b : books_) {
        b->bids.sweep(idle_sweeps);
        b->asks.sweep(idle_sweeps);
    }
}

}  // namespace kx::core
