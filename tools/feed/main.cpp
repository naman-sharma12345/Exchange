// kx-feed - live crypto market data into KernelX over a WinHTTP WebSocket.
//
//   kx-feed [--symbols BTCUSDT,ETHUSDT] [--source auto|binance|binance-us|coinbase]
//           [--mirror-trades] [--volume-scale 0.05] [--mirror-depth N] [--depth-scale 0.05]
//           [--ref-ms 250] [--instance main] [--data data/main] [--quiet]
//
// The feed keeps the reference price of each symbol on the live exchange price (SetReference,
// throttled), so collars, circuit breakers and the market makers anchor to the real market.
// --mirror-trades re-prints every exchange trade between two house accounts (scaled), so KernelX
// candles follow the live tape. --mirror-depth N keeps N house quotes per side resting at the
// exchange's best levels, moved with in-place amends (the engine keeps their identity).
//
// Sources are tried in order (auto): Binance, Binance.US, Coinbase. Each is a combined stream
// over TLS - WinHTTP does the handshake, the upgrade and the framing (the OS's HTTP stack, the same
// one Windows Update uses), and the connection is re-established with backoff if it drops.

#include "json.hpp"
#include "kx/ipc/client.hpp"
#include "kx/ipc/market_view.hpp"
#include "kx/win/clock.hpp"
#include "kx/win/crash.hpp"
#include "kx/win/shutdown.hpp"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
using namespace kx;
using namespace kx::schema;

namespace {

bool g_quiet = false;
void log(const std::string& s) {
    if (!g_quiet) {
        std::printf("[kx-feed] %s\n", s.c_str());
        std::fflush(stdout);
    }
}

std::wstring widen(const std::string& s) {
    return {s.begin(), s.end()};
}

std::string lower(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

struct Source {
    std::string name;
    std::string host;
    INTERNET_PORT port;
    std::string path;
    std::string subscribe;  // first message to send (Coinbase), empty for URL-subscribed streams
};

// Exchange symbol per KernelX symbol (BTCUSDT -> BTC-USD on Coinbase).
std::string coinbase_product(const std::string& sym) {
    std::string base = sym;
    for (const char* q : {"USDT", "USDC", "USD"}) {
        if (base.size() > std::strlen(q) && base.ends_with(q)) {
            base = base.substr(0, base.size() - std::strlen(q));
            break;
        }
    }
    return base + "-USD";
}

Source make_source(const std::string& kind, const std::vector<std::string>& syms, int depth) {
    if (kind == "coinbase") {
        std::string ids;
        for (const auto& s : syms) {
            ids += (ids.empty() ? "\"" : ",\"") + coinbase_product(s) + "\"";
        }
        std::string channels = R"(["matches","ticker")";
        if (depth > 0) {
            channels += R"(,"level2_batch")";
        }
        channels += "]";
        return {"coinbase", "ws-feed.exchange.coinbase.com", 443, "/",
                R"({"type":"subscribe","product_ids":[)" + ids + R"(],"channels":)" + channels + "}"};
    }
    std::string streams;
    for (const auto& s : syms) {
        const std::string l = lower(s);
        streams += (streams.empty() ? "" : "/") + l + "@trade";
        if (depth > 0) {
            streams += "/" + l + "@depth20@100ms";
        }
    }
    if (kind == "binance-us") {
        return {"binance-us", "stream.binance.us", 9443, "/stream?streams=" + streams, ""};
    }
    return {"binance", "stream.binance.com", 9443, "/stream?streams=" + streams, ""};
}

// RAII WinHTTP WebSocket.
class WebSocket {
public:
    ~WebSocket() { close(); }
    bool open(const Source& src, std::string& err) {
        session_ = WinHttpOpen(L"KernelX-feed/0.1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, 0);
        if (session_ == nullptr) {
            err = "WinHttpOpen " + std::to_string(GetLastError());
            return false;
        }
        WinHttpSetTimeouts(session_, 10'000, 10'000, 10'000, 30'000);
        connect_ = WinHttpConnect(session_, widen(src.host).c_str(), src.port, 0);
        if (connect_ == nullptr) {
            err = "WinHttpConnect " + std::to_string(GetLastError());
            return false;
        }
        request_ = WinHttpOpenRequest(connect_, L"GET", widen(src.path).c_str(), nullptr, WINHTTP_NO_REFERER,
                                      WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
        if (request_ == nullptr) {
            err = "WinHttpOpenRequest " + std::to_string(GetLastError());
            return false;
        }
        if (!WinHttpSetOption(request_, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) ||
            !WinHttpSendRequest(request_, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) ||
            !WinHttpReceiveResponse(request_, nullptr)) {
            err = "handshake " + std::to_string(GetLastError());
            return false;
        }
        DWORD status = 0;
        DWORD len = sizeof(status);
        WinHttpQueryHeaders(request_, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &len, WINHTTP_NO_HEADER_INDEX);
        if (status != 101) {
            err = "HTTP " + std::to_string(status) + (status == 451 ? " (region blocked)" : "");
            return false;
        }
        ws_.store(WinHttpWebSocketCompleteUpgrade(request_, 0));
        if (ws_.load() == nullptr) {
            err = "upgrade " + std::to_string(GetLastError());
            return false;
        }
        WinHttpCloseHandle(request_);
        request_ = nullptr;
        return true;
    }
    bool send_text(const std::string& s) {
        HINTERNET ws = ws_.load();
        return ws != nullptr &&
               WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                    const_cast<char*>(s.data()), static_cast<DWORD>(s.size())) == NO_ERROR;
    }
    // Blocks for one whole message (reassembling fragments). False when the socket is gone.
    bool receive(std::string& msg) {
        msg.clear();
        char buf[16384];
        for (;;) {
            HINTERNET ws = ws_.load();
            if (ws == nullptr) {
                return false;
            }
            DWORD got = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE type{};
            if (WinHttpWebSocketReceive(ws, buf, sizeof(buf), &got, &type) != NO_ERROR) {
                return false;
            }
            if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {
                return false;
            }
            msg.append(buf, got);
            if (msg.size() > 4u << 20) {
                return false;
            }
            if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE || type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
                return true;
            }
        }
    }
    // Called from another thread to unblock receive().
    void abort() {
        if (HINTERNET ws = ws_.exchange(nullptr)) {
            WinHttpWebSocketClose(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
            WinHttpCloseHandle(ws);
        }
    }
    void close() {
        abort();
        for (HINTERNET* h : {&request_, &connect_, &session_}) {
            if (*h != nullptr) {
                WinHttpCloseHandle(*h);
                *h = nullptr;
            }
        }
    }

private:
    HINTERNET session_{nullptr};
    HINTERNET connect_{nullptr};
    HINTERNET request_{nullptr};
    std::atomic<HINTERNET> ws_{nullptr};
};

struct Level {
    double price{0};
    double qty{0};
};

struct SymState {
    ipc::MdSymbol md{};
    double last{0};
    u64 last_ref_ns{0};
    i64 last_ref{0};
    u64 trades{0};
    // mirrored depth: clid per (side, level); 0 = no live order
    std::vector<u64> bid_clid, ask_clid;
    std::vector<i64> bid_px, ask_px;
    u64 last_depth_ns{0};
};

class Feed {
public:
    void connect(const std::string& inst) {
        ipc::ConnectOptions co;
        co.instance = inst;
        co.name = "feed";
        co.kind = ClientKind::Replay;
        co.in_capacity = 1u << 14;
        co.tickets = 200;
        co.wait_for_engine_ms = 30'000;
        client_ = ipc::Client::connect(co);
        const u32 priv = static_cast<u32>(Privilege::MarketDataSource) | static_cast<u32>(Privilege::Trade);
        const char* names[3] = {"house-maker", "house-taker", "house-quotes"};
        for (int i = 0; i < 3; ++i) {
            const auto l = client_.logon(names[i], priv, 10'000, true);
            if (!l) {
                throw std::runtime_error("logon failed");
            }
            sessions_[i] = l->session_id;
        }
        view_ = std::make_unique<ipc::MarketView>(inst);
        client_.backlog().clear();
    }
    ipc::MarketView& view() { return *view_; }
    template <class M>
    bool send(const M& m, int session) {
        if (client_.send(m, sessions_[session], 200)) {
            ++sent_;
            return true;
        }
        ++dropped_;
        return false;
    }
    u64 order(u32 sym, Side side, i64 px, i64 qty, TimeInForce tif, int session, u8 flags = 0) {
        NewOrder o{};
        o.symbol_id = sym;
        o.side = side;
        o.price = px;
        o.quantity = qty;
        o.order_type = OrderType::Limit;
        o.time_in_force = tif;
        o.flags = flags;
        o.stp_mode = StpMode::CancelNewest;
        o.client_order_id = next_clid_++;
        return send(o, session) ? o.client_order_id : 0;
    }
    // Drains engine replies; returns client order ids that are no longer live.
    void poll(std::vector<u64>& dead) {
        Slot buf[128];
        std::size_t n = 0;
        while ((n = client_.receive(buf)) > 0) {
            for (std::size_t i = 0; i < n; ++i) {
                if (buf[i].type() != MsgType::ExecReport) {
                    continue;
                }
                const ExecReport r = buf[i].get<ExecReport>();
                const bool gone = r.exec_type == ExecType::Canceled || r.exec_type == ExecType::Expired ||
                                  r.exec_type == ExecType::Fill ||
                                  (r.exec_type == ExecType::Reject &&
                                   (r.reject_reason == RejectReason::UnknownHandle ||
                                    r.reject_reason == RejectReason::PostOnlyWouldCross ||
                                    r.reject_reason == RejectReason::PriceOutsideBand));
                if (gone) {
                    dead.push_back(r.client_order_id);
                }
            }
            if (n < std::size(buf)) {
                break;
            }
        }
    }
    u64 sent() const { return sent_; }
    u64 dropped() const { return dropped_; }
    void close() { client_.close(); }

private:
    ipc::Client client_;
    std::unique_ptr<ipc::MarketView> view_;
    u32 sessions_[3]{};
    u64 next_clid_{win::wall_clock_ns()};  // unique across restarts of the feed
    u64 sent_{0};
    u64 dropped_{0};
};

struct Options {
    std::vector<std::string> symbols{"BTCUSDT", "ETHUSDT"};
    std::string source{"auto"};
    bool mirror_trades{false};
    double volume_scale{0.05};
    int mirror_depth{0};
    double depth_scale{0.05};
    u64 ref_ms{250};
    std::string instance{"main"};
    fs::path data{"data/main"};
};

class Runner {
public:
    Runner(Options o, Feed& feed) : o_(std::move(o)), feed_(feed) {
        for (const auto& s : o_.symbols) {
            std::optional<u32> idx;
            for (int i = 0; i < 100 && !idx; ++i) {
                idx = feed_.view().index_of(s);
                if (!idx) {
                    ::Sleep(50);
                }
            }
            if (!idx) {
                throw std::runtime_error("the engine has no symbol " + s);
            }
            SymState st;
            st.md = feed_.view().symbol(*idx);
            const auto n = static_cast<std::size_t>(o_.mirror_depth);
            st.bid_clid.assign(n, 0);
            st.ask_clid.assign(n, 0);
            st.bid_px.assign(n, 0);
            st.ask_px.assign(n, 0);
            by_name_[s] = st;
            alias_[lower(s)] = s;
            alias_[s] = s;
            alias_[coinbase_product(s)] = s;
        }
    }

    // One message from the exchange.
    void on_message(const std::string& text, const std::string& source) {
        gw::JsonValue v;
        try {
            v = gw::parse_json(text, 8);
        } catch (const std::exception&) {
            ++bad_;
            return;
        }
        if (!v.is_object()) {
            return;
        }
        ++messages_;
        if (source == "coinbase") {
            const std::string type = v.str("type");
            const auto it = alias_.find(v.str("product_id"));
            if (it == alias_.end()) {
                return;
            }
            SymState& s = by_name_[it->second];
            if (type == "match" || type == "last_match") {
                const double px = std::stod(v.str("price", "0"));
                const double qty = std::stod(v.str("size", "0"));
                // Coinbase 'side' is the maker side.
                on_trade(s, px, qty, v.str("side") == "sell");
            } else if (type == "ticker") {
                on_price(s, std::stod(v.str("price", "0")));
            }
            return;
        }
        const gw::JsonValue* data = v.get("data");
        const std::string stream = v.str("stream");
        if (data == nullptr || !data->is_object()) {
            return;
        }
        const auto at = stream.find('@');
        const auto it = alias_.find(stream.substr(0, at));
        if (it == alias_.end()) {
            return;
        }
        SymState& s = by_name_[it->second];
        if (stream.find("@trade") != std::string::npos) {
            const double px = std::stod(data->str("p", "0"));
            const double qty = std::stod(data->str("q", "0"));
            // m = buyer is the maker -> the aggressor sold.
            on_trade(s, px, qty, !data->flag("m"));
        } else if (stream.find("@depth") != std::string::npos) {
            on_depth(s, levels(data->get("bids")), levels(data->get("asks")));
        }
    }

    void on_dead(const std::vector<u64>& dead) {
        for (u64 id : dead) {
            for (auto& [name, s] : by_name_) {
                for (auto* v : {&s.bid_clid, &s.ask_clid}) {
                    for (u64& c : *v) {
                        if (c == id) {
                            c = 0;
                        }
                    }
                }
            }
        }
    }

    void report() const {
        std::ostringstream ss;
        ss << messages_ << " exchange messages, " << feed_.sent() << " sent to engine";
        if (feed_.dropped() > 0) {
            ss << " (" << feed_.dropped() << " dropped on back-pressure)";
        }
        for (const auto& [name, s] : by_name_) {
            ss << " | " << name << " " << s.last << " (" << s.trades << " trades)";
        }
        log(ss.str());
    }

    void withdraw() {
        for (auto& [name, s] : by_name_) {
            CancelAll ca{};
            ca.symbol_id = s.md.symbol_id;
            for (int k = 0; k < 3; ++k) {
                feed_.send(ca, k);
            }
        }
    }

private:
    static std::vector<Level> levels(const gw::JsonValue* arr) {
        std::vector<Level> out;
        if (arr == nullptr || !arr->is_array()) {
            return out;
        }
        for (const auto& lv : arr->array()) {
            if (!lv.is_array() || lv.array().size() < 2 || !lv.array()[0].is_string()) {
                continue;
            }
            out.push_back({std::stod(std::get<std::string>(lv.array()[0].v)), std::stod(std::get<std::string>(lv.array()[1].v))});
        }
        return out;
    }

    void on_price(SymState& s, double px) {
        if (px <= 0) {
            return;
        }
        s.last = px;
        const u64 now = win::now_ns();
        const i64 ref = std::llround(px * s.md.price_scale);
        if (ref != s.last_ref && now - s.last_ref_ns >= o_.ref_ms * 1'000'000ULL) {
            SetReference r{};
            r.symbol_id = s.md.symbol_id;
            r.price = ref;
            if (feed_.send(r, 0)) {
                s.last_ref = ref;
                s.last_ref_ns = now;
            }
        }
    }

    void on_trade(SymState& s, double px, double qty, bool aggressor_buy) {
        ++s.trades;
        on_price(s, px);
        if (!o_.mirror_trades) {
            return;
        }
        const i64 lots = std::llround(qty * o_.volume_scale * s.md.qty_scale);
        if (lots <= 0) {
            return;
        }
        const i64 p = std::llround(px * s.md.price_scale);
        const u32 sym = s.md.symbol_id;
        feed_.order(sym, aggressor_buy ? Side::Sell : Side::Buy, p, lots, TimeInForce::GTC, 0);
        feed_.order(sym, aggressor_buy ? Side::Buy : Side::Sell, p, lots, TimeInForce::IOC, 1);
        // Remove any remainder of the maker leg right away (agents may have had better prices).
        // Mirrored depth quotes live under the same session, so they are re-placed on the next
        // depth update.
        CancelAll ca{};
        ca.symbol_id = sym;
        feed_.send(ca, 0);
    }

    void on_depth(SymState& s, const std::vector<Level>& bids, const std::vector<Level>& asks) {
        if (!bids.empty() && !asks.empty()) {
            on_price(s, (bids.front().price + asks.front().price) / 2);
        }
        if (o_.mirror_depth <= 0) {
            return;
        }
        const u64 now = win::now_ns();
        if (now - s.last_depth_ns < 200'000'000ULL) {
            return;
        }
        s.last_depth_ns = now;
        auto sync = [&](const std::vector<Level>& lv, std::vector<u64>& clid, std::vector<i64>& pxs, Side side) {
            for (std::size_t i = 0; i < clid.size(); ++i) {
                if (i >= lv.size()) {
                    break;
                }
                const i64 px = std::llround(lv[i].price * s.md.price_scale);
                const i64 qty = std::max<i64>(1, std::llround(lv[i].qty * o_.depth_scale * s.md.qty_scale));
                if (clid[i] == 0) {
                    clid[i] = feed_.order(s.md.symbol_id, side, px, qty, TimeInForce::GTC, 2,
                                          static_cast<u8>(OrderFlag::PostOnly));
                    pxs[i] = px;
                } else if (pxs[i] != px) {
                    AmendOrder a{};
                    a.client_order_id = clid[i];
                    a.symbol_id = s.md.symbol_id;
                    a.new_price = px;
                    a.new_quantity = qty;
                    if (feed_.send(a, 2)) {
                        pxs[i] = px;
                    }
                }
            }
        };
        sync(bids, s.bid_clid, s.bid_px, Side::Buy);
        sync(asks, s.ask_clid, s.ask_px, Side::Sell);
    }

    Options o_;
    Feed& feed_;
    std::map<std::string, SymState> by_name_;
    std::unordered_map<std::string, std::string> alias_;
    u64 messages_{0};
    u64 bad_{0};
};

}  // namespace

int main(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                throw std::runtime_error(a + " needs a value");
            }
            return argv[++i];
        };
        try {
            if (a == "--symbols") {
                o.symbols.clear();
                std::stringstream ss(next());
                for (std::string s; std::getline(ss, s, ',');) {
                    if (!s.empty()) {
                        o.symbols.push_back(s);
                    }
                }
            } else if (a == "--source") {
                o.source = next();
            } else if (a == "--mirror-trades") {
                o.mirror_trades = true;
            } else if (a == "--volume-scale") {
                o.volume_scale = std::stod(next());
            } else if (a == "--mirror-depth") {
                o.mirror_depth = std::clamp(std::stoi(next()), 0, 20);
            } else if (a == "--depth-scale") {
                o.depth_scale = std::stod(next());
            } else if (a == "--ref-ms") {
                o.ref_ms = std::stoull(next());
            } else if (a == "--instance") {
                o.instance = next();
            } else if (a == "--data") {
                o.data = next();
            } else if (a == "--quiet") {
                g_quiet = true;
            } else {
                std::fprintf(stderr, "usage: kx-feed [--symbols A,B] [--source auto|binance|binance-us|coinbase] "
                                     "[--mirror-trades] [--volume-scale X] [--mirror-depth N] [--depth-scale X] "
                                     "[--ref-ms N] [--instance NAME] [--data DIR] [--quiet]\n");
                return 1;
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "kx-feed: %s\n", e.what());
            return 1;
        }
    }
    try {
        auto& stop = win::ShutdownSignal::instance();
        win::install_crash_handler(o.data / "dumps", "kx-feed");
        Feed feed;
        feed.connect(o.instance);
        Runner runner(o, feed);
        std::vector<std::string> order = o.source == "auto" ? std::vector<std::string>{"binance", "binance-us", "coinbase"}
                                                            : std::vector<std::string>{o.source};
        WebSocket* current = nullptr;
        std::atomic<WebSocket*> live{nullptr};
        // Shutdown watcher: closing the socket from here unblocks the receive below.
        std::thread watcher([&] {
            while (!stop.wait(200)) {
            }
            if (WebSocket* ws = live.load()) {
                ws->abort();
            }
        });
        u32 backoff_ms = 500;
        std::size_t pick = 0;
        while (!stop.requested()) {
            const std::string kind = order[pick % order.size()];
            const Source src = make_source(kind, o.symbols, o.mirror_depth);
            auto ws = std::make_unique<WebSocket>();
            std::string err;
            log("connecting to " + src.host + ":" + std::to_string(src.port) + " (" + kind + ")");
            if (!ws->open(src, err)) {
                log(kind + " failed: " + err);
                ++pick;
                ::Sleep(pick % order.size() == 0 ? backoff_ms : 100);
                if (pick % order.size() == 0) {
                    backoff_ms = std::min<u32>(backoff_ms * 2, 30'000);
                }
                continue;
            }
            if (!src.subscribe.empty()) {
                ws->send_text(src.subscribe);
            }
            log("streaming from " + kind);
            backoff_ms = 500;
            current = ws.get();
            live.store(current);
            std::string msg;
            std::vector<u64> dead;
            u64 last_report = win::now_ns();
            while (!stop.requested() && ws->receive(msg)) {
                runner.on_message(msg, kind);
                dead.clear();
                feed.poll(dead);
                if (!dead.empty()) {
                    runner.on_dead(dead);
                }
                const u64 now = win::now_ns();
                if (now - last_report > 10'000'000'000ULL) {
                    last_report = now;
                    runner.report();
                }
            }
            live.store(nullptr);
            current = nullptr;
            if (!stop.requested()) {
                log(kind + " stream ended; reconnecting");
                ::Sleep(backoff_ms);
            }
        }
        watcher.join();
        runner.withdraw();
        runner.report();
        feed.close();
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "kx-feed: %s\n", e.what());
        return 1;
    }
}
