// kx-gateway - HTTP + WebSocket front door of a KernelX instance.
//
//   kx-gateway [--instance main] [--data data/main] [--port 8080] [--bind 127.0.0.1] [--web web/dist]
//
// One thread runs everything: the IOCP network loop, the engine client ring, the broadcast
// reader and the market-data pages. Web sessions are multiplexed over a single engine ring (each
// logon becomes its own engine session with its own account). Time-travel replays run on a worker
// thread and hand their result back through the completion port.
//
// REST (JSON)                                   WebSocket /ws  {"op":"subscribe","channels":[...]}
//   GET  /api/symbols                             book:SYM        conflated, <= 20/s, on change
//   GET  /api/book?symbol=&depth=                 trades:SYM      batched every loop
//   GET  /api/trades?symbol=&limit=               candles:SYM:RES latest candle, 2/s
//   GET  /api/candles?symbol=&res=&from=&to=&limit=&series=trade|ref
//   GET  /api/status        engine + services     status          2/s
//   GET  /api/processes     supervisor            processes       1/s
//   GET  /api/agents        agent scoreboards     agents          1/s
//   GET  /api/journal       segments/checkpoints  orders          (after {"op":"auth","token":..})
//   GET  /api/replay?seq=&depth=   time travel
//   GET  /api/logs?name=&lines=
//   POST /api/session {username}            -> {token, session, account}
//   GET  /api/account?token=                -> cash, positions, open orders, fills
//   POST /api/orders {token,symbol,side,type,price,qty,tif,postOnly}
//   POST /api/cancel {token, clientOrderId} | {token, symbol, all:true}
//   POST /api/control {action: kill|stop|start|restart|kill-group, target}
//                     {action: model, symbol, model: batch|continuous, intervalMs}

#include "http.hpp"
#include "json.hpp"
#include "net.hpp"

#include "kx/ipc/broadcast.hpp"
#include "kx/ipc/client.hpp"
#include "kx/ipc/layout.hpp"
#include "kx/ipc/market_view.hpp"
#include "kx/ipc/services.hpp"
#include "kx/journal/journal.hpp"
#include "kx/market/candles.hpp"
#include "kx/market/replayer.hpp"
#include "kx/win/clock.hpp"
#include "kx/win/crash.hpp"
#include "kx/win/process.hpp"
#include "kx/win/shared_section.hpp"
#include "kx/win/shutdown.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
using namespace kx;
using namespace kx::gw;
using schema::i64;
using schema::u32;
using schema::u64;
using schema::MsgType;
using schema::Slot;

namespace {

constexpr double kCashPerQuote = 100'000'000.0;
constexpr ULONG_PTR kReplayKey = kUserKeyBase + 1;

struct Options {
    std::string instance{"main"};
    fs::path data;
    fs::path web;
    std::string bind{"127.0.0.1"};
    std::uint16_t port{8080};
    bool quiet{false};
};

struct TokenBucket {
    double tokens{0};
    double rate{0};
    double burst{0};
    u64 last_ns{0};
    TokenBucket() = default;
    TokenBucket(double r, double b) : tokens(b), rate(r), burst(b), last_ns(win::now_ns()) {}
    bool take(double n = 1) {
        const u64 now = win::now_ns();
        tokens = std::min(burst, tokens + rate * static_cast<double>(now - last_ns) / 1e9);
        last_ns = now;
        if (tokens < n) {
            return false;
        }
        tokens -= n;
        return true;
    }
};

struct SymInfo {
    u32 id{0};
    u32 index{0};
    std::string name;
    u32 price_scale{100};
    u32 qty_scale{1};
    double px(i64 ticks) const { return static_cast<double>(ticks) / price_scale; }
    double qty(i64 lots) const { return static_cast<double>(lots) / qty_scale; }
};

struct OrderInfo {
    u64 clid{0};
    u64 order_id{0};
    u32 symbol{0};
    std::string side;
    std::string type;
    std::string tif;
    i64 price{0};
    i64 quantity{0};
    i64 leaves{0};
    i64 filled{0};
    std::string status{"pending"};
    u64 created_ns{0};
};

struct FillInfo {
    u64 seq{0};
    u64 clid{0};
    u32 symbol{0};
    std::string side;
    i64 price{0};
    i64 qty{0};
    bool maker{false};
    u64 time_ns{0};
};

struct WebSession {
    std::string token;
    std::string username;
    u32 session{0};
    u32 account{0};
    i64 cash{0};
    i64 reserved_cash{0};
    i64 fees{0};
    struct Pos {
        i64 qty{0};
        i64 reserved{0};
        i64 cost{0};
        i64 realized{0};
    };
    std::map<u32, Pos> positions;
    std::map<u64, OrderInfo> orders;  // recent, open and closed
    std::deque<FillInfo> fills;
    std::set<ConnId> sockets;
    u64 next_clid{1};
    TokenBucket orders_bucket{50, 100};
    u64 created_ns{0};
};

struct TradeOut {
    u64 id;
    u64 seq;
    u64 time_ns;
    i64 price;
    i64 qty;
    std::string side;
    bool auction;
};

struct ReplayJob {
    ConnId conn{0};
    u64 seq{0};
    std::size_t depth{10};
    std::string result;
    int status{200};
};

class Gateway final : public Handler {
public:
    explicit Gateway(Options o) : o_(std::move(o)), server_(make_server_opts(o_), *this) {
        candles_ = std::make_unique<market::CandleStore>(o_.data / "candles", false);
        replayer_ = std::make_unique<market::JournalReplayer>(o_.data);
        log("listening on http://" + o_.bind + ":" + std::to_string(o_.port) + " (web root " + o_.web.string() + ")");
    }

    ~Gateway() override {
        if (replay_thread_.joinable()) {
            replay_thread_.join();
        }
    }

    int run() {
        auto& stop = win::ShutdownSignal::instance();
        u64 last_slow = 0;
        while (!stop.requested()) {
            server_.poll(4);
            if (!engine_ready()) {
                const u64 now = win::now_ns();
                if (now - last_attach_try_ > 1'000'000'000ULL) {
                    last_attach_try_ = now;
                    attach();
                }
                continue;
            }
            pump_engine();
            pump_trades();
            const u64 now = win::now_ns();
            if (now - last_fast_ > 50'000'000ULL) {
                last_fast_ = now;
                push_books();
            }
            if (now - last_slow > 500'000'000ULL) {
                last_slow = now;
                push_periodic();
            }
            if (!client_.connected()) {
                // Web sessions live on this connection, so a clean restart is the simplest
                // correct recovery: browsers reconnect and log on again.
                log("the engine dropped this connection: exiting (the supervisor restarts us)");
                return 3;
            }
            if (!client_.engine_alive() && now - last_alive_warn_ > 5'000'000'000ULL) {
                last_alive_warn_ = now;
                log("engine not responding (failover or restart in progress)");
            }
        }
        log("stopping");
        client_.close();
        return 0;
    }

private:
    static ServerOptions make_server_opts(const Options& o) {
        ServerOptions s;
        s.bind = o.bind;
        s.port = o.port;
        return s;
    }

    void log(const std::string& s) const {
        if (!o_.quiet) {
            std::printf("[kx-gateway] %s\n", s.c_str());
            std::fflush(stdout);
        }
    }

    // ------------------------------------------------------------------ engine attachment

    bool engine_ready() const { return static_cast<bool>(client_) && view_ != nullptr; }

    void attach() {
        try {
            if (!view_) {
                view_ = std::make_unique<ipc::MarketView>(o_.instance);
            }
            if (!client_) {
                ipc::ConnectOptions co;
                co.instance = o_.instance;
                co.name = "gateway";
                co.kind = schema::ClientKind::Gateway;
                co.in_capacity = 1u << 14;
                co.out_capacity = 1u << 16;
                co.tickets = 400;  // it carries many users: a bigger share of the sequencer
                co.wait_for_engine_ms = 500;
                client_ = ipc::Client::connect(co);
                const auto l = client_.logon("gateway-admin", static_cast<u32>(schema::Privilege::Admin) |
                                                                  static_cast<u32>(schema::Privilege::Trade));
                admin_session_ = l ? l->session_id : 0;
                for (const Slot& s : client_.backlog()) {
                    on_engine_message(s);
                }
                client_.backlog().clear();
                log("attached to engine; admin session " + std::to_string(admin_session_));
            }
            if (!bsec_) {
                bsec_ = win::SharedSection::open(ipc::section_name(o_.instance, "bcast"));
                bcast_ = std::make_unique<ipc::BroadcastReader>(bsec_.data(), o_.instance);
                // Start the tape with the prints still in the ring, not an empty screen.
                bcast_->rewind(~0ULL);
                pump_trades();
                bcast_lost_ = 0;
            }
            refresh_symbols();
        } catch (const std::exception& e) {
            if (!warned_attach_) {
                log(std::string("waiting for the engine: ") + e.what());
                warned_attach_ = true;
            }
            client_ = ipc::Client{};
        }
    }

    template <class T>
    T* open_page(win::SharedSection& sec, const char* what, u64 magic) {
        if (!sec) {
            try {
                sec = win::SharedSection::open(ipc::section_name(o_.instance, what));
            } catch (...) {
                return nullptr;
            }
        }
        T* p = sec.as<T>();
        return p->magic == magic ? p : nullptr;
    }

    void refresh_symbols() {
        if (!view_) {
            return;
        }
        const u32 n = view_->symbol_count();
        if (n == syms_.size()) {
            return;
        }
        syms_.clear();
        for (u32 i = 0; i < n; ++i) {
            const ipc::MdSymbol& m = view_->symbol(i);
            SymInfo s;
            s.id = m.symbol_id;
            s.index = i;
            s.name = std::string(schema::get_str(m.name));
            s.price_scale = m.price_scale;
            s.qty_scale = std::max<u32>(1, m.qty_scale);
            syms_.push_back(s);
        }
    }

    const SymInfo* sym_by_name(const std::string& n) const {
        for (const SymInfo& s : syms_) {
            if (s.name == n) {
                return &s;
            }
        }
        return nullptr;
    }
    const SymInfo* sym_by_id(u32 id) const {
        for (const SymInfo& s : syms_) {
            if (s.id == id) {
                return &s;
            }
        }
        return nullptr;
    }

    // ------------------------------------------------------------------ engine traffic

    void pump_engine() {
        Slot buf[256];
        for (int round = 0; round < 16; ++round) {
            const std::size_t n = client_.receive(buf);
            for (std::size_t i = 0; i < n; ++i) {
                on_engine_message(buf[i]);
            }
            if (n < std::size(buf)) {
                break;
            }
        }
        // Logons that never got an answer.
        const u64 now = win::now_ns();
        for (auto it = pending_logons_.begin(); it != pending_logons_.end();) {
            if (now - it->second.sent_ns > 3'000'000'000ULL) {
                error(it->second.conn, 503, "the engine did not answer the logon (failover in progress?)");
                it = pending_logons_.erase(it);
            } else {
                ++it;
            }
        }
    }

    WebSession* session_by_engine_id(u32 sid) {
        auto it = by_session_.find(sid);
        if (it == by_session_.end()) {
            return nullptr;
        }
        auto st = sessions_.find(it->second);
        return st == sessions_.end() ? nullptr : &st->second;
    }

    void on_engine_message(const Slot& s) {
        switch (s.type()) {
            case MsgType::LogonReply: {
                const auto r = s.get<schema::LogonReply>();
                auto it = pending_logons_.find(r.request_id);
                if (it == pending_logons_.end()) {
                    return;
                }
                PendingLogon p = it->second;
                pending_logons_.erase(it);
                if (r.reject_reason != schema::RejectReason::None || r.session_id == 0) {
                    error(p.conn, 409, std::string("logon rejected: ") + std::string(schema::to_string(r.reject_reason)));
                    return;
                }
                WebSession ws;
                ws.token = random_token(16);
                ws.username = p.username;
                ws.session = r.session_id;
                ws.account = r.account_id;
                ws.created_ns = win::wall_clock_ns();
                by_session_[ws.session] = ws.token;
                const std::string token = ws.token;
                sessions_.emplace(token, std::move(ws));
                // Updates that raced ahead of the reply.
                for (const Slot& early : early_[r.session_id]) {
                    on_engine_message(early);
                }
                early_.erase(r.session_id);
                JsonWriter j;
                j.begin_object().kv("token", token).kv("session", r.session_id).kv("account", r.account_id)
                    .kv("username", p.username).end_object();
                ok(p.conn, j.take());
                return;
            }
            case MsgType::ExecReport:
            case MsgType::AccountUpdate:
            case MsgType::PositionUpdate:
                break;
            default:
                return;
        }
        WebSession* ws = session_by_engine_id(s.header.session_id);
        if (ws == nullptr) {
            if (s.header.session_id != admin_session_ && early_.size() < 64) {
                auto& q = early_[s.header.session_id];
                if (q.size() < 256) {
                    q.push_back(s);
                }
            }
            return;
        }
        JsonWriter j;
        j.begin_object().kv("ch", "orders").key("data").begin_object();
        if (s.type() == MsgType::ExecReport) {
            const auto r = s.get<schema::ExecReport>();
            const SymInfo* sym = sym_by_id(r.symbol_id);
            OrderInfo& o = ws->orders[r.client_order_id];
            o.clid = r.client_order_id;
            o.order_id = r.order_id != 0 ? r.order_id : o.order_id;
            o.symbol = r.symbol_id;
            o.leaves = r.leaves_quantity;
            o.filled = r.cumulative_quantity;
            if (r.price != 0) {
                o.price = r.price;
            }
            switch (r.exec_type) {
                case schema::ExecType::Ack: o.status = "open"; break;
                case schema::ExecType::PartialFill: o.status = "partial"; break;
                case schema::ExecType::Fill: o.status = "filled"; break;
                case schema::ExecType::Canceled: o.status = "canceled"; break;
                case schema::ExecType::Expired: o.status = "expired"; break;
                case schema::ExecType::Reject: o.status = "rejected"; break;
                case schema::ExecType::Amended: o.status = o.filled > 0 ? "partial" : "open"; break;
                default: break;
            }
            if (r.exec_type == schema::ExecType::PartialFill || r.exec_type == schema::ExecType::Fill) {
                FillInfo f;
                f.seq = r.seq;
                f.clid = r.client_order_id;
                f.symbol = r.symbol_id;
                f.side = r.side == schema::Side::Buy ? "buy" : "sell";
                f.price = r.last_price;
                f.qty = r.last_quantity;
                f.maker = r.is_maker != 0;
                f.time_ns = s.header.logical_time_ns;
                ws->fills.push_back(f);
                while (ws->fills.size() > 200) {
                    ws->fills.pop_front();
                }
            }
            trim_orders(*ws);
            j.kv("kind", "exec").kv("type", schema::to_string(r.exec_type)).kv("clientOrderId", r.client_order_id)
                .kv("orderId", r.order_id).kv("seq", r.seq).kv("symbol", sym ? sym->name : std::to_string(r.symbol_id))
                .kv("side", r.side == schema::Side::Buy ? "buy" : "sell")
                .kv("price", sym ? sym->px(r.price) : 0.0).kv("lastPrice", sym ? sym->px(r.last_price) : 0.0)
                .kv("lastQty", sym ? sym->qty(r.last_quantity) : 0.0).kv("leaves", sym ? sym->qty(r.leaves_quantity) : 0.0)
                .kv("cumQty", sym ? sym->qty(r.cumulative_quantity) : 0.0).kv("maker", r.is_maker != 0)
                .kv("reason", schema::to_string(r.reject_reason)).kv("status", o.status);
        } else if (s.type() == MsgType::AccountUpdate) {
            const auto a = s.get<schema::AccountUpdate>();
            ws->cash = a.cash;
            ws->reserved_cash = a.reserved_cash;
            ws->fees = a.fees_paid;
            j.kv("kind", "account").kv("cash", static_cast<double>(a.cash) / kCashPerQuote)
                .kv("reservedCash", static_cast<double>(a.reserved_cash) / kCashPerQuote)
                .kv("fees", static_cast<double>(a.fees_paid) / kCashPerQuote);
        } else {
            const auto p = s.get<schema::PositionUpdate>();
            const SymInfo* sym = sym_by_id(p.symbol_id);
            auto& pos = ws->positions[p.symbol_id];
            pos.qty = p.quantity;
            pos.reserved = p.reserved_quantity;
            pos.cost = p.cost_basis;
            pos.realized = p.realized_pnl;
            j.kv("kind", "position").kv("symbol", sym ? sym->name : std::to_string(p.symbol_id))
                .kv("qty", sym ? sym->qty(p.quantity) : 0.0).kv("reserved", sym ? sym->qty(p.reserved_quantity) : 0.0)
                .kv("realizedPnl", static_cast<double>(p.realized_pnl) / kCashPerQuote);
        }
        j.end_object().end_object();
        const std::string msg = j.take();
        for (ConnId c : std::vector<ConnId>(ws->sockets.begin(), ws->sockets.end())) {
            if (!server_.ws_send(c, msg)) {
                ws->sockets.erase(c);
            }
        }
    }

    static void trim_orders(WebSession& ws) {
        if (ws.orders.size() <= 500) {
            return;
        }
        for (auto it = ws.orders.begin(); it != ws.orders.end() && ws.orders.size() > 400;) {
            const std::string& st = it->second.status;
            if (st == "filled" || st == "canceled" || st == "rejected" || st == "expired") {
                it = ws.orders.erase(it);
            } else {
                ++it;
            }
        }
    }

    void pump_trades() {
        if (!bcast_) {
            return;
        }
        Slot buf[256];
        std::map<u32, std::vector<TradeOut>> fresh;
        for (int round = 0; round < 8; ++round) {
            const auto r = bcast_->poll(buf);
            bcast_lost_ += r.lost;
            for (std::size_t i = 0; i < r.count; ++i) {
                if (buf[i].type() == MsgType::TradePrint) {
                    const auto t = buf[i].get<schema::TradePrint>();
                    TradeOut o{t.trade_id, t.seq, t.logical_time_ns, t.price, t.quantity,
                               t.aggressor_side == schema::Side::Buy ? "buy" : "sell", t.is_auction != 0};
                    auto& ring = trades_[t.symbol_id];
                    ring.push_back(o);
                    while (ring.size() > 500) {
                        ring.pop_front();
                    }
                    fresh[t.symbol_id].push_back(o);
                } else if (buf[i].type() == MsgType::SymbolStatus) {
                    ++symbol_status_events_;
                }
            }
            if (r.count < std::size(buf)) {
                break;
            }
        }
        for (const auto& [sym_id, list] : fresh) {
            const SymInfo* sym = sym_by_id(sym_id);
            if (sym == nullptr) {
                continue;
            }
            const std::string ch = "trades:" + sym->name;
            auto subs = subscribers(ch);
            if (subs.empty()) {
                continue;
            }
            JsonWriter j;
            j.begin_object().kv("ch", ch).key("data").begin_array();
            for (const TradeOut& t : list) {
                trade_json(j, *sym, t);
            }
            j.end_array().end_object();
            const std::string msg = j.take();
            for (ConnId c : subs) {
                server_.ws_send(c, msg);
            }
        }
    }

    static void trade_json(JsonWriter& j, const SymInfo& sym, const TradeOut& t) {
        j.begin_object().kv("id", t.id).kv("seq", t.seq).kv("t", t.time_ns / 1'000'000ULL).kv("price", sym.px(t.price))
            .kv("qty", sym.qty(t.qty)).kv("side", t.side).kv("auction", t.auction).end_object();
    }

    // ------------------------------------------------------------------ subscriptions

    std::vector<ConnId> subscribers(const std::string& ch) const {
        std::vector<ConnId> out;
        for (const auto& [id, subs] : subs_) {
            if (subs.contains(ch)) {
                out.push_back(id);
            }
        }
        return out;
    }

    void push_books() {
        std::map<std::string, std::vector<ConnId>> wanted;
        for (const auto& [id, subs] : subs_) {
            for (const std::string& ch : subs) {
                if (ch.starts_with("book:")) {
                    wanted[ch].push_back(id);
                }
            }
        }
        for (const auto& [ch, conns] : wanted) {
            const SymInfo* sym = sym_by_name(ch.substr(5));
            if (sym == nullptr) {
                continue;
            }
            const u64 v = view_->version(sym->index);
            for (ConnId c : conns) {
                u64& seen = book_seen_[{c, ch}];
                if (seen == v) {
                    continue;  // conflation: nothing changed since this socket's last update
                }
                seen = v;
                server_.ws_send(c, "{\"ch\":\"" + ch + "\",\"data\":" + book_json(*sym, 20) + "}");
            }
        }
    }

    void push_periodic() {
        ++periodic_tick_;
        std::map<std::string, std::vector<ConnId>> wanted;
        for (const auto& [id, subs] : subs_) {
            for (const std::string& ch : subs) {
                if (ch == "status" || ch.starts_with("candles:") || ch.starts_with("ref:") ||
                    ((periodic_tick_ % 2) == 0 && (ch == "processes" || ch == "agents"))) {
                    wanted[ch].push_back(id);
                }
            }
        }
        for (const auto& [ch, conns] : wanted) {
            std::string data;
            if (ch == "status") {
                data = status_json();
            } else if (ch == "processes") {
                data = processes_json();
            } else if (ch == "agents") {
                data = agents_json();
            } else {
                // candles:SYM:RES or ref:SYM:RES
                const bool ref = ch.starts_with("ref:");
                const std::string rest = ch.substr(ref ? 4 : 8);
                const auto colon = rest.rfind(':');
                if (colon == std::string::npos) {
                    continue;
                }
                const std::string symbol = rest.substr(0, colon);
                const u32 res = static_cast<u32>(std::strtoul(rest.c_str() + colon + 1, nullptr, 10));
                data = candles_json(symbol, res, 0, win::wall_clock_ns(), 2, ref);
            }
            const std::string msg = "{\"ch\":\"" + ch + "\",\"data\":" + data + "}";
            for (ConnId c : conns) {
                server_.ws_send(c, msg);
            }
        }
    }

    // ------------------------------------------------------------------ JSON builders

    std::string book_json(const SymInfo& sym, u32 depth) const {
        ipc::MdBook b{};
        view_->read(sym.index, b);
        JsonWriter j;
        j.begin_object().kv("symbol", sym.name).kv("seq", b.seq).kv("t", b.logical_time_ns / 1'000'000ULL)
            .kv("last", sym.px(b.last_price)).kv("reference", sym.px(b.reference)).kv("volume", sym.qty(b.volume))
            .kv("turnover", static_cast<double>(b.turnover) / kCashPerQuote).kv("trades", b.trade_count)
            .kv("model", b.model == 1 ? "batch" : "continuous").kv("halted", b.state == 1)
            .kv("indicativePrice", sym.px(b.indicative_price)).kv("indicativeVolume", sym.qty(b.indicative_volume))
            .kv("nextAuctionMs", b.next_auction_ns == ~u64{0} ? u64{0} : b.next_auction_ns / 1'000'000ULL)
            .kv("haltUntilMs", b.halt_until_ns == ~u64{0} ? u64{0} : b.halt_until_ns / 1'000'000ULL);
        auto side = [&](const char* name, const ipc::MdLevel* lv, u32 n) {
            j.key(name).begin_array();
            for (u32 i = 0; i < n && i < depth; ++i) {
                j.begin_array().value(sym.px(lv[i].price)).value(sym.qty(lv[i].quantity)).value(lv[i].orders).end_array();
            }
            j.end_array();
        };
        side("bids", b.bids, b.bid_count);
        side("asks", b.asks, b.ask_count);
        j.end_object();
        return j.take();
    }

    std::string symbols_json() const {
        JsonWriter j;
        j.begin_array();
        for (const SymInfo& s : syms_) {
            ipc::MdBook b{};
            view_->read(s.index, b);
            j.begin_object().kv("symbol", s.name).kv("id", s.id).kv("priceScale", s.price_scale).kv("qtyScale", s.qty_scale)
                .kv("tick", 1.0 / s.price_scale).kv("lot", 1.0 / s.qty_scale).kv("model", b.model == 1 ? "batch" : "continuous")
                .kv("last", s.px(b.last_price)).kv("reference", s.px(b.reference)).kv("volume", s.qty(b.volume))
                .kv("trades", b.trade_count).kv("halted", b.state == 1).end_object();
        }
        j.end_array();
        return j.take();
    }

    std::string candles_json(const std::string& symbol, u32 res, u64 from_ns, u64 to_ns, std::size_t limit, bool ref) {
        const SymInfo* sym = sym_by_name(symbol);
        const double ps = sym ? sym->price_scale : 100.0;
        const double qs = sym ? sym->qty_scale : 1.0;
        const auto v = candles_->read(ref ? "ref." + symbol : symbol, res, from_ns, to_ns, limit);
        JsonWriter j;
        j.begin_array();
        for (const auto& k : v) {
            j.begin_object().kv("t", k.time_ns / 1'000'000'000ULL).kv("o", static_cast<double>(k.c.open) / ps)
                .kv("h", static_cast<double>(k.c.high) / ps).kv("l", static_cast<double>(k.c.low) / ps)
                .kv("c", static_cast<double>(k.c.close) / ps).kv("v", static_cast<double>(k.c.volume) / qs)
                .kv("n", k.c.trades)
                .kv("vwap", k.c.volume > 0 ? k.c.turnover / static_cast<double>(k.c.volume) / ps : 0.0)
                .end_object();
        }
        j.end_array();
        return j.take();
    }

    std::string status_json() {
        JsonWriter j;
        j.begin_object();
        auto* st = open_page<ipc::StatusSection>(status_sec_, "status", ipc::kStatusMagic);
        ipc::EngineStatus e{};
        if (st != nullptr && st->status.read(e)) {
            j.key("engine").begin_object();
            j.kv("pid", e.pid).kv("role", e.role == 1 ? "primary" : "replica").kv("epoch", e.epoch).kv("seq", e.seq)
                .kv("logicalTimeMs", e.logical_time_ns / 1'000'000ULL).kv("wallTimeMs", e.wall_time_ns / 1'000'000ULL)
                .kv("startedMs", e.started_ns / 1'000'000ULL).kv("msgsTotal", e.msgs_total).kv("msgsPerSec", e.msgs_per_sec)
                .kv("trades", e.trades).kv("orders", e.orders).kv("rejects", e.rejects).kv("cancels", e.cancels)
                .kv("auctions", e.auctions).kv("halts", e.halts).kv("parks", e.parks).kv("wakeups", e.wakeups)
                .kv("doorbells", e.doorbells_rung).kv("ticksInjected", e.ticks_injected)
                .kv("scheduler", std::array<const char*, 4>{"fifo", "drr", "stride", "cancel-first"}[std::min<u64>(e.scheduler_policy, 3)])
                .kv("fairness", static_cast<double>(e.jain_fairness_ppm) / 1e6)
                .kv("durability", std::array<const char*, 3>{"none", "os", "disk"}[std::min<u64>(e.durability_mode, 2)]);
            j.key("journal").begin_object().kv("records", e.journal_records).kv("bytes", e.journal_bytes)
                .kv("commits", e.journal_commits).kv("durableSeq", e.journal_durable_seq)
                .kv("avgGroup", static_cast<double>(e.journal_group_avg_x100) / 100.0).kv("flushP50Ns", e.journal_flush_p50_ns)
                .kv("flushP99Ns", e.journal_flush_p99_ns).kv("flushMaxNs", e.journal_flush_max_ns).kv("gateHeld", e.gate_held).kv("window", e.admission_window).kv("windowStalls", e.window_stalls)
                .end_object();
            j.key("replica").begin_object().kv("state", e.replica_state).kv("seq", e.replica_seq)
                .kv("checkpointSeq", e.checkpoint_seq).end_object();
            j.kv("stateHash", std::to_string(e.state_hash));
            j.key("latency").begin_object().kv("p50", e.lat_p50_ns).kv("p99", e.lat_p99_ns).kv("p999", e.lat_p999_ns)
                .kv("max", e.lat_max_ns).kv("applyP50", e.apply_p50_ns).kv("applyP99", e.apply_p99_ns).key("hist").begin_array();
            for (u64 h : e.lat_hist) {
                j.value(h);
            }
            j.end_array().end_object();
            j.key("memory").begin_object().kv("workingSet", e.working_set_bytes).kv("commit", e.commit_bytes)
                .kv("pageFaults", e.page_faults).kv("cpuUserNs", e.cpu_user_ns).kv("cpuKernelNs", e.cpu_kernel_ns)
                .kv("contextSwitches", e.context_switches).kv("cpu", e.sequencer_cpu).kv("timerWheel", e.timer_wheel_size)
                .end_object();
            j.key("clients").begin_array();
            for (u64 i = 0; i < e.client_count && i < ipc::kMaxClients; ++i) {
                const ipc::ClientStatus& c = e.clients[i];
                j.begin_object().kv("slot", c.slot).kv("gen", c.generation).kv("pid", c.pid)
                    .kv("kind", schema::to_string(static_cast<schema::ClientKind>(c.kind))).kv("name", schema::get_str(c.name))
                    .kv("inDepth", c.in_depth).kv("outDepth", c.out_depth).kv("inHighWater", c.in_high_water)
                    .kv("outFull", c.out_full_events).kv("msgsIn", c.msgs_in).kv("msgsOut", c.msgs_out)
                    .kv("dropped", c.dropped).kv("tickets", c.tickets).kv("sessions", c.sessions).kv("pass", c.pass)
                    .end_object();
            }
            j.end_array();
            j.key("ladders").begin_array();
            for (u64 i = 0; i < e.symbol_count && i < ipc::kMaxSymbols; ++i) {
                const ipc::LadderStatus& l = e.ladders[i];
                const SymInfo* sym = sym_by_id(l.symbol_id);
                j.begin_object().kv("symbol", sym ? sym->name : std::to_string(l.symbol_id)).kv("bits", l.bits)
                    .kv("committedPages", l.committed_pages).kv("totalPages", l.total_pages).kv("liveLevels", l.live_levels)
                    .kv("commits", l.commits).kv("decommits", l.decommits).kv("poolUsed", l.pool_used)
                    .kv("poolHighWater", l.pool_high_water).kv("poolCommitted", l.pool_committed_bytes).end_object();
            }
            j.end_array();
            j.end_object();
        } else {
            j.key("engine").null();
        }
        auto* cs = open_page<ipc::CandleSection>(candle_sec_, "candles", ipc::kCandleStatusMagic);
        ipc::CandleServiceStatus c{};
        if (cs != nullptr && cs->status.read(c)) {
            j.key("candles").begin_object().kv("pid", c.pid).kv("heartbeatMs", c.heartbeat_ns / 1'000'000ULL)
                .kv("trades", c.trades_applied).kv("duplicates", c.duplicates_skipped).kv("lastTradeId", c.last_trade_id)
                .kv("lastSeq", c.last_seq).kv("catchups", c.catchups).kv("catchupRecords", c.catchup_records)
                .kv("gaps", c.gaps).kv("files", c.files).kv("logicalBytes", c.logical_bytes)
                .kv("allocatedBytes", c.allocated_bytes).kv("broadcastLost", c.broadcast_lost).end_object();
        }
        const ServerStats& s = server_.stats();
        j.key("gateway").begin_object().kv("pid", static_cast<u64>(win::current_pid()))
            .kv("connections", static_cast<u64>(server_.connection_count()))
            .kv("websockets", static_cast<u64>(server_.websocket_count())).kv("sessions", static_cast<u64>(sessions_.size()))
            .kv("requests", s.requests).kv("wsIn", s.ws_messages_in).kv("wsOut", s.ws_messages_out).kv("bytesIn", s.bytes_in)
            .kv("bytesOut", s.bytes_out).kv("files", s.files_transmitted).kv("timeouts", s.timeouts)
            .kv("slowConsumers", s.slow_consumers).kv("rateLimited", rate_limited_).kv("completions", s.completions)
            .kv("batches", s.batches).kv("broadcastLost", bcast_lost_).end_object();
        if (bsec_) {
            const auto& h = *bsec_.as<ipc::BroadcastHeader>();
            j.key("broadcast").begin_object().kv("published", h.write_seq.load()).kv("capacity", h.capacity).key("readers").begin_array();
            for (const auto& r : h.readers) {
                if (r.state.load() == 1) {
                    j.begin_object().kv("pid", r.pid).kv("overruns", r.overruns.load()).kv("waiting", r.waiting.load() != 0).end_object();
                }
            }
            j.end_array().end_object();
        }
        j.end_object();
        return j.take();
    }

    std::string processes_json() {
        auto* sup = open_page<ipc::SupervisorSection>(sup_sec_, "supervisor", ipc::kSupervisorMagic);
        if (sup == nullptr) {
            return "{\"supervisor\":null}";
        }
        auto st = std::make_unique<ipc::SupervisorStatus>();
        if (!sup->status.read(*st)) {
            return "{\"supervisor\":null}";
        }
        JsonWriter j;
        j.begin_object().kv("supervisorPid", st->pid).kv("heartbeatMs", st->heartbeat_ns / 1'000'000ULL)
            .kv("alive", win::wall_clock_ns() - st->heartbeat_ns < 3'000'000'000ULL).kv("iocpMessages", st->iocp_messages)
            .kv("dumps", st->dumps).key("processes").begin_array();
        for (u32 i = 0; i < st->proc_count && i < ipc::kMaxProcs; ++i) {
            const ipc::SupProc& p = st->procs[i];
            j.begin_object().kv("name", schema::get_str(p.name)).kv("group", schema::get_str(p.group))
                .kv("role", schema::get_str(p.role)).kv("pid", p.pid)
                .kv("state", ipc::to_string(static_cast<ipc::ProcState>(p.state))).kv("restarts", p.restarts)
                .kv("lastExit", p.last_exit_code).kv("startedMs", p.started_ns / 1'000'000ULL)
                .kv("cpuUserNs", p.cpu_user_ns).kv("cpuKernelNs", p.cpu_kernel_ns).kv("workingSet", p.working_set)
                .kv("privateBytes", p.private_bytes).kv("pageFaults", p.page_faults).kv("handles", p.handles)
                .kv("threads", p.threads).kv("ioRead", p.io_read_bytes).kv("ioWrite", p.io_write_bytes).end_object();
        }
        j.end_array().key("groups").begin_array();
        for (u32 i = 0; i < st->group_count && i < ipc::kMaxGroups; ++i) {
            const ipc::SupGroup& g = st->groups[i];
            j.begin_object().kv("name", schema::get_str(g.name)).kv("memoryLimit", g.memory_limit)
                .kv("cpuRate", g.cpu_rate_percent).kv("active", g.active_processes).kv("total", g.total_processes)
                .kv("terminated", g.terminated_processes).kv("cpuNs", g.cpu_user_ns + g.cpu_kernel_ns)
                .kv("peakProcessMemory", g.peak_process_memory).kv("peakJobMemory", g.peak_job_memory)
                .kv("memoryLimitHits", g.memory_limit_hits).end_object();
        }
        j.end_array().key("events").begin_array();
        const u64 first = st->event_count > ipc::kSupEvents ? st->event_count - ipc::kSupEvents : 0;
        for (u64 i = first; i < st->event_count; ++i) {
            const ipc::SupEvent& e = st->events[i % ipc::kSupEvents];
            j.begin_object().kv("n", i).kv("t", e.wall_ns / 1'000'000ULL).kv("kind", e.kind)
                .kv("text", schema::get_str(e.text)).end_object();
        }
        j.end_array().end_object();
        return j.take();
    }

    std::string agents_json() {
        auto* ag = open_page<ipc::AgentSection>(agents_sec_, "agents", ipc::kAgentsMagic);
        JsonWriter j;
        j.begin_array();
        if (ag != nullptr) {
            const u64 now = win::wall_clock_ns();
            for (const auto& slot : ag->slots) {
                if (slot.owner_pid.load() == 0) {
                    continue;
                }
                ipc::AgentStats a{};
                if (!slot.stats.read(a, 1000) || now - a.heartbeat_ns > 10'000'000'000ULL) {
                    continue;
                }
                j.begin_object().kv("name", schema::get_str(a.name)).kv("strategy", schema::get_str(a.strategy))
                    .kv("pid", a.pid).kv("uptimeMs", (now - a.started_ns) / 1'000'000ULL).kv("sent", a.sent)
                    .kv("fills", a.fills).kv("rejects", a.rejects).kv("open", a.open_orders).kv("throttled", a.throttled)
                    .key("symbols").begin_array();
                for (u64 k = 0; k < a.nsym && k < ipc::kAgentSymbols; ++k) {
                    const ipc::AgentSymStats& s = a.syms[k];
                    const SymInfo* sym = sym_by_id(s.symbol_id);
                    j.begin_object().kv("symbol", sym ? sym->name : std::to_string(s.symbol_id))
                        .kv("position", sym ? sym->qty(s.position) : 0.0).kv("volume", sym ? sym->qty(s.volume) : 0.0)
                        .kv("fills", s.fills).kv("pnl", s.pnl).kv("edgeBps", s.edge_bps).end_object();
                }
                j.end_array().end_object();
            }
        }
        j.end_array();
        return j.take();
    }

    std::string account_json(const WebSession& ws) const {
        JsonWriter j;
        j.begin_object().kv("username", ws.username).kv("session", ws.session).kv("account", ws.account)
            .kv("cash", static_cast<double>(ws.cash) / kCashPerQuote)
            .kv("reservedCash", static_cast<double>(ws.reserved_cash) / kCashPerQuote)
            .kv("fees", static_cast<double>(ws.fees) / kCashPerQuote).key("positions").begin_array();
        for (const auto& [id, p] : ws.positions) {
            const SymInfo* sym = sym_by_id(id);
            j.begin_object().kv("symbol", sym ? sym->name : std::to_string(id)).kv("qty", sym ? sym->qty(p.qty) : 0.0)
                .kv("reserved", sym ? sym->qty(p.reserved) : 0.0)
                .kv("realizedPnl", static_cast<double>(p.realized) / kCashPerQuote).end_object();
        }
        j.end_array().key("orders").begin_array();
        for (auto it = ws.orders.rbegin(); it != ws.orders.rend(); ++it) {
            const OrderInfo& o = it->second;
            const SymInfo* sym = sym_by_id(o.symbol);
            j.begin_object().kv("clientOrderId", o.clid).kv("orderId", o.order_id)
                .kv("symbol", sym ? sym->name : std::to_string(o.symbol)).kv("side", o.side).kv("type", o.type)
                .kv("tif", o.tif).kv("price", sym ? sym->px(o.price) : 0.0).kv("qty", sym ? sym->qty(o.quantity) : 0.0)
                .kv("leaves", sym ? sym->qty(o.leaves) : 0.0).kv("filled", sym ? sym->qty(o.filled) : 0.0)
                .kv("status", o.status).kv("createdMs", o.created_ns / 1'000'000ULL).end_object();
        }
        j.end_array().key("fills").begin_array();
        for (auto it = ws.fills.rbegin(); it != ws.fills.rend(); ++it) {
            const SymInfo* sym = sym_by_id(it->symbol);
            j.begin_object().kv("seq", it->seq).kv("clientOrderId", it->clid)
                .kv("symbol", sym ? sym->name : std::to_string(it->symbol)).kv("side", it->side)
                .kv("price", sym ? sym->px(it->price) : 0.0).kv("qty", sym ? sym->qty(it->qty) : 0.0)
                .kv("maker", it->maker).kv("t", it->time_ns / 1'000'000ULL).end_object();
        }
        j.end_array().end_object();
        return j.take();
    }

    std::string journal_json() const {
        JsonWriter j;
        j.begin_object().key("segments").begin_array();
        std::error_code ec;
        for (const auto& p : journal::list_segments(o_.data)) {
            j.begin_object().kv("name", p.filename().string()).kv("bytes", static_cast<u64>(fs::file_size(p, ec))).end_object();
        }
        j.end_array().key("checkpoints").begin_array();
        for (const auto& e : fs::directory_iterator(o_.data, ec)) {
            const std::string n = e.path().filename().string();
            if (n.starts_with("checkpoint-") && e.path().extension() == ".kxc") {
                j.begin_object().kv("seq", static_cast<u64>(std::strtoull(n.c_str() + 11, nullptr, 10)))
                    .kv("bytes", static_cast<u64>(e.file_size(ec))).end_object();
            }
        }
        j.end_array().end_object();
        return j.take();
    }

    // ------------------------------------------------------------------ HTTP

    void ok(ConnId c, std::string body, int status = 200) {
        HttpResponse r;
        r.status = status;
        r.body = std::move(body);
        r.extra_headers.emplace_back("Cache-Control", "no-store");
        server_.respond(c, r);
    }
    void error(ConnId c, int status, const std::string& msg) {
        JsonWriter j;
        j.begin_object().kv("error", msg).end_object();
        ok(c, j.take(), status);
    }

    void on_request(ConnId c, const HttpRequest& req) override {
        // Per-IP token bucket: protects the event loop from a single noisy client.
        auto& bucket = ip_buckets_.try_emplace(server_.peer(c), 200.0, 400.0).first->second;
        if (!bucket.take()) {
            ++rate_limited_;
            error(c, 429, "rate limited");
            return;
        }
        try {
            route(c, req);
        } catch (const std::exception& e) {
            error(c, 400, e.what());
        }
    }

    void route(ConnId c, const HttpRequest& req) {
        const std::string& p = req.path;
        if (p == "/ws") {
            server_.upgrade_websocket(c, req);
            return;
        }
        if (!p.starts_with("/api/")) {
            serve_static(c, req);
            return;
        }
        if (req.method == "OPTIONS") {
            ok(c, "{}", 204);
            return;
        }
        if (p == "/api/health") {
            JsonWriter j;
            j.begin_object().kv("ok", true).kv("engine", engine_ready() && client_.engine_alive()).end_object();
            ok(c, j.take());
            return;
        }
        if (!engine_ready()) {
            error(c, 503, "engine not available yet");
            return;
        }
        if (req.method == "GET") {
            if (p == "/api/symbols") {
                return ok(c, symbols_json());
            }
            if (p == "/api/book") {
                const SymInfo* sym = sym_by_name(req.q("symbol"));
                if (sym == nullptr) {
                    return error(c, 404, "unknown symbol");
                }
                return ok(c, book_json(*sym, static_cast<u32>(std::clamp(std::stoi(req.q("depth", "20")), 1, 20))));
            }
            if (p == "/api/trades") {
                const SymInfo* sym = sym_by_name(req.q("symbol"));
                if (sym == nullptr) {
                    return error(c, 404, "unknown symbol");
                }
                const std::size_t limit = std::clamp<std::size_t>(std::stoul(req.q("limit", "100")), 1, 500);
                JsonWriter j;
                j.begin_array();
                const auto& ring = trades_[sym->id];
                const std::size_t start = ring.size() > limit ? ring.size() - limit : 0;
                for (std::size_t i = ring.size(); i > start; --i) {
                    trade_json(j, *sym, ring[i - 1]);
                }
                j.end_array();
                return ok(c, j.take());
            }
            if (p == "/api/candles") {
                const u32 res = static_cast<u32>(std::stoul(req.q("res", "60")));
                if (!market::valid_resolution(res)) {
                    return error(c, 400, "res must be one of 1, 60, 300, 900, 3600, 14400, 86400");
                }
                const u64 now = win::wall_clock_ns();
                const u64 to = req.q("to").empty() ? now : std::stoull(req.q("to")) * 1'000'000'000ULL;
                const u64 from = req.q("from").empty() ? 0 : std::stoull(req.q("from")) * 1'000'000'000ULL;
                const std::size_t limit = std::clamp<std::size_t>(std::stoul(req.q("limit", "500")), 1, 5000);
                return ok(c, candles_json(req.q("symbol"), res, from, to, limit, req.q("series") == "ref"));
            }
            if (p == "/api/status") {
                return ok(c, status_json());
            }
            if (p == "/api/processes") {
                return ok(c, processes_json());
            }
            if (p == "/api/agents") {
                return ok(c, agents_json());
            }
            if (p == "/api/journal") {
                return ok(c, journal_json());
            }
            if (p == "/api/account") {
                WebSession* ws = session_for(req.q("token"));
                if (ws == nullptr) {
                    return error(c, 401, "unknown token: POST /api/session first");
                }
                return ok(c, account_json(*ws));
            }
            if (p == "/api/replay") {
                return start_replay(c, req);
            }
            if (p == "/api/logs") {
                return serve_log(c, req);
            }
            return error(c, 404, "no such endpoint");
        }
        if (req.method == "POST") {
            const JsonValue body = req.body.empty() ? parse_json("{}") : parse_json(req.body);
            if (p == "/api/session") {
                return create_session(c, body);
            }
            if (p == "/api/orders") {
                return place_order(c, body);
            }
            if (p == "/api/cancel") {
                return cancel_order(c, body);
            }
            if (p == "/api/control") {
                return control(c, body);
            }
            return error(c, 404, "no such endpoint");
        }
        error(c, 405, "method not allowed");
    }

    void serve_static(ConnId c, const HttpRequest& req) {
        if (req.method != "GET" && req.method != "HEAD") {
            return error(c, 405, "method not allowed");
        }
        // Resolve inside the web root only: no "..", no absolute paths, no drive letters.
        std::string rel = req.path == "/" ? "index.html" : req.path.substr(1);
        if (rel.find("..") != std::string::npos || rel.find(':') != std::string::npos || rel.find('\\') != std::string::npos) {
            return error(c, 400, "bad path");
        }
        fs::path file = o_.web / fs::path(rel);
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) {
            if (fs::path(rel).has_extension()) {
                return error(c, 404, "not found");
            }
            file = o_.web / "index.html";  // single-page app route
            if (!fs::is_regular_file(file, ec)) {
                HttpResponse r;
                r.content_type = "text/html; charset=utf-8";
                r.body = "<!doctype html><title>KernelX</title><body style='font-family:sans-serif;padding:40px'>"
                         "<h1>KernelX gateway</h1><p>The web UI is not built yet: run <code>npm run build</code> in "
                         "<code>web/</code>. The API is live at <a href='/api/status'>/api/status</a>.</p>";
                return server_.respond(c, r);
            }
        }
        const bool immutable = rel.starts_with("assets/");
        std::vector<std::pair<std::string, std::string>> extra;
        extra.emplace_back("Cache-Control", immutable ? "public, max-age=31536000, immutable" : "no-cache");
        server_.send_file(c, file, mime_type(file.extension().string()), extra);
    }

    void serve_log(ConnId c, const HttpRequest& req) {
        const std::string name = req.q("name");
        if (name.empty() || name.size() > 32 ||
            !std::all_of(name.begin(), name.end(), [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '-' || ch == '_'; })) {
            return error(c, 400, "bad log name");
        }
        const std::size_t lines = std::clamp<std::size_t>(std::stoul(req.q("lines", "200")), 1, 2000);
        std::ifstream in(o_.data / "logs" / (name + ".log"), std::ios::binary);
        if (!in) {
            return error(c, 404, "no such log");
        }
        in.seekg(0, std::ios::end);
        const auto size = static_cast<std::streamoff>(in.tellg());
        const std::streamoff take = std::min<std::streamoff>(size, static_cast<std::streamoff>(lines * 200));
        in.seekg(size - take);
        std::string text(static_cast<std::size_t>(take), '\0');
        in.read(text.data(), take);
        std::vector<std::string> out;
        std::size_t start = 0;
        while (start < text.size()) {
            const auto nl = text.find('\n', start);
            out.push_back(text.substr(start, nl == std::string::npos ? std::string::npos : nl - start));
            if (nl == std::string::npos) {
                break;
            }
            start = nl + 1;
        }
        if (take < size && !out.empty()) {
            out.erase(out.begin());  // partial first line
        }
        JsonWriter j;
        j.begin_array();
        const std::size_t first = out.size() > lines ? out.size() - lines : 0;
        for (std::size_t i = first; i < out.size(); ++i) {
            std::string l = out[i];
            if (!l.empty() && l.back() == '\r') {
                l.pop_back();
            }
            j.value(l);
        }
        j.end_array();
        ok(c, j.take());
    }

    // ------------------------------------------------------------------ trading

    WebSession* session_for(const std::string& token) {
        auto it = sessions_.find(token);
        return it == sessions_.end() ? nullptr : &it->second;
    }

    void create_session(ConnId c, const JsonValue& body) {
        std::string user = body.str("username");
        if (user.empty() || user.size() > 16 ||
            !std::all_of(user.begin(), user.end(), [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' || ch == '-'; })) {
            return error(c, 400, "username: 1-16 letters, digits, '-' or '_'");
        }
        if (sessions_.size() >= 1'000) {
            return error(c, 503, "too many sessions");
        }
        schema::Logon l{};
        l.request_id = next_request_++;
        schema::set_str(l.username, "web:" + user);
        l.ring_slot = client_.slot();
        l.privileges = static_cast<u32>(schema::Privilege::Trade);
        l.scheduler_tickets = 100;
        l.cancel_on_disconnect = 1;
        if (!client_.send(l, 0, 100)) {
            return error(c, 503, "engine ring full");
        }
        pending_logons_[l.request_id] = PendingLogon{c, user, win::now_ns()};
    }

    void place_order(ConnId c, const JsonValue& b) {
        WebSession* ws = session_for(b.str("token"));
        if (ws == nullptr) {
            return error(c, 401, "unknown token");
        }
        if (!ws->orders_bucket.take()) {
            ++rate_limited_;
            return error(c, 429, "order rate limit (50/s per session)");
        }
        const SymInfo* sym = sym_by_name(b.str("symbol"));
        if (sym == nullptr) {
            return error(c, 404, "unknown symbol");
        }
        schema::NewOrder o{};
        o.symbol_id = sym->id;
        const std::string side = b.str("side");
        if (side != "buy" && side != "sell") {
            return error(c, 400, "side must be buy or sell");
        }
        o.side = side == "buy" ? schema::Side::Buy : schema::Side::Sell;
        const std::string type = b.str("type", "limit");
        const double qty = b.num("qty", 0);
        const double price = b.num("price", 0);
        o.quantity = static_cast<i64>(std::llround(qty * sym->qty_scale));
        if (o.quantity <= 0) {
            return error(c, 400, "qty must be at least one lot (" + std::to_string(1.0 / sym->qty_scale) + ")");
        }
        if (type == "limit" || type == "stop-limit") {
            o.price = static_cast<i64>(std::llround(price * sym->price_scale));
            if (o.price <= 0) {
                return error(c, 400, "limit orders need a positive price");
            }
        }
        if (type == "stop" || type == "stop-limit") {
            o.stop_price = static_cast<i64>(std::llround(b.num("stopPrice", 0) * sym->price_scale));
            if (o.stop_price <= 0) {
                return error(c, 400, "stop orders need stopPrice");
            }
        }
        o.order_type = type == "market" ? schema::OrderType::Market
                       : type == "stop" ? schema::OrderType::Stop
                       : type == "stop-limit" ? schema::OrderType::StopLimit
                                              : schema::OrderType::Limit;
        const std::string tif = b.str("tif", type == "market" ? "ioc" : "gtc");
        o.time_in_force = tif == "ioc" ? schema::TimeInForce::IOC
                          : tif == "fok" ? schema::TimeInForce::FOK
                          : tif == "day" ? schema::TimeInForce::Day
                                         : schema::TimeInForce::GTC;
        if (b.flag("postOnly")) {
            o.flags = static_cast<std::uint8_t>(schema::OrderFlag::PostOnly);
        }
        const double display = b.num("displayQty", 0);
        if (display > 0) {
            o.display_quantity = static_cast<i64>(std::llround(display * sym->qty_scale));
        }
        o.stp_mode = schema::StpMode::CancelNewest;
        o.client_order_id = ws->next_clid++;
        if (!client_.send(o, ws->session, 100)) {
            return error(c, 503, "engine ring full - back-pressure");
        }
        OrderInfo& info = ws->orders[o.client_order_id];
        info.clid = o.client_order_id;
        info.symbol = sym->id;
        info.side = side;
        info.type = type;
        info.tif = tif;
        info.price = o.price;
        info.quantity = o.quantity;
        info.leaves = o.quantity;
        info.created_ns = win::wall_clock_ns();
        JsonWriter j;
        j.begin_object().kv("clientOrderId", o.client_order_id).kv("status", "sent").end_object();
        ok(c, j.take(), 202);
    }

    void cancel_order(ConnId c, const JsonValue& b) {
        WebSession* ws = session_for(b.str("token"));
        if (ws == nullptr) {
            return error(c, 401, "unknown token");
        }
        if (b.flag("all")) {
            const SymInfo* sym = sym_by_name(b.str("symbol"));
            schema::CancelAll ca{};
            ca.symbol_id = sym ? sym->id : 0;
            client_.send(ca, ws->session, 100);
            return ok(c, "{\"status\":\"sent\"}", 202);
        }
        const auto clid = static_cast<u64>(b.num("clientOrderId", 0));
        auto it = ws->orders.find(clid);
        if (it == ws->orders.end()) {
            return error(c, 404, "unknown clientOrderId");
        }
        schema::CancelOrder co{};
        co.client_order_id = clid;
        co.symbol_id = it->second.symbol;
        if (!client_.send(co, ws->session, 100)) {
            return error(c, 503, "engine ring full");
        }
        ok(c, "{\"status\":\"sent\"}", 202);
    }

    void control(ConnId c, const JsonValue& b) {
        const std::string action = b.str("action");
        const std::string target = b.str("target");
        if (action == "model") {
            const SymInfo* sym = sym_by_name(b.str("symbol"));
            if (sym == nullptr || admin_session_ == 0) {
                return error(c, 400, "unknown symbol or no admin session");
            }
            schema::SetMarketModel m{};
            m.symbol_id = sym->id;
            m.model = b.str("model") == "batch" ? schema::MarketModel::Batch : schema::MarketModel::Continuous;
            m.batch_interval_ns = static_cast<u64>(std::clamp(b.num("intervalMs", 100), 10.0, 10'000.0)) * 1'000'000ULL;
            client_.send(m, admin_session_, 100);
            return ok(c, "{\"status\":\"sent\"}", 202);
        }
        ipc::SupCommandOp op = ipc::SupCommandOp::None;
        if (action == "kill") {
            op = ipc::SupCommandOp::Kill;
        } else if (action == "stop") {
            op = ipc::SupCommandOp::Stop;
        } else if (action == "start") {
            op = ipc::SupCommandOp::Start;
        } else if (action == "restart") {
            op = ipc::SupCommandOp::Restart;
        } else if (action == "kill-group") {
            op = ipc::SupCommandOp::KillGroup;
        } else {
            return error(c, 400, "action must be kill, stop, start, restart, kill-group or model");
        }
        if (target == "gateway" && (op == ipc::SupCommandOp::Kill || op == ipc::SupCommandOp::Stop)) {
            // Allowed, but answer first: we are about to die.
        }
        auto* sup = open_page<ipc::SupervisorSection>(sup_sec_, "supervisor", ipc::kSupervisorMagic);
        if (sup == nullptr) {
            return error(c, 503, "no supervisor is running");
        }
        const int slot = ipc::post_supervisor_command(*sup, op, target);
        if (slot < 0) {
            return error(c, 503, "supervisor mailbox full");
        }
        ok(c, "{\"status\":\"posted\"}", 202);
        // Reclaim the mailbox slot once the supervisor has answered (best effort).
        pending_cmds_.push_back(slot);
        for (auto it = pending_cmds_.begin(); it != pending_cmds_.end();) {
            if (sup->commands[*it].state.load() == 3) {
                sup->commands[*it].state.store(0);
                it = pending_cmds_.erase(it);
            } else {
                ++it;
            }
        }
    }

    // ------------------------------------------------------------------ time travel

    void start_replay(ConnId c, const HttpRequest& req) {
        if (replay_busy_) {
            return error(c, 429, "a replay is already running; try again in a moment");
        }
        if (replay_thread_.joinable()) {
            replay_thread_.join();
        }
        auto job = std::make_unique<ReplayJob>();
        job->conn = c;
        job->seq = req.q("seq").empty() ? ~u64{0} : std::stoull(req.q("seq"));
        job->depth = std::clamp<std::size_t>(std::stoul(req.q("depth", "10")), 1, 50);
        replay_busy_ = true;
        ReplayJob* raw = job.release();
        replay_thread_ = std::thread([this, raw] {
            try {
                raw->result = run_replay(raw->seq, raw->depth);
            } catch (const std::exception& e) {
                JsonWriter j;
                j.begin_object().kv("error", e.what()).end_object();
                raw->result = j.take();
                raw->status = 500;
            }
            // Hand the result back to the event loop thread through the completion port.
            server_.port().post(kReplayKey, 0, reinterpret_cast<OVERLAPPED*>(raw));
        });
    }

    std::string run_replay(u64 seq, std::size_t depth) {
        const win::Stopwatch sw;
        market::JournalReplayer& r = *replayer_;
        u64 from = r.seq();
        if (seq < r.seq() || r.seq() == 0 || seq - r.seq() > 500'000) {
            from = r.reset(seq);  // newest checkpoint at or before seq
        }
        const u64 before = r.records_applied();
        r.run(seq);
        JsonWriter j;
        j.begin_object().kv("seq", r.seq()).kv("requested", seq == ~u64{0} ? u64{0} : seq).kv("fromSeq", from)
            .kv("replayed", r.records_applied() - before).kv("ms", static_cast<double>(sw.elapsed_ns()) / 1e6)
            .kv("stateHash", std::to_string(r.core().state_hash())).kv("logicalTimeMs", r.core().now_ns() / 1'000'000ULL)
            .kv("invariants", r.core().check_invariants().empty());
        const auto& st = r.core().stats();
        j.key("stats").begin_object().kv("messages", st.messages).kv("orders", st.orders_accepted)
            .kv("rejects", st.orders_rejected).kv("trades", st.trades).kv("cancels", st.cancels).kv("auctions", st.auctions)
            .kv("halts", st.halts).kv("stp", st.stp_events).end_object();
        j.key("books").begin_array();
        for (std::size_t i = 0; i < r.core().symbol_count(); ++i) {
            const core::Book* b = r.core().book_by_index(i);
            const core::BookView v = r.core().view(b->cfg.id, depth);
            const double ps = b->cfg.price_scale;
            const double qs = std::max<u32>(1, b->cfg.qty_scale);
            j.begin_object().kv("symbol", b->cfg.name).kv("last", static_cast<double>(v.last_price) / ps)
                .kv("volume", static_cast<double>(v.volume) / qs).kv("trades", v.trade_count)
                .kv("model", v.model == schema::MarketModel::Batch ? "batch" : "continuous")
                .kv("halted", v.state == schema::TradingState::Halted);
            auto side = [&](const char* name, const std::vector<core::DepthLevel>& lv) {
                j.key(name).begin_array();
                for (const auto& l : lv) {
                    j.begin_array().value(static_cast<double>(l.price) / ps).value(static_cast<double>(l.quantity) / qs)
                        .value(l.orders).end_array();
                }
                j.end_array();
            };
            side("bids", v.bids);
            side("asks", v.asks);
            j.end_object();
        }
        j.end_array().end_object();
        return j.take();
    }

    void on_user_completion(ULONG_PTR key, std::uint32_t, OVERLAPPED* ov) override {
        if (key != kReplayKey) {
            return;
        }
        std::unique_ptr<ReplayJob> job(reinterpret_cast<ReplayJob*>(ov));
        replay_busy_ = false;
        if (replay_thread_.joinable()) {
            replay_thread_.join();
        }
        if (server_.alive(job->conn)) {
            ok(job->conn, std::move(job->result), job->status);
        }
    }

    // ------------------------------------------------------------------ WebSocket

    void on_ws_open(ConnId c) override {
        subs_[c];
        server_.ws_send(c, "{\"ch\":\"hello\",\"data\":{\"server\":\"kx-gateway\",\"instance\":\"" + json_escape(o_.instance) + "\"}}");
    }

    void on_ws_message(ConnId c, std::string_view text) override {
        auto& bucket = ws_buckets_.try_emplace(c, 50.0, 100.0).first->second;
        if (!bucket.take()) {
            ++rate_limited_;
            return;
        }
        try {
            const JsonValue m = parse_json(text);
            const std::string op = m.str("op");
            const JsonValue* chans = m.get("channels");
            auto& subs = subs_[c];
            if ((op == "subscribe" || op == "unsubscribe") && chans != nullptr && chans->is_array()) {
                for (const JsonValue& ch : chans->array()) {
                    if (!ch.is_string()) {
                        continue;
                    }
                    const std::string name = std::get<std::string>(ch.v);
                    if (op == "subscribe" && subs.size() < 64 && name.size() < 64) {
                        subs.insert(name);
                        book_seen_.erase({c, name});
                        // Snapshot first, then deltas.
                        if (name.starts_with("trades:")) {
                            if (const SymInfo* sym = sym_by_name(name.substr(7))) {
                                JsonWriter j;
                                j.begin_object().kv("ch", name).kv("snapshot", true).key("data").begin_array();
                                const auto& ring = trades_[sym->id];
                                const std::size_t start = ring.size() > 100 ? ring.size() - 100 : 0;
                                for (std::size_t i = start; i < ring.size(); ++i) {
                                    trade_json(j, *sym, ring[i]);
                                }
                                j.end_array().end_object();
                                server_.ws_send(c, j.take());
                            }
                        }
                    } else if (op == "unsubscribe") {
                        subs.erase(name);
                    }
                }
            } else if (op == "auth") {
                WebSession* ws = session_for(m.str("token"));
                if (ws == nullptr) {
                    server_.ws_send(c, "{\"ch\":\"error\",\"data\":\"unknown token\"}");
                    return;
                }
                ws->sockets.insert(c);
                ws_session_[c] = ws->token;
                server_.ws_send(c, "{\"ch\":\"orders\",\"data\":{\"kind\":\"snapshot\",\"account\":" + account_json(*ws) + "}}");
            } else if (op == "ping") {
                server_.ws_send(c, "{\"ch\":\"pong\"}");
            }
        } catch (const std::exception& e) {
            server_.ws_send(c, "{\"ch\":\"error\",\"data\":\"" + json_escape(e.what()) + "\"}");
        }
    }

    void on_ws_close(ConnId c) override {
        subs_.erase(c);
        ws_buckets_.erase(c);
        for (auto it = book_seen_.begin(); it != book_seen_.end();) {
            it = it->first.first == c ? book_seen_.erase(it) : std::next(it);
        }
        if (auto it = ws_session_.find(c); it != ws_session_.end()) {
            if (WebSession* ws = session_for(it->second)) {
                ws->sockets.erase(c);
            }
            ws_session_.erase(it);
        }
    }

    // ------------------------------------------------------------------ state

    struct PendingLogon {
        ConnId conn;
        std::string username;
        u64 sent_ns;
    };

    Options o_;
    Server server_;
    ipc::Client client_;
    u32 admin_session_{0};
    std::unique_ptr<ipc::MarketView> view_;
    win::SharedSection bsec_;
    std::unique_ptr<ipc::BroadcastReader> bcast_;
    win::SharedSection status_sec_;
    win::SharedSection candle_sec_;
    win::SharedSection sup_sec_;
    win::SharedSection agents_sec_;
    std::unique_ptr<market::CandleStore> candles_;
    std::unique_ptr<market::JournalReplayer> replayer_;
    std::thread replay_thread_;
    std::atomic<bool> replay_busy_{false};
    std::vector<SymInfo> syms_;
    std::unordered_map<std::string, WebSession> sessions_;
    std::unordered_map<u32, std::string> by_session_;
    std::map<u64, PendingLogon> pending_logons_;
    std::unordered_map<u32, std::vector<Slot>> early_;
    std::unordered_map<u32, std::deque<TradeOut>> trades_;
    std::unordered_map<ConnId, std::set<std::string>> subs_;
    std::unordered_map<ConnId, std::string> ws_session_;
    std::map<std::pair<ConnId, std::string>, u64> book_seen_;
    std::unordered_map<std::string, TokenBucket> ip_buckets_;
    std::unordered_map<ConnId, TokenBucket> ws_buckets_;
    std::vector<int> pending_cmds_;
    u64 next_request_{1'000'000};
    u64 last_fast_{0};
    u64 last_attach_try_{0};
    u64 last_alive_warn_{0};
    u64 periodic_tick_{0};
    u64 bcast_lost_{0};
    u64 rate_limited_{0};
    u64 symbol_status_events_{0};
    bool warned_attach_{false};
};

fs::path find_web_root(const fs::path& given) {
    if (!given.empty()) {
        return fs::absolute(given);
    }
    const fs::path exe_dir = fs::path(win::current_executable_path()).parent_path();
    for (const fs::path& cand : {fs::current_path() / "web" / "dist", exe_dir / ".." / ".." / ".." / "web" / "dist",
                                 exe_dir / "web"}) {
        std::error_code ec;
        if (fs::exists(cand / "index.html", ec)) {
            return fs::weakly_canonical(cand, ec);
        }
    }
    return fs::absolute(fs::current_path() / "web" / "dist");
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    bool data_given = false;
    fs::path web;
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
            } else if (a == "--data") {
                o.data = next();
                data_given = true;
            } else if (a == "--port") {
                o.port = static_cast<std::uint16_t>(std::stoul(next()));
            } else if (a == "--bind") {
                o.bind = next();
            } else if (a == "--web") {
                web = next();
            } else if (a == "--quiet") {
                o.quiet = true;
            } else {
                throw std::runtime_error("unknown option " + a);
            }
        }
        if (!data_given) {
            o.data = fs::path("data") / o.instance;
        }
        o.web = find_web_root(web);
        win::ShutdownSignal::instance();
        win::install_crash_handler(o.data / "dumps", "kx-gateway");
        Gateway g(o);
        return g.run();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "kx-gateway: %s\n", e.what());
        return 1;
    }
}
