// kx-replay - feeds recorded market data into a KernelX instance.
//
//   kx-replay config  --binance DIR --out FILE            engine config seeded at the data's prices
//   kx-replay binance --pair SYMBOL=FILE.csv [--pair ...] [--speed 60] [--volume-scale 0.02]
//                     [--external-clock] [--ref-candles] [--skip-min N] [--minutes N]
//   kx-replay itch-synth --out FILE.itch [--messages 200000] [--stock NQSY] [--price 150] [--seed 7]
//   kx-replay itch-stats --file FILE.itch
//   kx-replay itch    --file FILE.itch --symbol NQSYN [--speed 1] [--external-clock] [--date 2026-12-03]
//   common: [--instance main] [--data data/main] [--quiet]
//
// Binance klines become prints: for each candle a short path open -> low/high -> close is traded
// between two house accounts (MarketDataSource privilege: big inventories, allowed to move the
// reference price), so KernelX's own candles follow the real day. With --external-clock the
// replay also drives the engine's logical clock (Tick messages), and every candle lands on its
// original timestamp. --ref-candles writes Binance's own candles next to ours ("ref.SYMBOL").
//
// ITCH order flow is replayed order by order: adds rest under one house session (client order
// id = ITCH reference), executions arrive as IOC orders from a second session, cancels become
// amends (size down, priority kept), replaces become cancel + new. At the end the KernelX book is
// compared with an independent ITCH reference book.

#include "kx/ipc/client.hpp"
#include "kx/ipc/market_view.hpp"
#include "kx/market/binance.hpp"
#include "kx/market/candles.hpp"
#include "kx/market/itch.hpp"
#include "kx/win/clock.hpp"
#include "kx/win/crash.hpp"
#include "kx/win/shutdown.hpp"
#include "kx/win/timer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
using namespace kx;
using namespace kx::schema;
using market::Kline;

namespace {

struct Args {
    std::string cmd;
    std::multimap<std::string, std::string> opts;
    std::string get(const std::string& k, const std::string& def = "") const {
        auto it = opts.find(k);
        return it == opts.end() ? def : it->second;
    }
    bool has(const std::string& k) const { return opts.contains(k); }
};

bool g_quiet = false;
void log(const std::string& s) {
    if (!g_quiet) {
        std::printf("[kx-replay] %s\n", s.c_str());
        std::fflush(stdout);
    }
}

// Paces the replay: data time advances 'speed' times faster than wall time (0 = flat out).
class Pacer {
public:
    explicit Pacer(double speed) : speed_(speed), timer_(win::HighResTimer::create()) {}
    void wait_until(u64 data_ns) {
        if (speed_ <= 0) {
            return;
        }
        if (data0_ == 0) {
            data0_ = data_ns;
            wall0_ = win::now_ns();
            return;
        }
        const auto target = wall0_ + static_cast<u64>(static_cast<double>(data_ns - std::min(data_ns, data0_)) / speed_);
        const u64 now = win::now_ns();
        if (target > now + 200'000) {
            timer_.arm_after_ns(target - now);
            timer_.wait();
        }
    }

private:
    double speed_;
    win::HighResTimer timer_;
    u64 data0_{0};
    u64 wall0_{0};
};

struct Feed {
    ipc::Client client;
    std::unique_ptr<ipc::MarketView> view;
    u32 sessions[3]{};
    u64 next_clid{1};
    bool external_clock{false};
    u64 last_tick{0};
    u64 sent{0};
    u64 send_fail{0};

    void connect(const std::string& inst) {
        ipc::ConnectOptions co;
        co.instance = inst;
        co.name = "replay";
        co.kind = ClientKind::Replay;
        co.in_capacity = 1u << 15;
        co.tickets = 300;
        co.wait_for_engine_ms = 30'000;
        client = ipc::Client::connect(co);
        const u32 priv = static_cast<u32>(Privilege::MarketDataSource) | static_cast<u32>(Privilege::Trade);
        const char* names[3] = {"house-maker", "house-taker", "house-hidden"};
        for (int i = 0; i < 3; ++i) {
            const auto l = client.logon(names[i], priv, 10'000, true);
            if (!l) {
                throw std::runtime_error("logon failed");
            }
            sessions[i] = l->session_id;
        }
        view = std::make_unique<ipc::MarketView>(inst);
        client.backlog().clear();
    }
    template <class M>
    void send(const M& m, u32 session) {
        // Back-pressure: the ring is full when the sequencer is busy; wait instead of dropping.
        while (!client.send(m, session, 1'000)) {
            ++send_fail;
            if (win::ShutdownSignal::instance().requested()) {
                return;
            }
        }
        ++sent;
        if ((sent & 255) == 0) {
            drain();
        }
    }
    void drain() {
        Slot buf[256];
        while (client.receive(buf) == std::size(buf)) {
        }
    }
    void tick(u64 t_ns) {
        if (external_clock && t_ns > last_tick) {
            Tick t{};
            t.logical_time_ns = t_ns;
            send(t, sessions[0]);
            last_tick = t_ns;
        }
    }
    std::optional<ipc::MdSymbol> symbol(const std::string& name) const {
        for (int i = 0; i < 100; ++i) {
            if (auto idx = view->index_of(name)) {
                return view->symbol(*idx);
            }
            ::Sleep(50);
        }
        return std::nullopt;
    }
    u64 order(u32 sym, Side side, i64 px, i64 qty, TimeInForce tif, u32 session, u64 clid = 0) {
        NewOrder o{};
        o.symbol_id = sym;
        o.side = side;
        o.price = px;
        o.quantity = qty;
        o.order_type = OrderType::Limit;
        o.time_in_force = tif;
        o.stp_mode = StpMode::CancelNewest;
        o.client_order_id = clid != 0 ? clid : next_clid++;
        send(o, session);
        return o.client_order_id;
    }
};

// ----------------------------------------------------------------------------- config

int cmd_config(const Args& a) {
    const fs::path dir = a.get("binance", "data/external/binance");
    const fs::path out = a.get("out", "data/replay.cfg");
    auto first_open = [&](const std::string& sym) -> std::optional<double> {
        std::error_code ec;
        for (const char* iv : {"1s", "1m"}) {
            for (const auto& e : fs::directory_iterator(dir / sym / iv, ec)) {
                if (e.path().extension() == ".csv") {
                    std::ifstream in(e.path());
                    std::string line;
                    while (std::getline(in, line)) {
                        Kline k;
                        if (market::parse_kline_line(line, k)) {
                            return k.open;
                        }
                    }
                }
            }
        }
        return std::nullopt;
    };
    const double btc = first_open("BTCUSDT").value_or(95'000.0);
    const double eth = first_open("ETHUSDT").value_or(3'500.0);
    std::ofstream f(out);
    f << "# generated by kx-replay config from " << dir.string() << "\n"
      << "genesis default_cash=1000000 taker_bps=5 maker_bps=1\n"
      << "symbol id=1 name=BTCUSDT ref=" << std::llround(btc * 100)
      << " price_scale=100 qty_scale=100000 tick_value=10 inventory=100000 bits=22 breaker=2000\n"
      << "symbol id=2 name=ETHUSDT ref=" << std::llround(eth * 100)
      << " price_scale=100 qty_scale=10000 tick_value=100 inventory=100000 bits=22 breaker=2000\n"
      << "symbol id=3 name=KXOS ref=10000 price_scale=100 qty_scale=1 tick_value=1000000 inventory=1000\n"
      << "symbol id=4 name=KXOS.B ref=10000 price_scale=100 qty_scale=1 tick_value=1000000 inventory=1000 model=batch batch_ms=100\n"
      << "symbol id=5 name=NQSYN ref=15000 price_scale=100 qty_scale=1 tick_value=1000000 inventory=100000 breaker=0\n";
    log("wrote " + out.string() + " (BTCUSDT ref " + std::to_string(btc) + ", ETHUSDT ref " + std::to_string(eth) + ")");
    return 0;
}

// ----------------------------------------------------------------------------- binance

struct RefAggregator {
    market::CandleStore* store{nullptr};
    std::string series;
    std::map<u32, std::pair<u64, market::Candle>> cur;  // res -> (bucket start, candle)
    void add(const Kline& k, u32 native_res, i64 o, i64 h, i64 l, i64 c, i64 v) {
        for (u32 res : market::kResolutions) {
            if (res < native_res) {
                continue;
            }
            const u64 step = u64{res} * 1'000'000'000ULL;
            const u64 bucket = k.open_ns / step * step;
            auto& [start, cd] = cur[res];
            if (start != bucket || cd.stamp == 0) {
                start = bucket;
                cd = market::Candle{};
                cd.open = o;
                cd.high = h;
                cd.low = l;
                cd.stamp = 2;
            }
            cd.high = std::max(cd.high, h);
            cd.low = std::min(cd.low, l);
            cd.close = c;
            cd.volume += v;
            cd.turnover += static_cast<double>(c) * static_cast<double>(v);
            cd.trades += static_cast<u32>(std::min<u64>(k.trades, 1'000'000));
            store->put(series, res, bucket, cd);
        }
    }
};

int cmd_binance(const Args& a) {
    struct Source {
        std::string symbol;
        std::vector<Kline> klines;
        std::size_t next{0};
        u32 native_res{60};
        ipc::MdSymbol md{};
        RefAggregator ref;
    };
    std::vector<Source> srcs;
    for (auto [it, end] = a.opts.equal_range("pair"); it != end; ++it) {
        const auto eq = it->second.find('=');
        if (eq == std::string::npos) {
            throw std::runtime_error("--pair SYMBOL=FILE.csv");
        }
        Source s;
        s.symbol = it->second.substr(0, eq);
        s.klines = market::load_klines(it->second.substr(eq + 1));
        if (s.klines.size() >= 2) {
            s.native_res = static_cast<u32>(std::max<u64>(1, (s.klines[1].open_ns - s.klines[0].open_ns) / 1'000'000'000ULL));
        }
        log("loaded " + std::to_string(s.klines.size()) + " " + std::to_string(s.native_res) + "s klines for " + s.symbol);
        srcs.push_back(std::move(s));
    }
    if (srcs.empty()) {
        throw std::runtime_error("give at least one --pair SYMBOL=FILE.csv");
    }
    const double speed = std::stod(a.get("speed", "60"));
    const double vscale = std::stod(a.get("volume-scale", "0.02"));
    const u64 skip_ns = std::stoull(a.get("skip-min", "0")) * 60'000'000'000ULL;
    const u64 span_ns = a.has("minutes") ? std::stoull(a.get("minutes")) * 60'000'000'000ULL : ~u64{0};
    const std::string inst = a.get("instance", "main");
    const fs::path data = a.get("data", (fs::path("data") / inst).string());

    Feed feed;
    feed.external_clock = a.has("external-clock");
    feed.connect(inst);
    std::unique_ptr<market::CandleStore> store;
    if (a.has("ref-candles")) {
        store = std::make_unique<market::CandleStore>(data / "candles", true);
    }
    u64 t0 = ~u64{0};
    for (Source& s : srcs) {
        auto md = feed.symbol(s.symbol);
        if (!md) {
            throw std::runtime_error("the engine has no symbol " + s.symbol);
        }
        s.md = *md;
        if (!s.klines.empty()) {
            t0 = std::min(t0, s.klines.front().open_ns);
        }
        if (store) {
            s.ref.store = store.get();
            s.ref.series = "ref." + s.symbol;
        }
    }
    const u64 start = t0 + skip_ns;
    const u64 stop_at = span_ns == ~u64{0} ? ~u64{0} : start + span_ns;
    for (Source& s : srcs) {
        while (s.next < s.klines.size() && s.klines[s.next].open_ns < start) {
            ++s.next;
        }
        if (s.next < s.klines.size()) {
            SetReference r{};
            r.symbol_id = s.md.symbol_id;
            r.price = std::llround(s.klines[s.next].open * s.md.price_scale);
            feed.send(r, feed.sessions[0]);
        }
    }
    Pacer pacer(speed);
    auto& stop = win::ShutdownSignal::instance();
    u64 klines = 0;
    u64 prints = 0;
    const win::Stopwatch sw;
    u64 last_log = win::now_ns();
    u64 maker_turn = 0;
    while (!stop.requested()) {
        // Next kline across all sources, in time order.
        Source* src = nullptr;
        for (Source& s : srcs) {
            if (s.next < s.klines.size() && (src == nullptr || s.klines[s.next].open_ns < src->klines[src->next].open_ns)) {
                src = &s;
            }
        }
        if (src == nullptr || src->klines[src->next].open_ns >= stop_at) {
            break;
        }
        const Kline& k = src->klines[src->next++];
        const double ps = src->md.price_scale;
        const double qs = src->md.qty_scale;
        const i64 o = std::llround(k.open * ps);
        const i64 h = std::llround(k.high * ps);
        const i64 l = std::llround(k.low * ps);
        const i64 c = std::llround(k.close * ps);
        if (src->ref.store != nullptr) {
            src->ref.add(k, src->native_res, o, h, l, c, std::llround(k.volume * qs));
        }
        const i64 lots = std::llround(k.volume * vscale * qs);
        const bool up = c >= o;
        std::vector<i64> path = up ? std::vector<i64>{o, l, h, c} : std::vector<i64>{o, h, l, c};
        path.erase(std::unique(path.begin(), path.end()), path.end());
        const u64 step = u64{src->native_res} * 1'000'000'000ULL / (path.size() + 1);
        const u32 sym = src->md.symbol_id;
        if (lots > 0) {
            const i64 per = std::max<i64>(1, lots / static_cast<i64>(path.size()));
            i64 prev = o;
            for (std::size_t i = 0; i < path.size(); ++i) {
                const u64 t = k.open_ns + step * i;
                pacer.wait_until(t);
                feed.tick(t);
                const i64 px = path[i];
                const Side aggressor = px > prev || (px == prev && up) ? Side::Buy : Side::Sell;
                prev = px;
                // Alternate who makes and who takes so neither house account drifts.
                const u32 maker = feed.sessions[maker_turn & 1];
                const u32 taker = feed.sessions[(maker_turn + 1) & 1];
                ++maker_turn;
                feed.order(sym, aggressor == Side::Buy ? Side::Sell : Side::Buy, px, per, TimeInForce::GTC, maker);
                feed.order(sym, aggressor, px, per, TimeInForce::IOC, taker);
                ++prints;
            }
            // Whatever the taker did not lift (because agents had better prices) is withdrawn.
            CancelAll ca{};
            ca.symbol_id = sym;
            feed.send(ca, feed.sessions[0]);
            feed.send(ca, feed.sessions[1]);
        } else {
            pacer.wait_until(k.open_ns);
            feed.tick(k.open_ns);
        }
        SetReference r{};
        r.symbol_id = sym;
        r.price = c;
        feed.send(r, feed.sessions[0]);
        ++klines;
        const u64 now = win::now_ns();
        if (now - last_log > 5'000'000'000ULL) {
            last_log = now;
            const auto secs = static_cast<std::time_t>(k.open_ns / 1'000'000'000ULL);
            std::tm tm{};
            gmtime_s(&tm, &secs);
            char when[32];
            std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm);
            log(std::string("at ") + when + " UTC: " + std::to_string(klines) + " klines, " + std::to_string(prints) +
                " prints, " + std::to_string(feed.sent) + " messages (" +
                std::to_string(static_cast<u64>(static_cast<double>(feed.sent) / std::max(1e-9, static_cast<double>(sw.elapsed_ns()) / 1e9))) +
                "/s, ring-full waits " + std::to_string(feed.send_fail) + ")");
        }
    }
    if (store) {
        store->flush();
    }
    feed.drain();
    log("done: " + std::to_string(klines) + " klines, " + std::to_string(prints) + " prints, " +
        std::to_string(feed.sent) + " messages in " + std::to_string(static_cast<u64>(sw.elapsed_ms())) + " ms");
    feed.client.close();
    return 0;
}

// ----------------------------------------------------------------------------- ITCH

int cmd_itch_synth(const Args& a) {
    market::itch::SynthOptions o;
    o.stock = a.get("stock", "NQSY");
    o.messages = std::stoull(a.get("messages", "200000"));
    o.seed = std::stoull(a.get("seed", "7"));
    o.start_price = std::stod(a.get("price", "150"));
    const fs::path out = a.get("out", "data/external/itch/synthetic.itch");
    fs::create_directories(out.parent_path());
    const win::Stopwatch sw;
    const auto r = market::itch::synthesize(out, o);
    log("wrote " + out.string() + ": " + std::to_string(r.messages) + " messages, " + std::to_string(r.bytes / 1024) +
        " KiB in " + std::to_string(static_cast<u64>(sw.elapsed_ms())) + " ms");
    log("  adds " + std::to_string(r.adds) + "  executions " + std::to_string(r.executions) + "  cancels " +
        std::to_string(r.cancels) + "  deletes " + std::to_string(r.deletes) + "  replaces " +
        std::to_string(r.replaces) + "  hidden trades " + std::to_string(r.trades));
    log("  final book " + std::to_string(r.final_bid / 10'000.0) + " / " + std::to_string(r.final_ask / 10'000.0));
    return 0;
}

int cmd_itch_stats(const Args& a) {
    const fs::path file = a.get("file");
    market::itch::Book book;
    market::itch::Handlers h;
    std::string stock;
    u64 exec_shares = 0;
    h.directory = [&](const market::itch::StockDirectory& d) { stock = d.stock; };
    h.add = [&](const market::itch::AddOrder& m) { book.add(m); };
    h.executed = [&](const market::itch::OrderExecuted& m) {
        exec_shares += m.shares;
        book.execute(m.ref, m.shares);
    };
    h.executed_price = [&](const market::itch::OrderExecutedWithPrice& m) {
        exec_shares += m.shares;
        book.execute(m.ref, m.shares);
    };
    h.cancel = [&](const market::itch::OrderCancel& m) { book.cancel(m.ref, m.shares); };
    h.del = [&](const market::itch::OrderDelete& m) { book.del(m.ref); };
    h.replace = [&](const market::itch::OrderReplace& m) { book.replace(m); };
    const win::Stopwatch sw;
    const auto st = market::itch::decode_file(file, h);
    const double secs = std::max(1e-9, static_cast<double>(sw.elapsed_ns()) / 1e9);
    std::printf("%s: %llu messages, %.1f MiB, decoded in %.1f ms (%.1f M msg/s, memory-mapped)\n", file.string().c_str(),
                static_cast<unsigned long long>(st.messages), static_cast<double>(st.bytes) / 1048576.0, secs * 1e3,
                static_cast<double>(st.messages) / secs / 1e6);
    std::printf("stock %s, executed shares %llu, live orders %zu\n", stock.c_str(),
                static_cast<unsigned long long>(exec_shares), book.orders());
    std::printf("by type:");
    for (int t = 'A'; t <= 'z'; ++t) {
        if (st.by_type[t] != 0) {
            std::printf("  %c=%llu", t, static_cast<unsigned long long>(st.by_type[t]));
        }
    }
    std::printf("\n%14s %10s | %-10s %-14s\n", "bid shares", "bid", "ask", "ask shares");
    const auto bids = book.depth('B', 5);
    const auto asks = book.depth('S', 5);
    for (std::size_t i = 0; i < std::max(bids.size(), asks.size()); ++i) {
        std::string b1, b2, a1, a2;
        if (i < bids.size()) {
            b1 = std::to_string(bids[i].second);
            b2 = std::to_string(bids[i].first / 10'000.0).substr(0, 8);
        }
        if (i < asks.size()) {
            a1 = std::to_string(asks[i].first / 10'000.0).substr(0, 8);
            a2 = std::to_string(asks[i].second);
        }
        std::printf("%14s %10s | %-10s %-14s\n", b1.c_str(), b2.c_str(), a1.c_str(), a2.c_str());
    }
    return 0;
}

int cmd_itch(const Args& a) {
    const fs::path file = a.get("file");
    const std::string symbol = a.get("symbol", "NQSYN");
    const std::string inst = a.get("instance", "main");
    const double speed = std::stod(a.get("speed", "1"));
    // Base date for ITCH's nanoseconds-since-midnight timestamps (external clock only).
    u64 base_ns = 0;
    {
        const std::string d = a.get("date", "");
        if (!d.empty()) {
            std::tm tm{};
            tm.tm_year = std::stoi(d.substr(0, 4)) - 1900;
            tm.tm_mon = std::stoi(d.substr(5, 2)) - 1;
            tm.tm_mday = std::stoi(d.substr(8, 2));
            base_ns = static_cast<u64>(_mkgmtime(&tm)) * 1'000'000'000ULL;
        } else {
            base_ns = win::wall_clock_ns() / 86'400'000'000'000ULL * 86'400'000'000'000ULL;
        }
    }
    Feed feed;
    feed.external_clock = a.has("external-clock");
    feed.connect(inst);
    const auto md = feed.symbol(symbol);
    if (!md) {
        throw std::runtime_error("the engine has no symbol " + symbol);
    }
    const u32 sym = md->symbol_id;
    const double scale = static_cast<double>(md->price_scale) / 10'000.0;
    auto px_of = [&](u32 itch_price) { return std::llround(static_cast<double>(itch_price) * scale); };
    market::itch::Book ref;  // independent reference book
    Pacer pacer(speed);
    auto& stop = win::ShutdownSignal::instance();
    u64 n_add = 0, n_exec = 0, n_cancel = 0, n_del = 0, n_repl = 0, n_trade = 0;
    // KernelX client order ids must be unique per session forever, ITCH refs are unique per day.
    auto clid = [](u64 ref_no) { return ref_no; };
    market::itch::Handlers h;
    auto timing = [&](const market::itch::Header& hd) {
        pacer.wait_until(hd.timestamp_ns);
        feed.tick(base_ns + hd.timestamp_ns);
    };
    h.add = [&](const market::itch::AddOrder& m) {
        timing(m.h);
        ref.add(m);
        feed.order(sym, m.side == 'B' ? Side::Buy : Side::Sell, px_of(m.price), m.shares, TimeInForce::GTC,
                   feed.sessions[0], clid(m.ref));
        ++n_add;
    };
    auto exec = [&](const market::itch::Header& hd, u64 r, u32 shares, std::optional<u32> price) {
        timing(hd);
        const market::itch::Book::Order* o = ref.find(r);
        if (o == nullptr) {
            return;
        }
        const char side = o->side;
        const u32 at = price.value_or(o->price);
        ref.execute(r, shares);
        // The (undisplayed) aggressor: an IOC that meets the resting order at its price.
        feed.order(sym, side == 'B' ? Side::Sell : Side::Buy, px_of(at), shares, TimeInForce::IOC, feed.sessions[1]);
        ++n_exec;
    };
    h.executed = [&](const market::itch::OrderExecuted& m) { exec(m.h, m.ref, m.shares, std::nullopt); };
    h.executed_price = [&](const market::itch::OrderExecutedWithPrice& m) { exec(m.h, m.ref, m.shares, m.price); };
    h.cancel = [&](const market::itch::OrderCancel& m) {
        timing(m.h);
        const market::itch::Book::Order* o = ref.find(m.ref);
        if (o == nullptr) {
            return;
        }
        const u32 left = o->shares > m.shares ? o->shares - m.shares : 0;
        ref.cancel(m.ref, m.shares);
        if (left == 0) {
            CancelOrder c{};
            c.client_order_id = clid(m.ref);
            c.symbol_id = sym;
            feed.send(c, feed.sessions[0]);
        } else {
            AmendOrder am{};
            am.client_order_id = clid(m.ref);
            am.symbol_id = sym;
            am.new_price = px_of(o->price);
            am.new_quantity = left;  // size down: keeps time priority, exactly like Nasdaq
            feed.send(am, feed.sessions[0]);
        }
        ++n_cancel;
    };
    h.del = [&](const market::itch::OrderDelete& m) {
        timing(m.h);
        ref.del(m.ref);
        CancelOrder c{};
        c.client_order_id = clid(m.ref);
        c.symbol_id = sym;
        feed.send(c, feed.sessions[0]);
        ++n_del;
    };
    h.replace = [&](const market::itch::OrderReplace& m) {
        timing(m.h);
        const market::itch::Book::Order* o = ref.find(m.old_ref);
        if (o == nullptr) {
            return;
        }
        const char side = o->side;
        ref.replace(m);
        CancelOrder c{};
        c.client_order_id = clid(m.old_ref);
        c.symbol_id = sym;
        feed.send(c, feed.sessions[0]);
        feed.order(sym, side == 'B' ? Side::Buy : Side::Sell, px_of(m.price), m.shares, TimeInForce::GTC,
                   feed.sessions[0], clid(m.new_ref));
        ++n_repl;
    };
    h.trade = [&](const market::itch::Trade& m) {
        // Execution against hidden liquidity: print it between two other house accounts.
        timing(m.h);
        const i64 px = px_of(m.price);
        feed.order(sym, Side::Sell, px, m.shares, TimeInForce::GTC, feed.sessions[2]);
        feed.order(sym, Side::Buy, px, m.shares, TimeInForce::IOC, feed.sessions[1]);
        CancelAll ca{};
        ca.symbol_id = sym;
        feed.send(ca, feed.sessions[2]);
        ++n_trade;
    };
    const win::Stopwatch sw;
    const auto st = market::itch::decode_file(file, h, [&] { return !stop.requested(); });
    feed.drain();
    log("replayed " + std::to_string(st.messages) + " ITCH messages in " + std::to_string(static_cast<u64>(sw.elapsed_ms())) +
        " ms: adds " + std::to_string(n_add) + ", executions " + std::to_string(n_exec) + ", cancels " +
        std::to_string(n_cancel) + ", deletes " + std::to_string(n_del) + ", replaces " + std::to_string(n_repl) +
        ", hidden prints " + std::to_string(n_trade));
    // Fidelity: compare the top of KernelX's book with the reference book.
    ::Sleep(500);
    ipc::MdBook b{};
    const auto idx = feed.view->index_of(symbol);
    feed.view->read(*idx, b);
    const auto rb = ref.depth('B', 5);
    const auto ra = ref.depth('S', 5);
    bool same = true;
    for (std::size_t i = 0; i < std::min<std::size_t>(5, rb.size()); ++i) {
        same = same && i < b.bid_count && b.bids[i].price == px_of(rb[i].first) &&
               static_cast<u64>(b.bids[i].quantity) == rb[i].second;
    }
    for (std::size_t i = 0; i < std::min<std::size_t>(5, ra.size()); ++i) {
        same = same && i < b.ask_count && b.asks[i].price == px_of(ra[i].first) &&
               static_cast<u64>(b.asks[i].quantity) == ra[i].second;
    }
    log(std::string("top-5 book vs independent ITCH reference book: ") +
        (same ? "IDENTICAL" : "differs (other participants trade this symbol too, or the replay was cut short)"));
    feed.client.close();
    return same ? 0 : 4;
}

}  // namespace

int main(int argc, char** argv) {
    Args a;
    if (argc < 2) {
        std::fprintf(stderr, "usage: kx-replay config|binance|itch|itch-synth|itch-stats [options] (see source header)\n");
        return 1;
    }
    a.cmd = argv[1];
    for (int i = 2; i < argc; ++i) {
        std::string k = argv[i];
        if (!k.starts_with("--")) {
            std::fprintf(stderr, "unexpected argument %s\n", k.c_str());
            return 1;
        }
        k = k.substr(2);
        const bool flag = k == "external-clock" || k == "ref-candles" || k == "quiet";
        a.opts.emplace(k, flag || i + 1 >= argc ? "" : argv[++i]);
    }
    g_quiet = a.has("quiet");
    try {
        win::ShutdownSignal::instance();
        if (a.has("data")) {
            win::install_crash_handler(fs::path(a.get("data")) / "dumps", "kx-replay");
        }
        if (a.cmd == "config") {
            return cmd_config(a);
        }
        if (a.cmd == "binance") {
            return cmd_binance(a);
        }
        if (a.cmd == "itch-synth") {
            return cmd_itch_synth(a);
        }
        if (a.cmd == "itch-stats") {
            return cmd_itch_stats(a);
        }
        if (a.cmd == "itch") {
            return cmd_itch(a);
        }
        throw std::runtime_error("unknown command " + a.cmd);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "kx-replay: %s\n", e.what());
        return 1;
    }
}
