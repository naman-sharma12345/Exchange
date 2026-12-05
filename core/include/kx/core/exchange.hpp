#pragma once
// ExchangeCore: the deterministic state machine at the heart of KernelX.
//
//     state' = apply(state, sequenced message)
//
// No clocks, no randomness, no I/O. Time arrives only through the stamps on sequenced
// messages (and Tick messages). Given the same journal, every replica, every replay and every
// time-travel query reaches the same state, verified by state_hash().

#include "kx/core/ladder.hpp"
#include "kx/core/ledger.hpp"
#include "kx/core/timer_wheel.hpp"
#include "kx/core/types.hpp"
#include "kx/schema/messages.hpp"
#include "kx/win/virtual_memory.hpp"

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace kx::core {

using schema::ExecType;
using schema::MarketModel;
using schema::MsgType;
using schema::OrderType;
using schema::RejectReason;
using schema::Side;
using schema::Slot;
using schema::StpMode;
using schema::TimeInForce;
using schema::TradingState;

// ----------------------------------------------------------------------------- orders

enum class OrderState : u8 { Free = 0, Resting = 1, Stop = 2, Pending = 3 };

// One order. Lives in a per-symbol pool; linked into a price level's FIFO when resting.
struct Order {
    Price price{0};           // limit price (effective limit for market orders)
    Qty leaves{0};            // displayed open quantity
    Qty hidden{0};            // iceberg reserve not shown in the book
    Qty display_size{0};      // iceberg refill size (0 = not an iceberg)
    Qty original{0};
    Qty cumulative{0};
    Price stop_price{0};
    Price reserve_price{0};   // price the cash reservation was computed at (buys)
    Cash reserved_cash{0};    // what is still reserved for this buy order
    u64 order_id{0};
    u64 client_order_id{0};
    u64 expire_ns{0};
    u64 seq{0};               // sequence number when it (last) lost priority
    u32 prev{kNil};
    u32 next{kNil};
    u32 session{0};
    u32 account{0};
    u32 generation{0};
    Handle owner_handle{0};
    Side side{Side::Buy};
    OrderType type{OrderType::Limit};
    TimeInForce tif{TimeInForce::GTC};
    StpMode stp{StpMode::CancelNewest};
    u8 flags{0};
    OrderState state{OrderState::Free};
    u8 pad[2]{};

    Qty open_qty() const noexcept { return leaves + hidden; }
};

static_assert(sizeof(Order) == 136);
static_assert(std::has_unique_object_representations_v<Order>, "Order must have no padding (snapshots hash raw bytes)");

// Order storage: one reserved range of address space per symbol, committed 64 KiB at a time as
// the high-water mark grows (the same demand-paging idea as the ladder). Order addresses never
// move, so references stay valid while the pool grows. Freed slots are reused LIFO; the
// allocation order is part of the deterministic state (it decides OrderRefs).
class OrderPool {
public:
    explicit OrderPool(u32 capacity = 0);
    u32 allocate() noexcept;  // kNil when full (or when the OS refuses to commit more memory)
    void release(u32 idx) noexcept;
    Order& operator[](u32 idx) noexcept { return base_[idx]; }
    const Order& operator[](u32 idx) const noexcept { return base_[idx]; }
    u32 capacity() const noexcept { return capacity_; }
    u32 used() const noexcept { return used_; }
    u32 high_water() const noexcept { return high_water_; }
    std::size_t committed_bytes() const noexcept { return committed_ * sizeof(Order); }
    u32 index_of(const Order* o) const noexcept { return static_cast<u32>(o - base_); }

    // Snapshot support.
    const std::vector<u32>& free_stack() const noexcept { return free_stack_; }
    void restore(u32 high_water, std::vector<u32> free_stack, u32 used);

private:
    bool grow_to(u32 n) noexcept;

    kx::win::VirtualReservation mem_;
    Order* base_{nullptr};
    u32 capacity_{0};
    u32 high_water_{0};
    u32 committed_{0};
    u32 used_{0};
    std::vector<u32> free_stack_;
};

// Reference to an order that detects reuse: symbol | generation | pool index.
using OrderRef = u64;
inline OrderRef make_ref(u32 sym, u32 gen, u32 idx) noexcept {
    return (static_cast<u64>(sym) << 48) | (static_cast<u64>(gen & 0xFFFFFF) << 24) | (idx & 0xFFFFFF);
}
inline u32 ref_symbol(OrderRef r) noexcept { return static_cast<u32>(r >> 48); }
inline u32 ref_gen(OrderRef r) noexcept { return static_cast<u32>((r >> 24) & 0xFFFFFF); }
inline u32 ref_index(OrderRef r) noexcept { return static_cast<u32>(r & 0xFFFFFF); }

// ----------------------------------------------------------------------------- symbols

struct SymbolConfig {
    SymbolId id{0};
    std::string name;
    i64 tick_value{1};          // cash units per tick per lot
    u32 price_scale{100};       // ticks per 1.0 of price (display)
    u32 qty_scale{1};           // lots per 1.0 of quantity (display)
    Price reference_price{0};
    Qty max_order_quantity{1'000'000'000};
    Qty default_inventory{0};
    u32 ladder_bits{20};
    u32 max_orders{1u << 18};
    u32 collar_bps{500};        // market orders never trade more than 5% from the mark
    u32 breaker_bps{1000};      // 10% move within the window halts trading
    u32 breaker_window_ms{60'000};
    u32 breaker_halt_ms{5'000};
    MarketModel model{MarketModel::Continuous};
    u64 batch_interval_ns{0};
};

struct Book {
    SymbolConfig cfg;
    u32 index{0};
    PriceLadder bids;
    PriceLadder asks;
    OrderPool pool;
    std::map<std::pair<Price, u64>, u32> buy_stops;   // trigger when last >= stop  (key: stop, seq)
    std::map<std::pair<Price, u64>, u32> sell_stops;  // trigger when last <= stop
    std::vector<u64> pending_ioc;                     // OrderRefs: IOC remainders cancelled after the next auction
    Price last_price{0};
    Price reference{0};
    Qty volume{0};
    Cash turnover{0};
    u64 trade_count{0};
    MarketModel model{MarketModel::Continuous};
    u64 batch_interval_ns{0};
    u64 next_auction_ns{kNever};
    TradingState state{TradingState::Open};
    u64 halt_until_ns{kNever};
    Price breaker_ref{0};
    u64 breaker_window_start{0};
    u64 auctions{0};

    Book(SymbolConfig c, u32 idx);
    PriceLadder& side_ladder(Side s) noexcept { return s == Side::Buy ? bids : asks; }
    PriceLadder& opposite(Side s) noexcept { return s == Side::Buy ? asks : bids; }
    Price mark() const noexcept { return last_price > 0 ? last_price : reference; }
};

// ----------------------------------------------------------------------------- sessions

struct HandleEntry {
    OrderRef ref{0};
    u32 access{0};
    u16 gen{0};
    u8 used{0};
    u8 pad{0};
};

struct Session {
    SessionId id{0};
    AccountId account{0};
    u32 ring_slot{0};
    u32 privileges{0};
    u32 tickets{100};
    bool alive{false};
    bool cancel_on_disconnect{true};
    std::vector<HandleEntry> handles;  // index 0 unused
    std::vector<u32> free_handles;
    u32 live_handles{0};
    std::unordered_map<u64, OrderRef> by_client_id;
};

// ----------------------------------------------------------------------------- outputs

struct Outputs {
    std::vector<Slot> msgs;  // header.session_id = destination session (0 = public)
    std::vector<u32> dirty_symbols;
    void clear() noexcept {
        msgs.clear();
        dirty_symbols.clear();
    }
};

struct DepthLevel {
    Price price{0};
    Qty quantity{0};
    u32 orders{0};
};

struct BookView {
    std::vector<DepthLevel> bids;
    std::vector<DepthLevel> asks;
    Price last_price{0};
    Price reference{0};
    Qty volume{0};
    u64 trade_count{0};
    MarketModel model{MarketModel::Continuous};
    TradingState state{TradingState::Open};
    u64 next_auction_ns{kNever};
    u64 halt_until_ns{kNever};
    Price indicative_price{0};  // batch / halted: where an auction would clear now
    Qty indicative_volume{0};
};

struct ExchangeStats {
    u64 messages{0};
    u64 orders_accepted{0};
    u64 orders_rejected{0};
    u64 trades{0};
    u64 cancels{0};
    u64 auctions{0};
    u64 halts{0};
    u64 stp_events{0};
};

class ExchangeCore {
public:
    ExchangeCore();
    ~ExchangeCore();
    ExchangeCore(const ExchangeCore&) = delete;
    ExchangeCore& operator=(const ExchangeCore&) = delete;

    // Applies one sequenced message. slot.header.seq and logical_time_ns must be stamped.
    // Messages that fail validation produce a Reject, never an exception.
    void apply(const Slot& slot, Outputs& out);

    // Earliest logical time at which a Tick would change something (kNever if none).
    u64 next_deadline_ns() const noexcept;

    // ---- queries (used by publishers, tests, the kernel view)
    u64 now_ns() const noexcept { return now_ns_; }
    u64 last_seq() const noexcept { return last_seq_; }
    std::size_t symbol_count() const noexcept { return books_.size(); }
    const Book* book(SymbolId id) const noexcept;
    const Book* book_by_index(std::size_t i) const noexcept { return i < books_.size() ? books_[i].get() : nullptr; }
    std::optional<SymbolId> find_symbol(std::string_view name) const;
    BookView view(SymbolId id, std::size_t depth) const;
    const Ledger& ledger() const noexcept { return ledger_; }
    const Session* session(SessionId id) const noexcept;
    std::size_t session_count() const noexcept { return sessions_.size(); }
    const ExchangeStats& stats() const noexcept { return stats_; }
    // Every live (resting or stop) order of a symbol, in book priority order.
    std::vector<const Order*> orders(SymbolId id) const;

    // Memory housekeeping for the paged ladders (not part of logical state).
    void sweep_ladders(u32 idle_sweeps);

    // ---- determinism and recovery
    std::vector<std::uint8_t> snapshot() const;
    void restore(const std::vector<std::uint8_t>& bytes);
    u64 state_hash() const;
    // Empty string if every invariant holds, else a description of the first violation.
    std::string check_invariants() const;

private:
    // dispatch targets
    void on_genesis(const schema::Genesis& m, Outputs& out);
    void on_add_symbol(const schema::AddSymbol& m, Outputs& out);
    void on_logon(const schema::MessageHeader& h, const schema::Logon& m, Outputs& out);
    void on_logoff(const schema::Logoff& m, Outputs& out);
    void on_ring_died(const schema::RingDied& m, Outputs& out);
    void on_new_order(const schema::MessageHeader& h, const schema::NewOrder& m, Outputs& out);
    void on_cancel(const schema::MessageHeader& h, const schema::CancelOrder& m, Outputs& out);
    void on_amend(const schema::MessageHeader& h, const schema::AmendOrder& m, Outputs& out);
    void on_cancel_all(const schema::MessageHeader& h, const schema::CancelAll& m, Outputs& out);
    void on_duplicate(const schema::MessageHeader& h, const schema::DuplicateHandle& m, Outputs& out);
    void on_close_handle(const schema::MessageHeader& h, const schema::CloseHandle& m);
    void on_set_reference(const schema::MessageHeader& h, const schema::SetReference& m, Outputs& out);
    void on_set_model(const schema::SetMarketModel& m, Outputs& out);
    void on_deposit(const schema::Deposit& m, Outputs& out);
    void on_expire_day(const schema::ExpireDayOrders& m, Outputs& out);
    void on_tick(u64 t, Outputs& out);

    // sessions and handles
    Session* live_session(SessionId id) noexcept;
    bool has_privilege(SessionId id, u32 priv) const noexcept;
    Handle alloc_handle(Session& s, OrderRef ref, u32 access);
    void free_handle(Session& s, Handle h);
    std::optional<OrderRef> resolve_handle(Session& s, Handle h, u32 needed, RejectReason& why);
    void close_session(Session& s, bool cancel_orders, Outputs& out);

    // orders
    Book* book_mut(SymbolId id) noexcept;
    Order* deref(OrderRef ref, u32* idx = nullptr) noexcept;
    void submit(Book& b, u32 idx, Outputs& out, bool fresh);
    void match(Book& b, u32 idx, Outputs& out);
    void rest(Book& b, u32 idx, Outputs& out);
    void unlink(Book& b, u32 idx);
    void finish(Book& b, u32 idx, ExecType type, RejectReason reason, Outputs& out);
    void release_reservation(Book& b, Order& o, Qty qty);
    bool reserve_for(Book& b, Order& o, Qty qty, Price reserve_price);
    Qty fok_available(Book& b, const Order& taker);
    void fill(Book& b, u32 maker_idx, u32 taker_idx, Qty qty, Price price, bool auction, Outputs& out);
    void refill_iceberg(Book& b, u32 idx);
    void check_stops(Book& b, Outputs& out);
    void trigger(Book& b, u32 idx, Outputs& out);
    void check_breaker(Book& b, Outputs& out);
    void run_auction(Book& b, Outputs& out);
    std::pair<Price, Qty> clearing_price(const Book& b) const;
    void emit_status(Book& b, Outputs& out);
    void mark_dirty(Book& b, Outputs& out);

    // outputs
    void report(const Order& o, const Book& b, ExecType type, Outputs& out, Qty last_qty = 0, Price last_px = 0,
                RejectReason reason = RejectReason::None, bool is_maker = false);
    void reject(const schema::MessageHeader& h, const schema::NewOrder& m, RejectReason why, Outputs& out);
    void reject_simple(SessionId sid, u64 client_order_id, u32 symbol, Handle h, RejectReason why, Outputs& out);
    void touch_account(AccountId a, u32 symbol_index);
    void flush_account_updates(Outputs& out);

    Cash buy_reservation(const Book& b, Price price, Qty qty) const;
    Cash notional(const Book& b, Price price, Qty qty) const;
    Cash fee(Cash notional, u32 bps) const noexcept;

    // configuration (from Genesis)
    Cash default_cash_{1'000'000 * kCashPerQuote};
    u32 taker_fee_bps_{0};
    u32 maker_fee_bps_{0};
    u32 max_handles_{1u << 20};
    bool genesis_done_{false};

    u64 now_ns_{0};
    u64 last_seq_{0};
    u64 next_order_id_{1};
    u64 next_trade_id_{1};
    SessionId next_session_id_{1};
    u64 last_sweep_ns_{0};

    std::vector<std::unique_ptr<Book>> books_;
    std::unordered_map<SymbolId, u32> book_index_;
    std::vector<Session> sessions_;  // index = session id (0 unused)
    Ledger ledger_;
    TimerWheel timers_;
    ExchangeStats stats_;
    std::vector<std::pair<AccountId, u32>> touched_;
    std::vector<TimerEntry> expired_scratch_;
    bool in_stops_{false};
    u64 current_seq_{0};
};

}  // namespace kx::core
