// kx-agent - synthetic market participants that talk to the engine over shared-memory rings.
//
//   kx-agent --strategy mm|noise|momentum|sniper|flooder [--symbols KXOS,NQSYN] [--rate 50]
//            [--instance main] [--name NAME] [--seed N] [--tickets 100] [--vol 0.6]
//            [--size-usd 2000] [--spread-bps 8] [--levels 3] [--quiet]
//
//   mm        quotes a ladder of bids and asks around a fair value that follows a geometric
//             random walk (or the exchange's reference price with --anchor), skewed by inventory
//   noise     Poisson flow of small limit and marketable orders around the mid; cancels old ones
//   momentum  EMA crossover on the mid; trades in the direction of the trend, with a position cap
//   sniper    spins on the seqlocked market-data page and lifts any quote that is stale versus the
//             last trade (latency arbitrage). On a batch-auction symbol its speed buys nothing:
//             compare its P&L on KXOS vs KXOS.B
//   flooder   sends and cancels orders as fast as the ring allows - a noisy neighbour. With the
//             stride scheduler and few tickets it cannot starve the other clients
//
// Prices are integer ticks and sizes integer lots (see the symbol directory for the scales).

#include "kx/ipc/client.hpp"
#include "kx/ipc/market_view.hpp"
#include "kx/ipc/services.hpp"
#include "kx/win/shared_section.hpp"
#include "kx/win/clock.hpp"
#include "kx/win/crash.hpp"
#include "kx/win/process.hpp"
#include "kx/win/shutdown.hpp"
#include "kx/win/timer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

using namespace kx;
using namespace kx::schema;

namespace {

struct Options {
    std::string instance{"main"};
    std::string strategy{"noise"};
    std::string name;
    std::vector<std::string> symbols;
    double rate{20};          // decisions per second
    u64 seed{0};
    u32 tickets{100};
    double vol{0.03};         // volatility of the mm fair-value walk per sqrt(hour) (0.03 = 3%)
    double size_usd{2'000};
    double spread_bps{8};
    int levels{3};
    bool anchor{false};
    bool quiet{false};
    std::string data;
};

struct Sym {
    u32 id{0};
    u32 md_index{0};
    std::string name;
    u32 price_scale{100};
    u32 qty_scale{1};
    MarketModel model{MarketModel::Continuous};
};

struct OpenOrder {
    u32 symbol{0};
    Side side{Side::Buy};
    i64 price{0};
    i64 leaves{0};
    u64 sent_ns{0};
    bool acked{false};
    bool cancel_sent{false};
};

double uniform(std::mt19937_64& r) { return std::uniform_real_distribution<double>(0.0, 1.0)(r); }

class Agent {
public:
    explicit Agent(Options o) : o_(std::move(o)), rng_(o_.seed) {}
    virtual ~Agent() = default;

    int run() {
        auto& stop = win::ShutdownSignal::instance();
        ipc::ConnectOptions co;
        co.instance = o_.instance;
        co.name = o_.name;
        co.kind = ClientKind::Agent;
        co.tickets = o_.tickets;
        co.wait_for_engine_ms = 30'000;
        client_ = ipc::Client::connect(co);
        const auto l = client_.logon(o_.name, static_cast<u32>(Privilege::Trade));
        if (!l) {
            std::fprintf(stderr, "kx-agent %s: logon failed\n", o_.name.c_str());
            return 2;
        }
        session_ = l->session_id;
        view_ = std::make_unique<ipc::MarketView>(o_.instance);
        resolve_symbols();
        if (syms_.empty()) {
            std::fprintf(stderr, "kx-agent %s: no symbols\n", o_.name.c_str());
            return 2;
        }
        log("logged on as session " + std::to_string(session_) + ", trading " + std::to_string(syms_.size()) +
            " symbols");
        claim_slot();
        start();
        win::PeriodicTicker ticker(static_cast<u64>(1e9 / std::max(0.1, o_.rate)));
        u64 dead_since = 0;
        u64 last_report = win::now_ns();
        while (!stop.requested()) {
            if (busy_loop()) {
                pump();
                step();
            } else {
                ticker.wait_next();
                pump();
                step();
            }
            const u64 now = win::now_ns();
            if (!client_.connected()) {
                log("the engine dropped this connection: exiting (the supervisor restarts us)");
                return 3;
            }
            if (!client_.engine_alive()) {
                dead_since = dead_since == 0 ? now : dead_since;
                if (now - dead_since > 5'000'000'000ULL) {
                    log("engine gone for 5 s: exiting (the supervisor restarts us)");
                    return 3;
                }
            } else {
                dead_since = 0;
            }
            if (now - last_report > 10'000'000'000ULL) {
                last_report = now;
                report();
            }
            if (now - last_publish_ > 500'000'000ULL) {
                last_publish_ = now;
                publish();
            }
        }
        release_slot();
        client_.close();
        return 0;
    }

protected:
    virtual void start() {}
    virtual void step() = 0;
    virtual bool busy_loop() const { return false; }
    virtual void on_fill(const Sym&, Side, i64 /*price*/, i64 /*qty*/) {}

    void log(const std::string& s) const {
        if (!o_.quiet) {
            std::printf("[%s] %s\n", o_.name.c_str(), s.c_str());
            std::fflush(stdout);
        }
    }

    void resolve_symbols() {
        for (int attempt = 0; attempt < 100 && view_->symbol_count() == 0; ++attempt) {
            ::Sleep(50);
        }
        for (u32 i = 0; i < view_->symbol_count(); ++i) {
            const ipc::MdSymbol& m = view_->symbol(i);
            const std::string n(get_str(m.name));
            if (!o_.symbols.empty() && std::find(o_.symbols.begin(), o_.symbols.end(), n) == o_.symbols.end()) {
                continue;
            }
            Sym s;
            s.id = m.symbol_id;
            s.md_index = i;
            s.name = n;
            s.price_scale = m.price_scale;
            s.qty_scale = m.qty_scale;
            ipc::MdBook b{};
            if (view_->read(i, b)) {
                s.model = static_cast<MarketModel>(b.model);
            }
            syms_.push_back(s);
        }
    }

    bool book(const Sym& s, ipc::MdBook& out) const { return view_->read(s.md_index, out); }

    // Fair mid: book mid if two-sided, else last trade, else reference.
    static i64 mid_of(const ipc::MdBook& b) {
        if (b.bid_count > 0 && b.ask_count > 0) {
            return (b.bids[0].price + b.asks[0].price) / 2;
        }
        if (b.last_price > 0) {
            return b.last_price;
        }
        return b.reference;
    }

    // Lots worth about size_usd at 'price' ticks, randomised by factor in [lo, hi].
    i64 lots_for(const Sym& s, i64 price, double lo = 0.5, double hi = 1.5) {
        const double px = static_cast<double>(price) / s.price_scale;
        if (px <= 0) {
            return 1;
        }
        const double units = o_.size_usd / px * (lo + (hi - lo) * uniform(rng_));
        return std::max<i64>(1, static_cast<i64>(units * s.qty_scale));
    }

    static i64 bps(i64 price, double b) { return static_cast<i64>(std::llround(static_cast<double>(price) * b / 10'000.0)); }

    u64 send_order(const Sym& s, Side side, i64 price, i64 qty, TimeInForce tif, OrderType type = OrderType::Limit,
                   u8 flags = 0) {
        if (qty <= 0 || (type == OrderType::Limit && price <= 0)) {
            return 0;
        }
        NewOrder o{};
        o.symbol_id = s.id;
        o.side = side;
        o.price = price;
        o.quantity = qty;
        o.order_type = type;
        o.time_in_force = tif;
        o.flags = flags;
        o.stp_mode = StpMode::CancelNewest;
        o.client_order_id = next_clid_++;
        if (!client_.send(o, session_, 50)) {
            ++send_fail_;
            return 0;
        }
        ++sent_;
        if (tif != TimeInForce::IOC && tif != TimeInForce::FOK) {
            open_[o.client_order_id] = OpenOrder{s.id, side, price, qty, win::now_ns(), false, false};
        }
        return o.client_order_id;
    }

    void cancel(u64 clid) {
        auto it = open_.find(clid);
        if (it == open_.end() || it->second.cancel_sent) {
            return;
        }
        CancelOrder c{};
        c.client_order_id = clid;
        c.symbol_id = it->second.symbol;
        if (client_.send(c, session_, 50)) {
            it->second.cancel_sent = true;
            ++sent_;
        }
    }

    void cancel_symbol(u32 symbol) {
        std::vector<u64> ids;
        for (const auto& [id, o] : open_) {
            if (o.symbol == symbol) {
                ids.push_back(id);
            }
        }
        for (u64 id : ids) {
            cancel(id);
        }
    }

    void amend(u64 clid, i64 new_price, i64 new_qty) {
        auto it = open_.find(clid);
        if (it == open_.end() || it->second.cancel_sent || !it->second.acked) {
            return;
        }
        AmendOrder a{};
        a.client_order_id = clid;
        a.symbol_id = it->second.symbol;
        a.new_price = new_price;
        a.new_quantity = new_qty;
        if (client_.send(a, session_, 50)) {
            it->second.price = new_price;
            it->second.leaves = new_qty;
            ++sent_;
        }
    }

    void pump() {
        Slot buf[256];
        for (int round = 0; round < 64; ++round) {
            const std::size_t n = client_.receive(buf);
            for (std::size_t i = 0; i < n; ++i) {
                handle(buf[i]);
            }
            if (n < std::size(buf)) {
                break;
            }
        }
    }

    void handle(const Slot& s) {
        switch (s.type()) {
            case MsgType::ExecReport: {
                const ExecReport r = s.get<ExecReport>();
                auto it = open_.find(r.client_order_id);
                switch (r.exec_type) {
                    case ExecType::Ack:
                        if (it != open_.end()) {
                            it->second.acked = true;
                        }
                        break;
                    case ExecType::PartialFill:
                    case ExecType::Fill:
                        ++fills_;
                        if (const Sym* sym = find(r.symbol_id)) {
                            const i64 signed_qty = r.side == Side::Buy ? r.last_quantity : -r.last_quantity;
                            position_[r.symbol_id] += signed_qty;
                            cash_ticks_[r.symbol_id] -= static_cast<double>(signed_qty) * static_cast<double>(r.last_price);
                            volume_[r.symbol_id] += r.last_quantity;
                            ++sym_fills_[r.symbol_id];
                            ipc::MdBook mb{};
                            if (book(*sym, mb) && mid_of(mb) > 0) {
                                const double mid = static_cast<double>(mid_of(mb));
                                const double edge = (mid - static_cast<double>(r.last_price)) / mid * 10'000.0;
                                edge_sum_[r.symbol_id] += r.side == Side::Buy ? edge : -edge;
                            }
                            on_fill(*sym, r.side, r.last_price, r.last_quantity);
                        }
                        if (it != open_.end()) {
                            it->second.leaves = r.leaves_quantity;
                            if (r.exec_type == ExecType::Fill || r.leaves_quantity == 0) {
                                open_.erase(it);
                            }
                        }
                        break;
                    case ExecType::Amended:
                        if (it != open_.end()) {
                            it->second.price = r.price;
                            it->second.leaves = r.leaves_quantity;
                        }
                        break;
                    case ExecType::Reject:
                        ++rejects_;
                        last_reject_ = r.reject_reason;
                        if (it != open_.end() && !it->second.acked) {
                            open_.erase(it);
                        } else if (it != open_.end() && r.reject_reason == RejectReason::UnknownHandle) {
                            open_.erase(it);
                        } else if (it != open_.end() && r.reject_reason == RejectReason::PriceOutsideBand) {
                            // The reference price jumped (a real-data replay, a halt): every resting
                            // quote on this symbol is now outside the band and cannot be amended.
                            // Pull them all; the strategy re-quotes around the new reference.
                            cancel_symbol(it->second.symbol);
                        }
                        break;
                    case ExecType::Canceled:
                    case ExecType::Expired:
                        if (it != open_.end()) {
                            open_.erase(it);
                        }
                        break;
                    default:
                        break;
                }
                break;
            }
            default:
                break;
        }
    }

    const Sym* find(u32 id) const {
        for (const Sym& s : syms_) {
            if (s.id == id) {
                return &s;
            }
        }
        return nullptr;
    }

    void report() {
        std::ostringstream ss;
        ss << "sent " << sent_ << " fills " << fills_ << " rejects " << rejects_;
        if (rejects_ > 0) {
            ss << " (last " << to_string(last_reject_) << ")";
        }
        ss << " open " << open_.size();
        for (const Sym& s : syms_) {
            ipc::MdBook b{};
            if (!book(s, b)) {
                continue;
            }
            const double mark = static_cast<double>(mid_of(b));
            const double pnl = cash_ticks_[s.id] + static_cast<double>(position_[s.id]) * mark;
            ss << " | " << s.name << " pos " << position_[s.id] << " pnl "
               << pnl / s.price_scale / std::max<u32>(1, s.qty_scale);
        }
        log(ss.str());
    }

    static bool process_alive(u32 pid) {
        HANDLE h = ::OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (h == nullptr) {
            return GetLastError() == ERROR_ACCESS_DENIED;  // exists but not ours to open
        }
        const bool alive = ::WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
        ::CloseHandle(h);
        return alive;
    }

    // ---- scoreboard in "<inst>.agents"
    void claim_slot() {
        try {
            agents_sec_ = win::SharedSection::create_or_open(ipc::section_name(o_.instance, "agents"),
                                                             sizeof(ipc::AgentSection));
            agents_ = agents_sec_.as<ipc::AgentSection>();
            // A fresh section is all zeroes, which is already a valid empty table: agents that
            // start at the same instant only race to stamp the magic, never to wipe each other.
            u64 expected = 0;
            std::atomic_ref<u64>(agents_->magic).compare_exchange_strong(expected, ipc::kAgentsMagic);
            const u32 me = win::current_pid();
            for (u32 i = 0; i < ipc::kMaxAgents && slot_ < 0; ++i) {
                ipc::AgentSlot& s = agents_->slots[i];
                u32 owner = s.owner_pid.load();
                // A slot is reusable only when its owner process is gone (a fresh claim has no
                // heartbeat yet, so heartbeat age alone would let simultaneous starters steal it).
                const bool stale = owner != 0 && owner != me && !process_alive(owner);
                if ((owner == 0 || stale) && s.owner_pid.compare_exchange_strong(owner, me)) {
                    slot_ = static_cast<int>(i);
                }
            }
        } catch (...) {
            agents_ = nullptr;
        }
        started_ns_ = win::wall_clock_ns();
    }
    void release_slot() {
        if (agents_ != nullptr && slot_ >= 0) {
            agents_->slots[slot_].owner_pid.store(0);
        }
    }
    void publish() {
        if (agents_ == nullptr || slot_ < 0) {
            return;
        }
        ipc::AgentStats st{};
        std::memcpy(st.name, o_.name.data(), std::min(o_.name.size(), sizeof(st.name) - 1));
        std::memcpy(st.strategy, o_.strategy.data(), std::min(o_.strategy.size(), sizeof(st.strategy) - 1));
        st.pid = win::current_pid();
        st.heartbeat_ns = win::wall_clock_ns();
        st.started_ns = started_ns_;
        st.sent = sent_;
        st.fills = fills_;
        st.rejects = rejects_;
        st.open_orders = open_.size();
        st.throttled = send_fail_;
        for (const Sym& s : syms_) {
            if (st.nsym >= ipc::kAgentSymbols) {
                break;
            }
            ipc::AgentSymStats& a = st.syms[st.nsym++];
            a.symbol_id = s.id;
            a.position = position_[s.id];
            a.volume = volume_[s.id];
            a.fills = sym_fills_[s.id];
            ipc::MdBook b{};
            const double mark = book(s, b) ? static_cast<double>(mid_of(b)) : 0.0;
            a.pnl = (cash_ticks_[s.id] + static_cast<double>(position_[s.id]) * mark) /
                    (static_cast<double>(s.price_scale) * static_cast<double>(std::max<u32>(1, s.qty_scale)));
            a.edge_bps = sym_fills_[s.id] > 0 ? edge_sum_[s.id] / static_cast<double>(sym_fills_[s.id]) : 0.0;
        }
        agents_->slots[slot_].stats.write(st);
    }

    Options o_;
    std::mt19937_64 rng_;
    ipc::Client client_;
    u32 session_{0};
    std::unique_ptr<ipc::MarketView> view_;
    std::vector<Sym> syms_;
    std::map<u64, OpenOrder> open_;
    std::unordered_map<u32, i64> position_;
    std::unordered_map<u32, double> cash_ticks_;
    std::unordered_map<u32, i64> volume_;
    std::unordered_map<u32, u64> sym_fills_;
    std::unordered_map<u32, double> edge_sum_;
    win::SharedSection agents_sec_;
    ipc::AgentSection* agents_{nullptr};
    int slot_{-1};
    u64 started_ns_{0};
    u64 last_publish_{0};
    u64 next_clid_{1};
    u64 sent_{0};
    u64 send_fail_{0};
    u64 fills_{0};
    u64 rejects_{0};
    RejectReason last_reject_{RejectReason::None};
};

// ----------------------------------------------------------------------------- market maker

class MarketMaker final : public Agent {
public:
    using Agent::Agent;

private:
    struct Quote {
        double fair{0};
        double ref0{0};
        std::vector<u64> bids;
        std::vector<u64> asks;
        u64 last_ns{0};
    };

    void start() override {
        for (const Sym& s : syms_) {
            ipc::MdBook b{};
            book(s, b);
            Quote q;
            q.fair = static_cast<double>(mid_of(b) > 0 ? mid_of(b) : b.reference);
            q.ref0 = static_cast<double>(b.reference);
            q.last_ns = win::now_ns();
            q.bids.assign(static_cast<std::size_t>(o_.levels), 0);
            q.asks.assign(static_cast<std::size_t>(o_.levels), 0);
            quotes_[s.id] = q;
        }
    }

    void step() override {
        const u64 now = win::now_ns();
        for (const Sym& s : syms_) {
            Quote& q = quotes_[s.id];
            ipc::MdBook b{};
            if (!book(s, b) || q.fair <= 0) {
                continue;
            }
            const double dt_h = static_cast<double>(now - q.last_ns) / 3.6e12;
            q.last_ns = now;
            if (o_.anchor || (q.ref0 > 0 && std::abs(static_cast<double>(b.reference) - q.ref0) > 0.5 &&
                              b.reference != b.last_price)) {
                // Someone (the market-data feed) is steering the reference: follow it.
                q.fair = q.fair + 0.3 * (static_cast<double>(b.reference) - q.fair);
            } else {
                // Geometric random walk, gently pulled toward the traded mid.
                const double z = std::normal_distribution<double>(0.0, 1.0)(rng_);
                q.fair *= std::exp(o_.vol * std::sqrt(std::max(dt_h, 1e-9)) * z);
                const i64 mid = mid_of(b);
                if (mid > 0) {
                    q.fair += 0.02 * (static_cast<double>(mid) - q.fair);
                }
            }
            // Inventory skew: lean the quotes against the position.
            const i64 unit = lots_for(s, static_cast<i64>(q.fair), 1.0, 1.0);
            const double inv = static_cast<double>(position_[s.id]) / static_cast<double>(std::max<i64>(1, unit * 10));
            const double skew_bps = std::clamp(inv, -1.0, 1.0) * o_.spread_bps;
            const i64 fair = static_cast<i64>(q.fair);
            for (int lvl = 0; lvl < o_.levels; ++lvl) {
                const double half = o_.spread_bps / 2 + o_.spread_bps * 0.6 * lvl;
                const i64 bid = fair - std::max<i64>(1, bps(fair, half + skew_bps));
                const i64 ask = fair + std::max<i64>(1, bps(fair, half - skew_bps));
                requote(s, q.bids[static_cast<std::size_t>(lvl)], Side::Buy, bid, lvl);
                requote(s, q.asks[static_cast<std::size_t>(lvl)], Side::Sell, std::max(ask, bid + 1), lvl);
            }
        }
    }

    void requote(const Sym& s, u64& clid, Side side, i64 price, int lvl) {
        auto it = clid != 0 ? open_.find(clid) : open_.end();
        if (it == open_.end()) {
            clid = send_order(s, side, price, lots_for(s, price) * (lvl + 1), TimeInForce::GTC, OrderType::Limit,
                              static_cast<u8>(OrderFlag::PostOnly));
            return;
        }
        if (!it->second.acked || it->second.cancel_sent) {
            return;
        }
        const i64 tol = std::max<i64>(1, bps(price, o_.spread_bps / 4));
        if (std::abs(it->second.price - price) > tol) {
            amend(clid, price, it->second.leaves);
        }
    }

    std::unordered_map<u32, Quote> quotes_;
};

// ----------------------------------------------------------------------------- noise trader

class Noise final : public Agent {
public:
    using Agent::Agent;

private:
    void step() override {
        const u64 now = win::now_ns();
        const Sym& s = syms_[static_cast<std::size_t>(rng_() % syms_.size())];
        ipc::MdBook b{};
        if (!book(s, b)) {
            return;
        }
        const i64 mid = mid_of(b);
        if (mid <= 0) {
            return;
        }
        // Lean against our own inventory a little so the account does not drain one way.
        const double lean = std::clamp(static_cast<double>(position_[s.id]) /
                                           static_cast<double>(std::max<i64>(1, lots_for(s, mid, 1, 1) * 20)),
                                       -0.3, 0.3);
        const Side side = uniform(rng_) < 0.5 + lean ? Side::Sell : Side::Buy;
        const double u = uniform(rng_);
        if (u < 0.35) {
            // Marketable: cross a few bps past the touch (IOC limit = protected market order).
            const i64 px = side == Side::Buy ? mid + bps(mid, 15) : mid - bps(mid, 15);
            send_order(s, side, px, lots_for(s, mid, 0.2, 1.0), TimeInForce::IOC);
        } else {
            const double off = std::abs(std::normal_distribution<double>(4.0, 12.0)(rng_));
            const i64 px = side == Side::Buy ? mid - bps(mid, off) : mid + bps(mid, off);
            send_order(s, side, std::max<i64>(1, px), lots_for(s, mid, 0.2, 1.5), TimeInForce::GTC);
        }
        // Cancel stale resting orders (older than 3-20 s), keep at most 40 open.
        for (auto it = open_.begin(); it != open_.end(); ++it) {
            const u64 age = now - it->second.sent_ns;
            if ((age > 3'000'000'000ULL && uniform(rng_) < 0.15) || age > 20'000'000'000ULL || open_.size() > 40) {
                cancel(it->first);
            }
        }
    }
};

// ----------------------------------------------------------------------------- momentum

class Momentum final : public Agent {
public:
    using Agent::Agent;

private:
    struct State {
        double fast{0};
        double slow{0};
        int warm{0};
    };
    void step() override {
        for (const Sym& s : syms_) {
            ipc::MdBook b{};
            if (!book(s, b)) {
                continue;
            }
            const i64 mid = mid_of(b);
            if (mid <= 0) {
                continue;
            }
            State& st = st_[s.id];
            const double m = static_cast<double>(mid);
            st.fast = st.warm == 0 ? m : st.fast + 0.25 * (m - st.fast);
            st.slow = st.warm == 0 ? m : st.slow + 0.03 * (m - st.slow);
            if (++st.warm < 40) {
                continue;
            }
            const double signal = (st.fast - st.slow) / st.slow * 10'000.0;  // bps
            const i64 unit = lots_for(s, mid, 1.0, 1.0);
            const i64 cap = unit * 8;
            const i64 pos = position_[s.id];
            if (signal > 3.0 && pos < cap && uniform(rng_) < 0.5) {
                send_order(s, Side::Buy, mid + bps(mid, 10), unit, TimeInForce::IOC);
            } else if (signal < -3.0 && pos > -cap && uniform(rng_) < 0.5) {
                send_order(s, Side::Sell, mid - bps(mid, 10), unit, TimeInForce::IOC);
            } else if (std::abs(signal) < 0.5 && pos != 0 && uniform(rng_) < 0.2) {
                // Trend faded: flatten.
                send_order(s, pos > 0 ? Side::Sell : Side::Buy, pos > 0 ? mid - bps(mid, 10) : mid + bps(mid, 10),
                           std::min<i64>(std::abs(pos), unit), TimeInForce::IOC);
            }
        }
    }
    std::unordered_map<u32, State> st_;
};

// ----------------------------------------------------------------------------- sniper

class Sniper final : public Agent {
public:
    using Agent::Agent;

private:
    bool busy_loop() const override { return true; }
    void step() override {
        bool any = false;
        for (const Sym& s : syms_) {
            const u64 v = view_->version(s.md_index);
            u64& seen = seen_[s.id];
            if (v == seen) {
                continue;
            }
            seen = v;
            any = true;
            ipc::MdBook b{};
            if (!book(s, b) || b.last_price <= 0) {
                continue;
            }
            // A resting ask below (or bid above) the last trade by more than the threshold is a
            // quote someone has not had time to pull: take it.
            const i64 thr = std::max<i64>(1, bps(b.last_price, 6));
            if (b.ask_count > 0 && b.asks[0].price < b.last_price - thr && position_[s.id] < cap(s, b)) {
                send_order(s, Side::Buy, b.asks[0].price, std::min(b.asks[0].quantity, lots_for(s, b.last_price)),
                           TimeInForce::IOC);
            } else if (b.bid_count > 0 && b.bids[0].price > b.last_price + thr && position_[s.id] > -cap(s, b)) {
                send_order(s, Side::Sell, b.bids[0].price, std::min(b.bids[0].quantity, lots_for(s, b.last_price)),
                           TimeInForce::IOC);
            } else if (position_[s.id] != 0 && uniform(rng_) < 0.01) {
                // Unwind slowly at the touch.
                const i64 pos = position_[s.id];
                if (pos > 0 && b.bid_count > 0) {
                    send_order(s, Side::Sell, b.bids[0].price, std::min(pos, b.bids[0].quantity), TimeInForce::IOC);
                } else if (pos < 0 && b.ask_count > 0) {
                    send_order(s, Side::Buy, b.asks[0].price, std::min(-pos, b.asks[0].quantity), TimeInForce::IOC);
                }
            }
        }
        if (!any) {
            ::SwitchToThread();  // spin politely: the md page version is the "interrupt"
            if (++idle_ > 2'000) {
                idle_ = 0;
                ::Sleep(1);
            }
        }
    }
    i64 cap(const Sym& s, const ipc::MdBook& b) { return lots_for(s, b.last_price, 1, 1) * 10; }
    std::unordered_map<u32, u64> seen_;
    u32 idle_{0};
};

// ----------------------------------------------------------------------------- flooder

class Flooder final : public Agent {
public:
    using Agent::Agent;

private:
    bool busy_loop() const override { return true; }
    void step() override {
        // Far-from-the-market orders (never trade), each cancelled right after: pure load.
        const Sym& s = syms_[static_cast<std::size_t>(rng_() % syms_.size())];
        ipc::MdBook b{};
        if (!book(s, b)) {
            return;
        }
        const i64 mid = mid_of(b);
        if (mid <= 0) {
            return;
        }
        std::vector<Slot> batch;
        for (int i = 0; i < 32; ++i) {
            NewOrder o{};
            o.symbol_id = s.id;
            o.side = (i & 1) ? Side::Buy : Side::Sell;
            o.price = o.side == Side::Buy ? mid - bps(mid, 300) : mid + bps(mid, 300);
            o.quantity = 1;
            o.order_type = OrderType::Limit;
            o.time_in_force = TimeInForce::GTC;
            o.client_order_id = next_clid_++;
            batch.push_back(make_slot(o, session_));
            CancelOrder c{};
            c.client_order_id = o.client_order_id;
            c.symbol_id = s.id;
            batch.push_back(make_slot(c, session_));
        }
        const std::size_t n = client_.send_batch(batch);
        sent_ += n;
        if (n < batch.size()) {
            // Ring full: the engine is not serving us faster - that is the scheduler working.
            ++throttled_;
            ::SwitchToThread();
        }
        if (o_.rate > 0 && o_.rate < 1e6) {
            // --rate caps batches per second for the flooder.
            const u64 period = static_cast<u64>(1e9 / o_.rate);
            const u64 now = win::now_ns();
            if (now < next_) {
                ::Sleep(static_cast<DWORD>((next_ - now) / 1'000'000ULL));
            }
            next_ = std::max(next_, now) + period;
        }
    }
    u64 throttled_{0};
    u64 next_{0};
};

std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ',') {
            if (!cur.empty()) {
                out.push_back(cur);
            }
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) {
        out.push_back(cur);
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    try {
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            auto next = [&]() -> std::string {
                if (i + 1 >= argc) {
                    throw std::runtime_error(a + " needs a value");
                }
                return argv[++i];
            };
            if (a == "--instance") {
                o.instance = next();
            } else if (a == "--strategy") {
                o.strategy = next();
            } else if (a == "--name") {
                o.name = next();
            } else if (a == "--symbols") {
                o.symbols = split(next());
            } else if (a == "--rate") {
                o.rate = std::stod(next());
            } else if (a == "--seed") {
                o.seed = std::stoull(next());
            } else if (a == "--tickets") {
                o.tickets = static_cast<u32>(std::stoul(next()));
            } else if (a == "--vol") {
                o.vol = std::stod(next());
            } else if (a == "--size-usd") {
                o.size_usd = std::stod(next());
            } else if (a == "--spread-bps") {
                o.spread_bps = std::stod(next());
            } else if (a == "--levels") {
                o.levels = std::clamp(std::stoi(next()), 1, 10);
            } else if (a == "--anchor") {
                o.anchor = true;
            } else if (a == "--data") {
                o.data = next();
            } else if (a == "--quiet") {
                o.quiet = true;
            } else {
                throw std::runtime_error("unknown option " + a);
            }
        }
        if (o.name.empty()) {
            o.name = o.strategy + "-" + std::to_string(kx::win::current_pid());
        }
        if (o.seed == 0) {
            o.seed = kx::win::now_ns() ^ (static_cast<u64>(kx::win::current_pid()) << 32);
        }
        kx::win::ShutdownSignal::instance();
        const std::filesystem::path data = o.data.empty() ? std::filesystem::path("data") / o.instance : std::filesystem::path(o.data);
        kx::win::install_crash_handler(data / "dumps", "kx-agent");
        std::unique_ptr<Agent> agent;
        if (o.strategy == "mm") {
            agent = std::make_unique<MarketMaker>(o);
        } else if (o.strategy == "noise") {
            agent = std::make_unique<Noise>(o);
        } else if (o.strategy == "momentum") {
            agent = std::make_unique<Momentum>(o);
        } else if (o.strategy == "sniper") {
            agent = std::make_unique<Sniper>(o);
        } else if (o.strategy == "flooder") {
            agent = std::make_unique<Flooder>(o);
        } else {
            throw std::runtime_error("strategy must be mm, noise, momentum, sniper or flooder");
        }
        return agent->run();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "kx-agent: %s\n", e.what());
        return 1;
    }
}
