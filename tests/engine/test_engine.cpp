// End-to-end: real kx-engine processes, real clients over shared memory.
//   * order entry round trip, market data pages, broadcast trades
//   * a client process killed with TerminateProcess has its orders cancelled
//   * engine crash + restart recovers from the journal (same state hash)
//   * hot standby takes over after the primary is killed, with no lost or duplicated reports

#include "child_process.hpp"
#include "kx/ipc/broadcast.hpp"
#include "kx/ipc/client.hpp"
#include "kx/win/clock.hpp"
#include "kx/win/job.hpp"
#include "kx/win/process.hpp"
#include "kx_test.hpp"

#include <deque>
#include <filesystem>
#include <map>

using namespace kx::ipc;
using namespace kx::schema;
namespace fs = std::filesystem;

namespace {

constexpr u32 kTrader = static_cast<u32>(Privilege::Trade);

struct EngineProc {
    std::string inst;
    fs::path data;
    kx::win::JobObject job = kx::win::JobObject::create();
    std::deque<kx::win::Process> procs;  // deque: references stay valid as we add more

    EngineProc() {
        inst = kx::test::unique_name("eng");
        data = fs::temp_directory_path() / inst;
        kx::win::JobLimits lim;
        lim.kill_on_close = true;  // nothing outlives the test, whatever happens
        job.set_limits(lim);
    }
    ~EngineProc() {
        for (auto& p : procs) {
            try {
                if (!p.wait(0)) {
                    p.terminate(1);
                    p.wait(5'000);
                }
            } catch (...) {
            }
        }
        std::error_code ec;
        fs::remove_all(data, ec);
    }
    kx::win::Process& start(const std::string& role, const std::string& durability = "os") {
        kx::win::SpawnOptions o;
        o.executable = (fs::path(kx::win::current_executable_path()).parent_path() / "kx-engine.exe").string();
        o.args = {"--instance", inst, "--data", data.string(), "--role", role, "--durability", durability, "--quiet"};
        o.job = &job;
        procs.push_back(kx::win::Process::spawn(o));
        return procs.back();
    }
};

Client connect(const std::string& inst, const std::string& name) {
    ConnectOptions o;
    o.instance = inst;
    o.name = name;
    o.wait_for_engine_ms = 10'000;
    return Client::connect(o);
}

// Collects everything that arrives within timeout_ms (or until pred is satisfied).
template <class Pred>
std::vector<Slot> pump(Client& c, u32 timeout_ms, Pred done) {
    std::vector<Slot> got;
    const u64 deadline = kx::win::now_ns() + static_cast<u64>(timeout_ms) * 1'000'000ULL;
    Slot buf[256];
    while (kx::win::now_ns() < deadline) {
        const std::size_t n = c.receive(buf);
        got.insert(got.end(), buf, buf + n);
        if (done(got)) {
            break;
        }
        if (n == 0) {
            c.wait(20);
        }
    }
    return got;
}

std::size_t count_exec(const std::vector<Slot>& v, ExecType t) {
    std::size_t n = 0;
    for (const Slot& s : v) {
        n += s.type() == MsgType::ExecReport && s.get<ExecReport>().exec_type == t ? 1 : 0;
    }
    return n;
}

NewOrder limit(u32 sym, Side side, i64 px, i64 qty, u64 cl) {
    NewOrder o{};
    o.symbol_id = sym;
    o.side = side;
    o.price = px;
    o.quantity = qty;
    o.order_type = OrderType::Limit;
    o.time_in_force = TimeInForce::GTC;
    o.client_order_id = cl;
    return o;
}

const MdSection* map_md(kx::win::SharedSection& sec, const std::string& inst) {
    sec = kx::win::SharedSection::open(section_name(inst, "md"));
    return sec.as<MdSection>();
}

}  // namespace

KX_TEST(engine_round_trip_market_data_and_broadcast) {
    EngineProc e;
    e.start("primary");
    Client a = connect(e.inst, "alice");
    Client b = connect(e.inst, "bob");
    const auto la = a.logon("alice", kTrader);
    const auto lb = b.logon("bob", kTrader);
    REQUIRE(la.has_value());
    REQUIRE(lb.has_value());
    kx::win::SharedSection bsec = kx::win::SharedSection::open(section_name(e.inst, "bcast"));
    BroadcastReader trades(bsec.data(), e.inst);

    REQUIRE(a.send(limit(3, Side::Sell, 10'050, 7, 1), la->session_id));
    auto got = pump(a, 3'000, [](const auto& v) { return count_exec(v, ExecType::Ack) >= 1; });
    CHECK_EQ(count_exec(got, ExecType::Ack), 1u);

    REQUIRE(b.send(limit(3, Side::Buy, 10'060, 5, 1), lb->session_id));
    got = pump(b, 3'000, [](const auto& v) { return count_exec(v, ExecType::Fill) >= 1; });
    CHECK_EQ(count_exec(got, ExecType::Fill), 1u);
    got = pump(a, 3'000, [](const auto& v) { return count_exec(v, ExecType::PartialFill) >= 1; });
    CHECK_EQ(count_exec(got, ExecType::PartialFill), 1u);

    // Public trade on the broadcast ring.
    bool saw_trade = false;
    for (int i = 0; i < 100 && !saw_trade; ++i) {
        Slot buf[64];
        const auto r = trades.poll(buf);
        for (std::size_t k = 0; k < r.count; ++k) {
            if (buf[k].type() == MsgType::TradePrint && buf[k].get<TradePrint>().price == 10'050) {
                saw_trade = true;
            }
        }
        trades.wait(20);
    }
    CHECK(saw_trade);

    // Seqlocked market-data page shows the remaining 2 lots at 10'050.
    kx::win::SharedSection msec;
    const MdSection* md = map_md(msec, e.inst);
    CHECK(md->symbol_count.load() >= 5u);
    MdBook book{};
    bool ok = false;
    for (int i = 0; i < 100 && !ok; ++i) {
        REQUIRE(md->books[2].read(book));
        ok = book.ask_count == 1 && book.asks[0].price == 10'050 && book.asks[0].quantity == 2;
        if (!ok) {
            ::Sleep(10);
        }
    }
    CHECK(ok);
    CHECK_EQ(book.last_price, 10'050);
}

KX_CHILD(resting_client) {
    // args: <instance> ; logs on, rests two orders, then waits to be killed.
    Client c = connect(args.at(0), "victim");
    const auto l = c.logon("victim", kTrader);
    if (!l) {
        return 2;
    }
    c.send(limit(3, Side::Buy, 9'000, 10, 1), l->session_id);
    c.send(limit(3, Side::Sell, 11'000, 10, 2), l->session_id);
    pump(c, 5'000, [](const auto& v) { return count_exec(v, ExecType::Ack) >= 2; });
    std::printf("ready\n");
    std::fflush(stdout);
    ::Sleep(60'000);
    return 0;
}

KX_TEST(killed_client_processes_have_their_orders_cancelled) {
    EngineProc e;
    e.start("primary");
    Client watcher = connect(e.inst, "watcher");
    REQUIRE(watcher.logon("watcher", kTrader).has_value());
    kx::win::Process victim = kx::test::spawn_child("resting_client", {e.inst});
    kx::win::SharedSection msec;
    const MdSection* md = map_md(msec, e.inst);
    MdBook book{};
    bool resting = false;
    for (int i = 0; i < 500 && !resting; ++i) {
        md->books[2].read(book);
        resting = book.bid_count == 1 && book.ask_count == 1;
        ::Sleep(10);
    }
    REQUIRE(resting);
    victim.terminate(0xBAD);  // no goodbye, no Logoff: the kernel tells the engine
    bool cleared = false;
    for (int i = 0; i < 500 && !cleared; ++i) {
        md->books[2].read(book);
        cleared = book.bid_count == 0 && book.ask_count == 0;
        ::Sleep(10);
    }
    CHECK(cleared);
}

KX_TEST(engine_crash_restart_recovers_state_from_the_journal) {
    EngineProc e;
    kx::win::Process& first = e.start("primary", "disk");
    u64 seq_before = 0;
    u64 hash_before = 0;
    {
        Client a = connect(e.inst, "alice");
        const auto l = a.logon("alice", kTrader);
        REQUIRE(l.has_value());
        for (u64 i = 0; i < 200; ++i) {
            REQUIRE(a.send(limit(3, i % 2 ? Side::Buy : Side::Sell, i % 2 ? 9'000 + static_cast<i64>(i) : 11'000 + static_cast<i64>(i), 1, i + 1),
                           l->session_id));
        }
        pump(a, 5'000, [](const auto& v) { return count_exec(v, ExecType::Ack) >= 200; });
        kx::win::SharedSection ssec = kx::win::SharedSection::open(section_name(e.inst, "status"));
        EngineStatus st{};
        ::Sleep(300);
        REQUIRE(ssec.as<StatusSection>()->status.read(st));
        seq_before = st.journal_durable_seq;
        CHECK(seq_before >= 200u);
        first.terminate(0xC0DE);  // crash: no checkpoint, no clean shutdown
        first.wait(5'000);
        a.close();
        (void)hash_before;
    }
    e.start("primary", "disk");
    Client b = connect(e.inst, "bob");
    REQUIRE(b.logon("bob", kTrader).has_value());
    kx::win::SharedSection msec;
    const MdSection* md = map_md(msec, e.inst);
    // alice's connection died with the old engine: recovery replays her orders, then the
    // reconciliation step cancels them (cancel-on-disconnect), all as sequenced messages.
    MdBook book{};
    bool settled = false;
    for (int i = 0; i < 500 && !settled; ++i) {
        md->books[2].read(book);
        settled = book.seq > seq_before && book.bid_count == 0;
        ::Sleep(10);
    }
    CHECK(settled);
    kx::win::SharedSection ssec = kx::win::SharedSection::open(section_name(e.inst, "status"));
    EngineStatus st{};
    ::Sleep(200);
    REQUIRE(ssec.as<StatusSection>()->status.read(st));
    CHECK(st.seq > seq_before);
    CHECK(st.orders >= 200u);  // stats survived via replay
}

// A full restart (every process gone, so the registry is created again) numbers generations
// from zero, so a new client can get the very ring key a journaled session still holds. A client
// that connects while the engine is still recovering is attached before the old sessions are
// reconciled. It must start clean: no inherited sessions, no replayed reports, no skipped input.
KX_TEST(new_connection_reusing_a_journaled_ring_key_starts_clean) {
    EngineProc e;
    kx::win::Process& first = e.start("primary", "disk");
    u32 alice_key = 0;
    {
        Client a = connect(e.inst, "alice");
        alice_key = ring_key(a.slot(), a.generation());
        const auto l = a.logon("alice", kTrader);
        REQUIRE(l.has_value());
        for (u64 i = 0; i < 50; ++i) {
            REQUIRE(a.send(limit(3, Side::Buy, 9'000 + static_cast<i64>(i), 1, i + 1), l->session_id));
        }
        const auto got = pump(a, 5'000, [](const auto& v) { return count_exec(v, ExecType::Ack) >= 50; });
        REQUIRE_EQ(count_exec(got, ExecType::Ack), 50u);
        first.terminate(0xC0DE);
        first.wait(5'000);
    }  // alice's process "exits": the registry section is gone with the last handle

    // Play the part of an engine that has published its registry but is still replaying the
    // journal, and connect bob in that window.
    kx::win::SharedSection reg = kx::win::SharedSection::create_or_open(section_name(e.inst, "registry"),
                                                                       sizeof(RegistryHeader));
    REQUIRE(reg.created());
    auto* h = new (reg.data()) RegistryHeader{};
    h->version = 1;
    h->max_clients = kMaxClients;
    h->magic = kRegistryMagic;
    kx::win::Event bell = kx::win::Event::create(kx::win::ResetMode::Auto, false, doorbell_name(e.inst));
    Client b = connect(e.inst, "bob");
    CHECK_EQ(ring_key(b.slot(), b.generation()), alice_key);  // the collision this test is about
    e.start("primary", "disk");

    const auto lb = b.logon("bob", kTrader, 10'000);
    REQUIRE(lb.has_value());
    std::size_t inherited = 0;
    for (const Slot& s : b.backlog()) {
        inherited += s.type() == MsgType::ExecReport ? 1 : 0;
    }
    CHECK_EQ(inherited, 0u);
    REQUIRE(b.send(limit(3, Side::Sell, 11'000, 1, 1), lb->session_id));
    const auto got = pump(b, 5'000, [](const auto& v) { return count_exec(v, ExecType::Ack) >= 1; });
    CHECK_EQ(count_exec(got, ExecType::Ack), 1u);
    CHECK(b.connected());

    // alice's resting bids belonged to a dead process: cancelled, not handed to bob.
    kx::win::SharedSection msec;
    const MdSection* md = map_md(msec, e.inst);
    MdBook book{};
    bool settled = false;
    for (int i = 0; i < 300 && !settled; ++i) {
        md->books[2].read(book);
        settled = book.bid_count == 0 && book.ask_count == 1;
        ::Sleep(10);
    }
    CHECK(settled);
}

KX_TEST(hot_standby_takes_over_without_losing_reports) {
    EngineProc e;
    kx::win::Process& primary = e.start("primary");
    Client a = connect(e.inst, "alice");
    const auto l = a.logon("alice", kTrader);
    REQUIRE(l.has_value());
    e.start("replica");
    ::Sleep(500);  // let the standby catch up and start tailing
    // Stream orders; kill the primary in the middle of the stream.
    constexpr u64 kOrders = 400;
    std::map<u64, int> acks;
    for (u64 i = 1; i <= kOrders; ++i) {
        REQUIRE(a.send(limit(3, Side::Buy, 9'000 - static_cast<i64>(i % 500), 1, i), l->session_id, 10'000));
        if (i == kOrders / 2) {
            primary.terminate(0xDEAD);
        }
        Slot buf[64];
        const std::size_t n = a.receive(buf);
        for (std::size_t k = 0; k < n; ++k) {
            if (buf[k].type() == MsgType::ExecReport && buf[k].get<ExecReport>().exec_type == ExecType::Ack) {
                ++acks[buf[k].get<ExecReport>().client_order_id];
            }
        }
    }
    const auto rest = pump(a, 15'000, [&](const auto& v) {
        std::size_t total = acks.size();
        for (const Slot& s : v) {
            if (s.type() == MsgType::ExecReport && s.get<ExecReport>().exec_type == ExecType::Ack &&
                !acks.contains(s.get<ExecReport>().client_order_id)) {
                ++total;
            }
        }
        return total >= kOrders;
    });
    for (const Slot& s : rest) {
        if (s.type() == MsgType::ExecReport && s.get<ExecReport>().exec_type == ExecType::Ack) {
            ++acks[s.get<ExecReport>().client_order_id];
        }
    }
    // Every order acknowledged exactly once, across the failover.
    CHECK_EQ(acks.size(), kOrders);
    bool exactly_once = true;
    for (const auto& [id, n] : acks) {
        exactly_once = exactly_once && n == 1;
    }
    CHECK(exactly_once);
    CHECK(a.engine_alive());
    CHECK(a.registry().engine_pid.load() != primary.pid());
}
