// kxctl - KernelX command-line tool.
//
// Inspection:  sysinfo, schema, timer, status, book, ps, events, candles
// Control:     kill / stop / start / restart <process>, kill-group <group>, stop-pid <pid>, order
// Audit:       verify (hash chain + deterministic replay against every checkpoint), replay --to N
// Experiments: bench core, bench ipc, scenario failover

#include "kx/core/exchange.hpp"
#include "kx/ipc/client.hpp"
#include "kx/ipc/layout.hpp"
#include "kx/ipc/market_view.hpp"
#include "kx/ipc/services.hpp"
#include "kx/ipc/spsc_ring.hpp"
#include "kx/journal/journal.hpp"
#include "kx/market/candles.hpp"
#include "kx/market/replayer.hpp"
#include "kx/schema/messages.hpp"
#include "kx/win/clock.hpp"
#include "kx/win/error.hpp"
#include "kx/win/process.hpp"
#include "kx/win/shared_section.hpp"
#include "kx/win/shutdown.hpp"
#include "kx/win/sysinfo.hpp"
#include "kx/win/timer.hpp"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <map>
#include <optional>
#include <random>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace kx;
using schema::i64;
using schema::u32;
using schema::u64;

namespace {

struct Ctx {
    std::string instance{"main"};
    fs::path data;
    std::vector<std::string> args;  // positional, after the command
    std::map<std::string, std::string> opts;
    std::string opt(const std::string& k, const std::string& def = "") const {
        auto it = opts.find(k);
        return it == opts.end() ? def : it->second;
    }
};

void print_usage() {
    std::printf(
        "kxctl " KX_VERSION " - KernelX control tool\n"
        "\n"
        "usage: kxctl <command> [args] [--instance main] [--data data/main]\n"
        "\n"
        "inspect\n"
        "  sysinfo                 CPU, memory and timer facts the engine relies on\n"
        "  schema                  message types, ids and sizes\n"
        "  timer [period_us]       high-resolution timer jitter (default 1000 us)\n"
        "  status                  engine status page: seq, rates, latency, journal, clients\n"
        "  book <SYMBOL>           live depth from the seqlocked market-data page\n"
        "  ps                      supervised processes, job objects and accounting\n"
        "  events                  supervisor event log (starts, crashes, failovers)\n"
        "  candles <SYM> [res] [n] candles from the sparse store (res seconds, default 60)\n"
        "control\n"
        "  kill <name|engine>      TerminateProcess via the supervisor (it restarts it)\n"
        "  stop|start|restart <name>\n"
        "  kill-group <group>      TerminateJobObject: every process of a job at once\n"
        "  stop-pid <pid>          graceful stop of any KernelX process\n"
        "  order <SYM> buy|sell <qty> [price] [--tif gtc|ioc]  send one order as 'kxctl'\n"
        "audit\n"
        "  verify                  hash chain + replay; every checkpoint's state hash re-derived\n"
        "  replay --to SEQ [--depth 5]  rebuild the exchange at SEQ and print books + hash\n"
        "experiments\n"
        "  bench core [--orders N] matching-core throughput and apply latency\n"
        "  bench ipc [--messages N] shared-memory ring throughput, one producer thread\n"
        "  scenario flood [--flooders 4] [--seconds 4] [--schedulers fifo,drr,stride]\n"
        "                          quote-stuffing flood vs one normal trader: its ack latency\n"
        "                          under each intake scheduler (private engines, nothing to start)\n"
        "  scenario failover [--orders N]  kill the primary mid-stream; measure the gap and\n"
        "                          prove every order is acknowledged exactly once\n");
}

std::string human_bytes(u64 b) {
    const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = static_cast<double>(b);
    int u = 0;
    while (v >= 1024.0 && u < 4) {
        v /= 1024.0;
        ++u;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), u == 0 ? "%.0f %s" : "%.1f %s", v, units[u]);
    return buf;
}

std::string human_ns(u64 ns) {
    char buf[32];
    if (ns < 1'000) {
        std::snprintf(buf, sizeof(buf), "%llu ns", static_cast<unsigned long long>(ns));
    } else if (ns < 1'000'000) {
        std::snprintf(buf, sizeof(buf), "%.1f us", static_cast<double>(ns) / 1e3);
    } else if (ns < 1'000'000'000) {
        std::snprintf(buf, sizeof(buf), "%.1f ms", static_cast<double>(ns) / 1e6);
    } else {
        std::snprintf(buf, sizeof(buf), "%.2f s", static_cast<double>(ns) / 1e9);
    }
    return buf;
}

std::string fmt_scaled(i64 v, u32 scale) {
    if (scale <= 1) {
        return std::to_string(v);
    }
    int digits = 0;
    for (u32 s = scale; s > 1; s /= 10) {
        ++digits;
    }
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.*f", digits, static_cast<double>(v) / scale);
    return buf;
}

// ----------------------------------------------------------------------------- M0 commands

int cmd_sysinfo() {
    const win::SystemInfo s = win::query_system_info();
    std::printf("CPU                    %s\n", s.cpu_brand.c_str());
    std::printf("Cores / threads        %u / %u\n", s.physical_cores, s.logical_cpus);
    std::printf("Cache line             %zu B\n", s.l1d_cache_line);
    std::printf("L2 per core / L3       %s / %s\n", human_bytes(s.l2_cache).c_str(), human_bytes(s.l3_cache).c_str());
    std::printf("RAM                    %s\n", human_bytes(s.total_physical_memory).c_str());
    std::printf("Page / alloc granule   %s / %s\n", human_bytes(s.page_size).c_str(),
                human_bytes(s.allocation_granularity).c_str());
    std::printf("Large page minimum     %s\n", human_bytes(s.large_page_minimum).c_str());
    std::printf("QPC frequency          %lld Hz (%.1f ns per tick)\n", static_cast<long long>(s.qpc_frequency),
                1e9 / static_cast<double>(s.qpc_frequency));
    std::printf("High-res waitable timer %s\n", s.high_res_timer ? "yes" : "no");
    std::printf("Windows                %s\n", s.windows_version.c_str());
    return 0;
}

int cmd_schema() {
    using namespace kx::schema;
    std::printf("schema version %u, header %zu B, slot %zu B (max payload %zu B)\n\n", kSchemaVersion,
                sizeof(MessageHeader), kSlotSize, kMaxPayload);
    std::printf("%5s  %-14s %6s\n", "id", "message", "bytes");
    for (const auto& m : kMessages) {
        std::printf("%5u  %-14.*s %6zu\n", static_cast<unsigned>(m.type), static_cast<int>(m.name.size()),
                    m.name.data(), m.size);
    }
    return 0;
}

int cmd_timer(u64 period_us) {
    constexpr int kSamples = 500;
    win::HighResTimer timer = win::HighResTimer::create();
    std::vector<double> late_us;
    late_us.reserve(kSamples);
    for (int i = 0; i < kSamples; ++i) {
        const u64 start = win::now_ns();
        timer.arm_after_ns(period_us * 1000);
        timer.wait();
        const u64 took = win::now_ns() - start;
        late_us.push_back((static_cast<double>(took) - static_cast<double>(period_us) * 1000.0) / 1000.0);
    }
    std::sort(late_us.begin(), late_us.end());
    auto pct = [&](double p) { return late_us[static_cast<std::size_t>(p * static_cast<double>(late_us.size() - 1))]; };
    std::printf("timer: %s, period %llu us, %d samples\n", timer.is_high_resolution() ? "high-resolution" : "standard",
                static_cast<unsigned long long>(period_us), kSamples);
    std::printf("wake-up lateness (us): min %.1f  p50 %.1f  p99 %.1f  max %.1f\n", late_us.front(), pct(0.50),
                pct(0.99), late_us.back());
    return 0;
}

// ----------------------------------------------------------------------------- inspection

int cmd_status(const Ctx& c) {
    win::SharedSection sec = win::SharedSection::open(ipc::section_name(c.instance, "status"));
    ipc::EngineStatus s{};
    if (!sec.as<ipc::StatusSection>()->status.read(s)) {
        throw std::runtime_error("status page busy");
    }
    const char* policies[] = {"fifo", "drr", "stride", "cancel-first"};
    const char* dur[] = {"none", "os", "disk"};
    std::printf("engine pid %llu  role %s  epoch %llu  uptime %s\n", static_cast<unsigned long long>(s.pid),
                s.role == 1 ? "primary" : "replica", static_cast<unsigned long long>(s.epoch),
                human_ns(s.wall_time_ns - s.started_ns).c_str());
    std::printf("seq %llu  msgs %llu  %llu msg/s  trades %llu  orders %llu  rejects %llu  auctions %llu  halts %llu\n",
                static_cast<unsigned long long>(s.seq), static_cast<unsigned long long>(s.msgs_total),
                static_cast<unsigned long long>(s.msgs_per_sec), static_cast<unsigned long long>(s.trades),
                static_cast<unsigned long long>(s.orders), static_cast<unsigned long long>(s.rejects),
                static_cast<unsigned long long>(s.auctions), static_cast<unsigned long long>(s.halts));
    std::printf("latency ingress->release  p50 %s  p99 %s  p99.9 %s  max %s   apply p50 %s p99 %s\n",
                human_ns(s.lat_p50_ns).c_str(), human_ns(s.lat_p99_ns).c_str(), human_ns(s.lat_p999_ns).c_str(),
                human_ns(s.lat_max_ns).c_str(), human_ns(s.apply_p50_ns).c_str(), human_ns(s.apply_p99_ns).c_str());
    std::printf("journal  durability %s  records %llu  %s  commits %llu  avg group %.1f  flush p50 %s p99 %s  durable seq %llu  gate %llu\n",
                dur[std::min<u64>(s.durability_mode, 2)], static_cast<unsigned long long>(s.journal_records),
                human_bytes(s.journal_bytes).c_str(), static_cast<unsigned long long>(s.journal_commits),
                static_cast<double>(s.journal_group_avg_x100) / 100.0, human_ns(s.journal_flush_p50_ns).c_str(),
                human_ns(s.journal_flush_p99_ns).c_str(), static_cast<unsigned long long>(s.journal_durable_seq),
                static_cast<unsigned long long>(s.gate_held));
    std::printf("scheduler %s  Jain fairness %.3f  parks %llu  wakeups %llu  doorbells %llu\n",
                policies[std::min<u64>(s.scheduler_policy, 3)], static_cast<double>(s.jain_fairness_ppm) / 1e6,
                static_cast<unsigned long long>(s.parks), static_cast<unsigned long long>(s.wakeups),
                static_cast<unsigned long long>(s.doorbells_rung));
    std::printf("replica  state %llu  seq %llu   checkpoint %llu   state hash %016llx\n",
                static_cast<unsigned long long>(s.replica_state), static_cast<unsigned long long>(s.replica_seq),
                static_cast<unsigned long long>(s.checkpoint_seq), static_cast<unsigned long long>(s.state_hash));
    std::printf("memory   working set %s  commit %s  page faults %llu  cpu user %s kernel %s  ctx switches %llu\n",
                human_bytes(s.working_set_bytes).c_str(), human_bytes(s.commit_bytes).c_str(),
                static_cast<unsigned long long>(s.page_faults), human_ns(s.cpu_user_ns).c_str(),
                human_ns(s.cpu_kernel_ns).c_str(), static_cast<unsigned long long>(s.context_switches));
    std::printf("\n%-4s %-20s %7s %9s %9s %10s %10s %8s %7s\n", "slot", "client", "pid", "in-depth", "out-depth",
                "msgs-in", "msgs-out", "dropped", "tickets");
    for (u64 i = 0; i < s.client_count && i < ipc::kMaxClients; ++i) {
        const ipc::ClientStatus& cs = s.clients[i];
        std::printf("%-4u %-20.32s %7u %9llu %9llu %10llu %10llu %8llu %7u\n", cs.slot, cs.name, cs.pid,
                    static_cast<unsigned long long>(cs.in_depth), static_cast<unsigned long long>(cs.out_depth),
                    static_cast<unsigned long long>(cs.msgs_in), static_cast<unsigned long long>(cs.msgs_out),
                    static_cast<unsigned long long>(cs.dropped), cs.tickets);
    }
    std::printf("\n%-8s %5s %10s %10s %8s %9s %10s %12s\n", "ladder", "bits", "pages", "of", "levels", "commits",
                "decommits", "pool used");
    for (u64 i = 0; i < s.symbol_count && i < ipc::kMaxSymbols; ++i) {
        const ipc::LadderStatus& l = s.ladders[i];
        std::printf("%-8u %5u %10llu %10llu %8llu %9llu %10llu %12llu\n", l.symbol_id, l.bits,
                    static_cast<unsigned long long>(l.committed_pages), static_cast<unsigned long long>(l.total_pages),
                    static_cast<unsigned long long>(l.live_levels), static_cast<unsigned long long>(l.commits),
                    static_cast<unsigned long long>(l.decommits), static_cast<unsigned long long>(l.pool_used));
    }
    return 0;
}

int cmd_book(const Ctx& c) {
    if (c.args.empty()) {
        throw std::runtime_error("book needs a symbol");
    }
    ipc::MarketView mv(c.instance);
    const auto idx = mv.index_of(c.args[0]);
    if (!idx) {
        throw std::runtime_error("unknown symbol " + c.args[0]);
    }
    const ipc::MdSymbol& sym = mv.symbol(*idx);
    ipc::MdBook b{};
    mv.read(*idx, b);
    std::printf("%s  seq %llu  last %s  ref %s  volume %s  trades %llu  %s%s\n", c.args[0].c_str(),
                static_cast<unsigned long long>(b.seq), fmt_scaled(b.last_price, sym.price_scale).c_str(),
                fmt_scaled(b.reference, sym.price_scale).c_str(), fmt_scaled(b.volume, sym.qty_scale).c_str(),
                static_cast<unsigned long long>(b.trade_count), b.model == 1 ? "batch auction" : "continuous",
                b.state == 1 ? "  HALTED" : "");
    if (b.model == 1 || b.state == 1) {
        std::printf("indicative %s x %s\n", fmt_scaled(b.indicative_price, sym.price_scale).c_str(),
                    fmt_scaled(b.indicative_volume, sym.qty_scale).c_str());
    }
    std::printf("%16s %14s %6s | %-14s %-16s %-6s\n", "bid qty", "bid", "#", "ask", "ask qty", "#");
    for (u32 i = 0; i < std::max(b.bid_count, b.ask_count) && i < 10; ++i) {
        std::string bq, bp, bo, ap, aq, ao;
        if (i < b.bid_count) {
            bq = fmt_scaled(b.bids[i].quantity, sym.qty_scale);
            bp = fmt_scaled(b.bids[i].price, sym.price_scale);
            bo = std::to_string(b.bids[i].orders);
        }
        if (i < b.ask_count) {
            ap = fmt_scaled(b.asks[i].price, sym.price_scale);
            aq = fmt_scaled(b.asks[i].quantity, sym.qty_scale);
            ao = std::to_string(b.asks[i].orders);
        }
        std::printf("%16s %14s %6s | %-14s %-16s %-6s\n", bq.c_str(), bp.c_str(), bo.c_str(), ap.c_str(), aq.c_str(),
                    ao.c_str());
    }
    return 0;
}

ipc::SupervisorSection* open_supervisor(const Ctx& c, win::SharedSection& sec) {
    sec = win::SharedSection::open(ipc::section_name(c.instance, "supervisor"));
    auto* s = sec.as<ipc::SupervisorSection>();
    if (s->magic != ipc::kSupervisorMagic) {
        throw std::runtime_error("supervisor page not initialised");
    }
    return s;
}

int cmd_ps(const Ctx& c) {
    win::SharedSection sec;
    auto* sup = open_supervisor(c, sec);
    auto st = std::make_unique<ipc::SupervisorStatus>();
    sup->status.read(*st);
    std::printf("supervisor pid %llu  job notifications %llu  crash dumps %llu\n\n",
                static_cast<unsigned long long>(st->pid), static_cast<unsigned long long>(st->iocp_messages),
                static_cast<unsigned long long>(st->dumps));
    std::printf("%-12s %-9s %-8s %-9s %7s %4s %10s %10s %8s %6s %4s %10s\n", "process", "group", "role", "state", "pid",
                "rst", "cpu", "wset", "private", "hndls", "thr", "last exit");
    for (u32 i = 0; i < st->proc_count; ++i) {
        const ipc::SupProc& p = st->procs[i];
        char code[16];
        std::snprintf(code, sizeof(code), "0x%X", p.last_exit_code);
        std::printf("%-12.32s %-9.16s %-8.16s %-9s %7u %4u %10s %10s %8s %6llu %4llu %10s\n", p.name, p.group, p.role,
                    std::string(ipc::to_string(static_cast<ipc::ProcState>(p.state))).c_str(), p.pid, p.restarts,
                    human_ns(p.cpu_user_ns + p.cpu_kernel_ns).c_str(), human_bytes(p.working_set).c_str(),
                    human_bytes(p.private_bytes).c_str(), static_cast<unsigned long long>(p.handles),
                    static_cast<unsigned long long>(p.threads), code);
    }
    std::printf("\n%-10s %10s %5s %7s %7s %12s %12s %9s\n", "job", "mem limit", "cpu%", "active", "total", "cpu time",
                "peak proc", "mem hits");
    for (u32 i = 0; i < st->group_count; ++i) {
        const ipc::SupGroup& g = st->groups[i];
        std::printf("%-10.16s %10s %5u %7u %7u %12s %12s %9u\n", g.name,
                    g.memory_limit ? human_bytes(g.memory_limit).c_str() : "-", g.cpu_rate_percent, g.active_processes,
                    g.total_processes, human_ns(g.cpu_user_ns + g.cpu_kernel_ns).c_str(),
                    human_bytes(g.peak_process_memory).c_str(), g.memory_limit_hits);
    }
    return 0;
}

int cmd_events(const Ctx& c) {
    win::SharedSection sec;
    auto* sup = open_supervisor(c, sec);
    auto st = std::make_unique<ipc::SupervisorStatus>();
    sup->status.read(*st);
    const u64 first = st->event_count > ipc::kSupEvents ? st->event_count - ipc::kSupEvents : 0;
    for (u64 i = first; i < st->event_count; ++i) {
        const ipc::SupEvent& e = st->events[i % ipc::kSupEvents];
        const u64 secs = e.wall_ns / 1'000'000'000ULL;
        std::printf("%02llu:%02llu:%02llu  %.112s\n", static_cast<unsigned long long>((secs / 3600) % 24),
                    static_cast<unsigned long long>((secs / 60) % 60), static_cast<unsigned long long>(secs % 60), e.text);
    }
    return 0;
}

int cmd_supervise(const Ctx& c, ipc::SupCommandOp op) {
    if (c.args.empty()) {
        throw std::runtime_error("which process?");
    }
    win::SharedSection sec;
    auto* sup = open_supervisor(c, sec);
    const int slot = ipc::post_supervisor_command(*sup, op, c.args[0]);
    if (slot < 0) {
        throw std::runtime_error("supervisor mailbox full");
    }
    for (int i = 0; i < 100; ++i) {
        if (sup->commands[slot].state.load() == 3) {
            const u32 r = sup->commands[slot].result;
            sup->commands[slot].state.store(0);
            std::printf(r == 0 ? "ok\n" : "failed: unknown target '%s'\n", c.args[0].c_str());
            return r == 0 ? 0 : 1;
        }
        ::Sleep(50);
    }
    std::printf("posted; the supervisor has not answered yet\n");
    return 0;
}

int cmd_candles(const Ctx& c) {
    if (c.args.empty()) {
        throw std::runtime_error("candles needs a symbol");
    }
    const u32 res = c.args.size() > 1 ? static_cast<u32>(std::stoul(c.args[1])) : 60;
    const std::size_t n = c.args.size() > 2 ? std::stoul(c.args[2]) : 20;
    market::CandleStore store(c.data / "candles", false);
    const u64 now = win::wall_clock_ns();
    const auto v = store.read(c.args[0], res, 0, now, n);
    u32 ps = 100;
    u32 qs = 1;
    try {
        ipc::MarketView mv(c.instance);
        const std::string base = c.args[0].starts_with("ref.") ? c.args[0].substr(4) : c.args[0];
        if (auto i = mv.index_of(base)) {
            ps = mv.symbol(*i).price_scale;
            qs = mv.symbol(*i).qty_scale;
        }
    } catch (...) {
    }
    std::printf("%-20s %12s %12s %12s %12s %14s %7s\n", "bucket (UTC)", "open", "high", "low", "close", "volume", "trades");
    for (const auto& k : v) {
        const auto secs = static_cast<std::time_t>(k.time_ns / 1'000'000'000ULL);
        std::tm tm{};
        gmtime_s(&tm, &secs);
        char when[24];
        std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm);
        std::printf("%-20s %12s %12s %12s %12s %14s %7u\n", when,
                    fmt_scaled(k.c.open, ps).c_str(), fmt_scaled(k.c.high, ps).c_str(), fmt_scaled(k.c.low, ps).c_str(),
                    fmt_scaled(k.c.close, ps).c_str(), fmt_scaled(k.c.volume, qs).c_str(), k.c.trades);
    }
    const auto st = store.stats();
    std::printf("\nstore: %llu files, logical %s, allocated on disk %s (sparse)\n",
                static_cast<unsigned long long>(st.files), human_bytes(st.logical_bytes).c_str(),
                human_bytes(st.allocated_bytes).c_str());
    return 0;
}

int cmd_order(const Ctx& c) {
    if (c.args.size() < 3) {
        throw std::runtime_error("order <SYM> buy|sell <qty> [price]");
    }
    ipc::MarketView mv(c.instance);
    const auto idx = mv.index_of(c.args[0]);
    if (!idx) {
        throw std::runtime_error("unknown symbol " + c.args[0]);
    }
    const ipc::MdSymbol& sym = mv.symbol(*idx);
    ipc::ConnectOptions co;
    co.instance = c.instance;
    co.name = "kxctl";
    co.kind = schema::ClientKind::Tool;
    ipc::Client client = ipc::Client::connect(co);
    const auto l = client.logon("kxctl", static_cast<u32>(schema::Privilege::Trade));
    if (!l) {
        throw std::runtime_error("logon failed");
    }
    schema::NewOrder o{};
    o.symbol_id = sym.symbol_id;
    o.side = c.args[1] == "buy" ? schema::Side::Buy : schema::Side::Sell;
    o.quantity = static_cast<i64>(std::llround(std::stod(c.args[2]) * sym.qty_scale));
    if (c.args.size() > 3) {
        o.price = static_cast<i64>(std::llround(std::stod(c.args[3]) * sym.price_scale));
        o.order_type = schema::OrderType::Limit;
    } else {
        o.order_type = schema::OrderType::Market;
    }
    const std::string tif = c.opt("tif", c.args.size() > 3 ? "gtc" : "ioc");
    o.time_in_force = tif == "ioc" ? schema::TimeInForce::IOC : schema::TimeInForce::GTC;
    o.client_order_id = win::now_ns();
    client.send(o, l->session_id);
    const u64 deadline = win::now_ns() + 2'000'000'000ULL;
    schema::Slot buf[64];
    while (win::now_ns() < deadline) {
        const std::size_t n = client.receive(buf);
        for (std::size_t i = 0; i < n; ++i) {
            if (buf[i].type() != schema::MsgType::ExecReport) {
                continue;
            }
            const auto r = buf[i].get<schema::ExecReport>();
            std::printf("seq %llu  %s", static_cast<unsigned long long>(r.seq), std::string(schema::to_string(r.exec_type)).c_str());
            if (r.exec_type == schema::ExecType::Reject) {
                std::printf(" (%s)", std::string(schema::to_string(r.reject_reason)).c_str());
            }
            if (r.last_quantity > 0) {
                std::printf("  %s @ %s", fmt_scaled(r.last_quantity, sym.qty_scale).c_str(),
                            fmt_scaled(r.last_price, sym.price_scale).c_str());
            }
            std::printf("  leaves %s\n", fmt_scaled(r.leaves_quantity, sym.qty_scale).c_str());
        }
        if (n == 0) {
            client.wait(50);
        }
    }
    // Leave the order resting if it is GTC: logoff without cancel-on-disconnect is not offered
    // to tools, so a resting kxctl order is cancelled when kxctl exits.
    client.close();
    return 0;
}

// ----------------------------------------------------------------------------- audit

int cmd_verify(const Ctx& c) {
    const win::Stopwatch sw;
    const auto segs = journal::list_segments(c.data);
    std::printf("journal %s: %zu segment(s)\n", c.data.string().c_str(), segs.size());
    // 1. Chain + CRC of every record.
    const auto res = journal::scan(c.data, 0, [](const journal::JournalRecord&) { return true; });
    std::printf("  records %llu, last seq %llu, chain head %02x%02x%02x%02x...%s\n",
                static_cast<unsigned long long>(res.records), static_cast<unsigned long long>(res.last_seq),
                res.chain[0], res.chain[1], res.chain[2], res.chain[3],
                res.torn_tail ? "  (torn tail ignored: " : "");
    if (res.torn_tail) {
        std::printf("%s)\n", res.stopped_because.c_str());
    }
    // 2. Deterministic replay from genesis, checking every checkpoint's state hash on the way.
    std::vector<std::pair<u64, fs::path>> cps;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(c.data, ec)) {
        const std::string n = e.path().filename().string();
        if (n.starts_with("checkpoint-") && e.path().extension() == ".kxc") {
            cps.emplace_back(std::stoull(n.substr(11, 20)), e.path());
        }
    }
    std::sort(cps.begin(), cps.end());
    market::JournalReplayer r(c.data);
    r.reset(0);
    int bad = 0;
    std::size_t next_cp = 0;
    r.run(~u64{0}, [&](const journal::JournalRecord& rec, const core::Outputs&) {
        while (next_cp < cps.size() && cps[next_cp].first <= rec.seq()) {
            if (cps[next_cp].first == rec.seq()) {
                auto cp = journal::load_latest_checkpoint(c.data, rec.seq());
                if (cp && cp->seq == rec.seq()) {
                    const u64 h = r.core().state_hash();
                    const bool ok = h == cp->state_hash;
                    bad += ok ? 0 : 1;
                    std::printf("  checkpoint %llu: replayed hash %016llx %s checkpoint %016llx\n",
                                static_cast<unsigned long long>(rec.seq()), static_cast<unsigned long long>(h),
                                ok ? "==" : "!=", static_cast<unsigned long long>(cp->state_hash));
                }
            }
            ++next_cp;
        }
        return true;
    });
    const std::string inv = r.core().check_invariants();
    std::printf("  replayed %llu records in %s: state hash %016llx, invariants %s\n",
                static_cast<unsigned long long>(r.records_applied()), human_ns(sw.elapsed_ns()).c_str(),
                static_cast<unsigned long long>(r.core().state_hash()), inv.empty() ? "hold" : inv.c_str());
    const bool ok = bad == 0 && inv.empty();
    std::printf("%s\n", ok ? "VERIFIED" : "FAILED");
    return ok ? 0 : 1;
}

int cmd_replay(const Ctx& c) {
    const u64 to = std::stoull(c.opt("to", "18446744073709551615"));
    const std::size_t depth = std::stoul(c.opt("depth", "5"));
    const win::Stopwatch sw;
    market::JournalReplayer r(c.data);
    const u64 from = r.reset(to);
    r.run(to);
    std::printf("state at seq %llu (from checkpoint %llu, %llu records replayed in %s), hash %016llx\n",
                static_cast<unsigned long long>(r.seq()), static_cast<unsigned long long>(from),
                static_cast<unsigned long long>(r.records_applied()), human_ns(sw.elapsed_ns()).c_str(),
                static_cast<unsigned long long>(r.core().state_hash()));
    for (std::size_t i = 0; i < r.core().symbol_count(); ++i) {
        const core::Book* b = r.core().book_by_index(i);
        const core::BookView v = r.core().view(b->cfg.id, depth);
        std::printf("\n%s  last %s  volume %s  trades %llu\n", b->cfg.name.c_str(),
                    fmt_scaled(v.last_price, b->cfg.price_scale).c_str(), fmt_scaled(v.volume, b->cfg.qty_scale).c_str(),
                    static_cast<unsigned long long>(v.trade_count));
        for (std::size_t k = 0; k < std::max(v.bids.size(), v.asks.size()); ++k) {
            std::string bid = k < v.bids.size() ? fmt_scaled(v.bids[k].quantity, b->cfg.qty_scale) + " @ " +
                                                       fmt_scaled(v.bids[k].price, b->cfg.price_scale)
                                                 : "";
            std::string ask = k < v.asks.size() ? fmt_scaled(v.asks[k].price, b->cfg.price_scale) + " x " +
                                                       fmt_scaled(v.asks[k].quantity, b->cfg.qty_scale)
                                                 : "";
            std::printf("  %28s | %-28s\n", bid.c_str(), ask.c_str());
        }
    }
    return 0;
}

// ----------------------------------------------------------------------------- experiments

int cmd_bench_core(const Ctx& c) {
    using namespace kx::schema;
    const u64 orders = std::stoull(c.opt("orders", "2000000"));
    core::ExchangeCore ex;
    core::Outputs out;
    u64 seq = 0;
    u64 t = 1'000'000'000;
    auto apply = [&](Slot s) {
        s.header.seq = ++seq;
        s.header.logical_time_ns = t;
        out.clear();
        ex.apply(s, out);
    };
    Genesis g{};
    g.default_cash = 1'000'000'000'000'000;
    g.taker_fee_bps = 5;
    g.maker_fee_bps = 1;
    g.max_handles_per_session = 1u << 22;
    apply(make_slot(g));
    AddSymbol a{};
    set_str(a.name, "BENCH");
    a.symbol_id = 1;
    a.reference_price = 100'000;
    a.price_scale = 100;
    a.qty_scale = 1;
    a.tick_value = 1;
    a.max_order_quantity = 1'000'000;
    a.default_inventory = 1'000'000'000'000;
    a.ladder_bits = 20;
    a.max_orders = 1u << 22;
    a.collar_bps = 5'000;
    a.breaker_bps = 0;
    apply(make_slot(a));
    std::vector<u32> sessions;
    for (u32 i = 0; i < 8; ++i) {
        Logon l{};
        set_str(l.username, "b" + std::to_string(i));
        l.privileges = static_cast<u32>(Privilege::Trade);
        l.ring_slot = i;
        l.request_id = i + 1;
        apply(make_slot(l));
        for (const Slot& o : out.msgs) {
            if (o.type() == MsgType::LogonReply) {
                sessions.push_back(o.get<LogonReply>().session_id);
            }
        }
    }
    std::mt19937_64 rng(42);
    std::vector<Slot> msgs;
    msgs.reserve(orders);
    std::vector<std::vector<u64>> live(sessions.size());
    for (u64 i = 0; i < orders; ++i) {
        const std::size_t si = rng() % sessions.size();
        const u64 r = rng() % 100;
        if (r < 30 && !live[si].empty()) {
            const std::size_t k = rng() % live[si].size();
            CancelOrder cx{};
            cx.client_order_id = live[si][k];
            cx.symbol_id = 1;
            live[si][k] = live[si].back();
            live[si].pop_back();
            msgs.push_back(make_slot(cx, sessions[si]));
            continue;
        }
        NewOrder o{};
        o.symbol_id = 1;
        o.side = rng() & 1 ? Side::Buy : Side::Sell;
        const i64 off = static_cast<i64>(rng() % 200) - (r < 45 ? 20 : 0);
        o.price = o.side == Side::Buy ? 100'000 - off : 100'000 + off;
        o.quantity = 1 + static_cast<i64>(rng() % 50);
        o.order_type = OrderType::Limit;
        o.time_in_force = TimeInForce::GTC;
        o.client_order_id = i + 1;
        live[si].push_back(i + 1);
        if (live[si].size() > 5'000) {
            live[si].erase(live[si].begin());
        }
        msgs.push_back(make_slot(o, sessions[si]));
    }
    std::vector<u32> lat;
    lat.reserve(msgs.size());
    const win::Stopwatch sw;
    for (Slot& s : msgs) {
        const u64 t0 = win::now_ns();
        apply(s);
        lat.push_back(static_cast<u32>(std::min<u64>(win::now_ns() - t0, 0xFFFFFFFFu)));
        t += 1'000;
    }
    const double secs = static_cast<double>(sw.elapsed_ns()) / 1e9;
    std::sort(lat.begin(), lat.end());
    auto pct = [&](double p) { return static_cast<u64>(lat[static_cast<std::size_t>(p * static_cast<double>(lat.size() - 1))]); };
    const auto& st = ex.stats();
    std::printf("matching core: %llu messages in %.2f s = %.2f M msg/s (single thread, incl. timing overhead)\n",
                static_cast<unsigned long long>(msgs.size()), secs, static_cast<double>(msgs.size()) / secs / 1e6);
    std::printf("  orders %llu  trades %llu  cancels %llu  rejects %llu\n",
                static_cast<unsigned long long>(st.orders_accepted), static_cast<unsigned long long>(st.trades),
                static_cast<unsigned long long>(st.cancels), static_cast<unsigned long long>(st.orders_rejected));
    std::printf("  apply latency  p50 %s  p99 %s  p99.9 %s  max %s\n", human_ns(pct(0.5)).c_str(),
                human_ns(pct(0.99)).c_str(), human_ns(pct(0.999)).c_str(), human_ns(lat.back()).c_str());
    std::printf("  state hash %016llx, invariants %s\n", static_cast<unsigned long long>(ex.state_hash()),
                ex.check_invariants().empty() ? "hold" : "VIOLATED");
    return 0;
}

int cmd_bench_ipc(const Ctx& c) {
    const u64 n = std::stoull(c.opt("messages", "20000000"));
    const u32 cap = 1u << 14;
    std::vector<std::byte> mem(ipc::SpscRing::bytes_for(cap) + 64);
    void* base = reinterpret_cast<void*>((reinterpret_cast<std::uintptr_t>(mem.data()) + 63) & ~std::uintptr_t{63});
    ipc::SpscRing producer(base, cap, true);
    ipc::SpscRing consumer(base, cap, false);
    const win::Stopwatch sw;
    std::thread th([&] {
        schema::Slot s{};
        for (u64 i = 0; i < n; ++i) {
            s.header.seq = i;
            while (!producer.try_push(s)) {
                _mm_pause();
            }
        }
    });
    u64 got = 0;
    u64 sum = 0;
    schema::Slot buf[256];
    while (got < n) {
        const std::size_t k = consumer.try_pop(buf);
        for (std::size_t i = 0; i < k; ++i) {
            sum += buf[i].header.seq;
        }
        got += k;
        if (k == 0) {
            _mm_pause();
        }
    }
    th.join();
    const double secs = static_cast<double>(sw.elapsed_ns()) / 1e9;
    std::printf("SPSC ring (128 B slots, %u capacity): %llu messages in %.2f s = %.1f M msg/s, %.2f GB/s%s\n", cap,
                static_cast<unsigned long long>(n), secs, static_cast<double>(n) / secs / 1e6,
                static_cast<double>(n) * 128.0 / secs / 1e9, sum == n * (n - 1) / 2 ? "" : "  CHECKSUM MISMATCH");
    return 0;
}

int cmd_scenario_failover(const Ctx& c) {
    using namespace kx::schema;
    const u64 orders = std::stoull(c.opt("orders", "2000"));
    win::SharedSection sec;
    auto* sup = open_supervisor(c, sec);
    ipc::MarketView mv(c.instance);
    const auto idx = mv.index_of(c.opt("symbol", "KXOS"));
    if (!idx) {
        throw std::runtime_error("unknown symbol");
    }
    const u32 sym = mv.symbol(*idx).symbol_id;
    ipc::ConnectOptions co;
    co.instance = c.instance;
    co.name = "scenario";
    co.kind = ClientKind::Tool;
    ipc::Client client = ipc::Client::connect(co);
    const auto l = client.logon("scenario", static_cast<u32>(Privilege::Trade));
    if (!l) {
        throw std::runtime_error("logon failed");
    }
    const u32 old_pid = client.registry().engine_pid.load();
    std::map<u64, int> acks;
    std::map<u64, u64> sent_at;
    u64 max_gap = 0;
    u64 last_ack = win::now_ns();
    u64 kill_at = 0;
    auto drain = [&] {
        Slot buf[256];
        const std::size_t n = client.receive(buf);
        for (std::size_t i = 0; i < n; ++i) {
            if (buf[i].type() == MsgType::ExecReport && buf[i].get<ExecReport>().exec_type == ExecType::Ack) {
                const u64 id = buf[i].get<ExecReport>().client_order_id;
                ++acks[id];
                const u64 now = win::now_ns();
                max_gap = std::max(max_gap, now - last_ack);
                last_ack = now;
            }
        }
        return n;
    };
    std::printf("streaming %llu orders; killing primary pid %u halfway...\n", static_cast<unsigned long long>(orders), old_pid);
    for (u64 i = 1; i <= orders; ++i) {
        NewOrder o{};
        o.symbol_id = sym;
        o.side = Side::Buy;
        o.price = 1 + static_cast<i64>(i % 50);  // far below the market: rests, never trades
        o.quantity = 1;
        o.order_type = OrderType::Limit;
        o.time_in_force = TimeInForce::GTC;
        o.client_order_id = i;
        sent_at[i] = win::now_ns();
        client.send(o, l->session_id, 30'000);
        if (i == orders / 2) {
            kill_at = win::now_ns();
            ipc::post_supervisor_command(*sup, ipc::SupCommandOp::Kill, "engine");
        }
        drain();
        ::Sleep(1);  // ~1 order per ms: the kill lands mid-stream, not after it
    }
    const u64 deadline = win::now_ns() + 30'000'000'000ULL;
    while (acks.size() < orders && win::now_ns() < deadline) {
        if (drain() == 0) {
            client.wait(20);
        }
    }
    bool once = true;
    for (const auto& [id, n] : acks) {
        once = once && n == 1;
    }
    CancelAll ca{};
    ca.symbol_id = sym;
    client.send(ca, l->session_id);
    const u32 new_pid = client.registry().engine_pid.load();
    std::printf("acks %zu / %llu, exactly once: %s\n", acks.size(), static_cast<unsigned long long>(orders), once ? "yes" : "NO");
    std::printf("engine pid %u -> %u, epoch %llu\n", old_pid, new_pid,
                static_cast<unsigned long long>(client.registry().engine_epoch.load()));
    std::printf("longest gap between acknowledgements (the failover window): %s\n", human_ns(max_gap).c_str());
    (void)kill_at;
    client.close();
    return acks.size() == orders && once ? 0 : 1;
}


// ----------------------------------------------------------------------------- scenario flood
//
// The fair-share experiment. For each intake scheduler a private engine is started (its own
// instance, journal off), N flooder agents (separate processes) stuff it with orders and cancels
// as fast as their rings allow, and one "normal" trader sends an order every millisecond and times
// order -> acknowledgement. The same run without flooders is the baseline.

std::filesystem::path exe_dir() {
    wchar_t buf[MAX_PATH];
    const DWORD n = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(std::wstring(buf, n)).parent_path();
}

struct FloodResult {
    std::string label;
    std::size_t samples{0};
    double p50{0}, p99{0}, p999{0}, max{0};
    u64 engine_msgs_per_sec{0};
    double fairness{0};
};

FloodResult run_flood_case(const std::string& label, const std::string& sched, int flooders, double seconds, u32 tickets_victim,
                           u32 window) {
    using namespace kx::schema;
    std::string tag = label;
    std::replace(tag.begin(), tag.end(), ' ', '-');
    std::replace(tag.begin(), tag.end(), '+', '-');
    const std::string inst = "flood" + std::to_string(win::current_pid()) + tag;
    const fs::path data = fs::temp_directory_path() / ("kx-" + inst);
    fs::create_directories(data);
    const fs::path bin = exe_dir();
    win::SpawnOptions eo;
    eo.executable = (bin / "kx-engine.exe").string();
    eo.args = {"--instance", inst, "--data", data.string(), "--scheduler", sched, "--durability", "none",
               "--window", std::to_string(window), "--quiet"};
    eo.output_file = (data / "engine.log").string();
    eo.no_window = true;
    win::Process engine = win::Process::spawn(eo);
    std::vector<win::Process> agents;
    FloodResult r;
    r.label = label;
    try {
        ipc::ConnectOptions co;
        co.instance = inst;
        co.name = "victim";
        co.kind = ClientKind::Tool;
        co.tickets = tickets_victim;
        co.wait_for_engine_ms = 15'000;
        ipc::Client client = ipc::Client::connect(co);
        const auto l = client.logon("victim", static_cast<u32>(Privilege::Trade));
        if (!l) {
            throw std::runtime_error("logon failed");
        }
        ipc::MarketView mv(inst);
        const auto idx = mv.index_of("KXOS");
        const u32 sym = mv.symbol(*idx).symbol_id;
        for (int i = 0; i < flooders; ++i) {
            win::SpawnOptions ao;
            ao.executable = (bin / "kx-agent.exe").string();
            ao.args = {"--instance", inst, "--data", data.string(), "--strategy", "flooder", "--symbols", "KXOS",
                       "--rate", "0", "--name", "flood-" + std::to_string(i), "--seed", std::to_string(11 + i), "--quiet"};
            ao.output_file = (data / ("flooder-" + std::to_string(i) + ".log")).string();
            ao.no_window = true;
            agents.push_back(win::Process::spawn(ao));
        }
        ::Sleep(flooders > 0 ? 1500 : 300);  // let the flood reach steady state
        std::map<u64, u64> sent_at;
        std::vector<double> lat_us;
        Slot buf[256];
        auto drain = [&] {
            const std::size_t n = client.receive(buf);
            const u64 now = win::now_ns();
            for (std::size_t i = 0; i < n; ++i) {
                if (buf[i].type() == MsgType::ExecReport && buf[i].get<ExecReport>().exec_type == ExecType::Ack) {
                    const auto it = sent_at.find(buf[i].get<ExecReport>().client_order_id);
                    if (it != sent_at.end()) {
                        lat_us.push_back(static_cast<double>(now - it->second) / 1e3);
                        sent_at.erase(it);
                    }
                }
            }
        };
        win::HighResTimer timer = win::HighResTimer::create();
        const u64 end = win::now_ns() + static_cast<u64>(seconds * 1e9);
        u64 clid = 1;
        while (win::now_ns() < end) {
            NewOrder o{};
            o.symbol_id = sym;
            o.side = (clid & 1) ? Side::Buy : Side::Sell;
            o.price = o.side == Side::Buy ? 5'000 : 20'000;  // far from the 100.00 reference: rests
            o.quantity = 1;
            o.order_type = OrderType::Limit;
            o.time_in_force = TimeInForce::GTC;
            o.client_order_id = clid;
            sent_at[clid] = win::now_ns();
            client.send(o, l->session_id, 1'000);
            CancelOrder cx{};
            cx.client_order_id = clid;
            cx.symbol_id = sym;
            client.send(cx, l->session_id, 1'000);
            ++clid;
            // Spin-drain for up to 1 ms (the order's ack usually arrives inside it).
            const u64 slot_end = win::now_ns() + 1'000'000;
            while (win::now_ns() < slot_end) {
                drain();
                if (!sent_at.empty()) {
                    ::SwitchToThread();
                } else {
                    const u64 left = slot_end - std::min(slot_end, win::now_ns());
                    if (left > 100'000) {
                        timer.arm_after_ns(left);
                        timer.wait();
                    }
                    break;
                }
            }
        }
        const u64 grace = win::now_ns() + 2'000'000'000ULL;
        while (!sent_at.empty() && win::now_ns() < grace) {
            drain();
            ::SwitchToThread();
        }
        {
            win::SharedSection sec = win::SharedSection::open(ipc::section_name(inst, "status"));
            ipc::EngineStatus st{};
            if (sec.as<ipc::StatusSection>()->status.read(st)) {
                r.engine_msgs_per_sec = st.msgs_per_sec;
                r.fairness = static_cast<double>(st.jain_fairness_ppm) / 1e6;
            }
        }
        std::sort(lat_us.begin(), lat_us.end());
        auto pct = [&](double p) { return lat_us.empty() ? 0.0 : lat_us[static_cast<std::size_t>(p * static_cast<double>(lat_us.size() - 1))]; };
        r.samples = lat_us.size();
        r.p50 = pct(0.50);
        r.p99 = pct(0.99);
        r.p999 = pct(0.999);
        r.max = lat_us.empty() ? 0 : lat_us.back();
        client.close();
    } catch (...) {
        for (auto& a : agents) {
            a.terminate(1);
        }
        engine.terminate(1);
        throw;
    }
    for (auto& a : agents) {
        a.terminate(0);
        a.wait(2'000);
    }
    if (!win::ShutdownSignal::request_stop(engine.pid()) || !engine.wait(5'000)) {
        engine.terminate(0);
        engine.wait(2'000);
    }
    std::error_code ec;
    fs::remove_all(data, ec);
    return r;
}

int cmd_scenario_flood(const Ctx& c) {
    const int flooders = std::stoi(c.opt("flooders", "4"));
    const double seconds = std::stod(c.opt("seconds", "4"));
    std::vector<std::string> scheds;
    {
        std::stringstream ss(c.opt("schedulers", "fifo,drr,stride"));
        for (std::string x; std::getline(ss, x, ',');) {
            scheds.push_back(x);
        }
    }
    std::printf("flood: %d flooder processes (order+cancel bursts, unthrottled) vs one trader sending 1 order/ms; %.0f s per run\n\n",
                flooders, seconds);
    const u32 window = static_cast<u32>(std::stoul(c.opt("window", "256")));
    std::vector<FloodResult> rows;
    rows.push_back(run_flood_case("baseline", "stride", 0, seconds, 100, window));
    // Without the admission window the queue forms after the scheduler (in the journal
    // pipeline), so no intake policy can help: shown for FIFO and stride.
    rows.push_back(run_flood_case("fifo  no-window", "fifo", flooders, seconds, 100, 0));
    rows.push_back(run_flood_case("stride no-window", "stride", flooders, seconds, 100, 0));
    for (const auto& s : scheds) {
        rows.push_back(run_flood_case(s, s, flooders, seconds, 100, window));
    }
    std::printf("%-17s %8s %13s %13s %13s %13s %14s\n", "intake", "samples", "ack p50", "ack p99", "ack p99.9",
                "ack max", "engine msg/s");
    for (const auto& r : rows) {
        std::printf("%-17s %8zu %10.1f us %10.1f us %10.1f us %10.1f us %14llu\n", r.label.c_str(), r.samples, r.p50,
                    r.p99, r.p999, r.max, static_cast<unsigned long long>(r.engine_msgs_per_sec));
    }
    const FloodResult* fifo = nullptr;
    const FloodResult* stride = nullptr;
    for (const auto& r : rows) {
        fifo = r.label == "fifo" ? &r : fifo;
        stride = r.label == "stride" ? &r : stride;
    }
    const FloodResult* unbounded = rows.size() > 2 ? &rows[2] : nullptr;
    if (unbounded != nullptr && stride != nullptr && stride->p99 > 0) {
        std::printf("\nadmission window (%u records): stride p99 %.0f us -> %.0f us (%.0fx), engine throughput %llu -> %llu msg/s",
                    window, unbounded->p99, stride->p99, unbounded->p99 / stride->p99,
                    static_cast<unsigned long long>(unbounded->engine_msgs_per_sec),
                    static_cast<unsigned long long>(stride->engine_msgs_per_sec));
    }
    if (fifo != nullptr && stride != nullptr && stride->p99 > 0) {
        std::printf("\nunder flood, stride scheduling cuts the normal trader's p99 by %.1fx versus FIFO intake (%.0f us -> %.0f us)\n",
                    fifo->p99 / stride->p99, fifo->p99, stride->p99);
    }
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> raw(argv + 1, argv + argc);
    if (raw.empty() || raw[0] == "help" || raw[0] == "--help" || raw[0] == "-h") {
        print_usage();
        return raw.empty() ? 1 : 0;
    }
    try {
        Ctx c;
        const std::string cmd = raw[0];
        bool data_given = false;
        for (std::size_t i = 1; i < raw.size(); ++i) {
            if (raw[i].starts_with("--")) {
                const std::string k = raw[i].substr(2);
                const std::string v = i + 1 < raw.size() ? raw[++i] : "";
                if (k == "instance") {
                    c.instance = v;
                } else if (k == "data") {
                    c.data = v;
                    data_given = true;
                } else {
                    c.opts[k] = v;
                }
            } else {
                c.args.push_back(raw[i]);
            }
        }
        if (!data_given) {
            c.data = fs::path("data") / c.instance;
        }
        if (cmd == "sysinfo") {
            return cmd_sysinfo();
        }
        if (cmd == "schema") {
            return cmd_schema();
        }
        if (cmd == "timer") {
            const u64 period = c.args.empty() ? 1000 : std::stoull(c.args[0]);
            if (period == 0 || period > 1'000'000) {
                std::fprintf(stderr, "period_us must be 1..1000000\n");
                return 2;
            }
            return cmd_timer(period);
        }
        if (cmd == "status") {
            return cmd_status(c);
        }
        if (cmd == "book") {
            return cmd_book(c);
        }
        if (cmd == "ps") {
            return cmd_ps(c);
        }
        if (cmd == "events") {
            return cmd_events(c);
        }
        if (cmd == "candles") {
            return cmd_candles(c);
        }
        if (cmd == "kill") {
            return cmd_supervise(c, ipc::SupCommandOp::Kill);
        }
        if (cmd == "stop") {
            return cmd_supervise(c, ipc::SupCommandOp::Stop);
        }
        if (cmd == "start") {
            return cmd_supervise(c, ipc::SupCommandOp::Start);
        }
        if (cmd == "restart") {
            return cmd_supervise(c, ipc::SupCommandOp::Restart);
        }
        if (cmd == "kill-group") {
            return cmd_supervise(c, ipc::SupCommandOp::KillGroup);
        }
        if (cmd == "stop-pid") {
            if (c.args.empty()) {
                throw std::runtime_error("stop-pid needs a pid");
            }
            const bool ok = win::ShutdownSignal::request_stop(std::stoul(c.args[0]));
            std::printf(ok ? "stop requested\n" : "no KernelX process with that pid is listening\n");
            return ok ? 0 : 1;
        }
        if (cmd == "order") {
            return cmd_order(c);
        }
        if (cmd == "verify") {
            return cmd_verify(c);
        }
        if (cmd == "replay") {
            return cmd_replay(c);
        }
        if (cmd == "bench") {
            const std::string what = c.args.empty() ? "core" : c.args[0];
            return what == "ipc" ? cmd_bench_ipc(c) : cmd_bench_core(c);
        }
        if (cmd == "scenario") {
            if (!c.args.empty() && c.args[0] == "flood") {
                return cmd_scenario_flood(c);
            }
            if (!c.args.empty() && c.args[0] == "failover") {
                return cmd_scenario_failover(c);
            }
            throw std::runtime_error("scenarios: failover");
        }
        std::fprintf(stderr, "unknown command: %s\n\n", cmd.c_str());
        print_usage();
        return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "kxctl: %s\n", e.what());
        return 1;
    }
}
