// Market data tests: sparse candle store, Binance kline parsing, ITCH codec / reference book /
// synthetic generator.

#include "child_process.hpp"
#include "kx/market/binance.hpp"
#include "kx/market/candles.hpp"
#include "kx/market/itch.hpp"
#include "kx_test.hpp"

#include <filesystem>
#include <string>

namespace fs = std::filesystem;
using namespace kx::market;
using kx::schema::i64;
using kx::schema::u64;

namespace {

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() / kx::test::unique_name("kxm");
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

constexpr u64 kSec = 1'000'000'000ULL;
constexpr u64 kT0 = 1'796'256'000ULL * kSec;  // 2026-12-03 00:00:00 UTC

}  // namespace

KX_TEST(candles_aggregate_every_resolution) {
    TempDir d;
    CandleStore store(d.path, true);
    CHECK(store.add_trade("X", kT0 + 5 * kSec, 100, 2, 1));
    CHECK(store.add_trade("X", kT0 + 30 * kSec, 110, 1, 2));
    CHECK(store.add_trade("X", kT0 + 59 * kSec, 95, 3, 3));
    CHECK(store.add_trade("X", kT0 + 61 * kSec, 99, 1, 4));
    const auto m1 = store.read("X", 60, kT0, kT0 + 3600 * kSec, 100);
    REQUIRE_EQ(m1.size(), std::size_t{2});
    CHECK_EQ(m1[0].time_ns, kT0);
    CHECK_EQ(m1[0].c.open, i64{100});
    CHECK_EQ(m1[0].c.high, i64{110});
    CHECK_EQ(m1[0].c.low, i64{95});
    CHECK_EQ(m1[0].c.close, i64{95});
    CHECK_EQ(m1[0].c.volume, i64{6});
    CHECK_EQ(m1[0].c.trades, 3u);
    CHECK_EQ(m1[1].c.open, i64{99});
    const auto h1 = store.read("X", 3600, kT0, kT0 + 86400 * kSec, 10);
    REQUIRE_EQ(h1.size(), std::size_t{1});
    CHECK_EQ(h1[0].c.volume, i64{7});
    CHECK_EQ(h1[0].c.close, i64{99});
    const auto s1 = store.read("X", 1, kT0, kT0 + 3600 * kSec, 100);
    CHECK_EQ(s1.size(), std::size_t{4});
}

KX_TEST(candles_are_idempotent_by_trade_id) {
    TempDir d;
    CandleStore store(d.path, true);
    CHECK(store.add_trade("X", kT0, 100, 5, 10));
    // Replaying the same or an older trade (journal catch-up after a crash) changes nothing.
    CHECK(!store.add_trade("X", kT0, 100, 5, 10));
    CHECK(!store.add_trade("X", kT0, 200, 5, 9));  // watermarks are per bucket
    const auto v = store.read("X", 60, kT0, kT0 + 60 * kSec, 10);
    REQUIRE_EQ(v.size(), std::size_t{1});
    CHECK_EQ(v[0].c.volume, i64{5});
    CHECK_EQ(v[0].c.high, i64{100});
}

KX_TEST(candles_survive_reopen_and_are_sparse) {
    TempDir d;
    {
        CandleStore store(d.path, true);
        for (u64 i = 0; i < 1000; ++i) {
            store.add_trade("BTC", kT0 + i * 7 * kSec, static_cast<i64>(100 + i % 13), 1, i + 1);
        }
        store.flush();
    }
    CandleStore ro(d.path, false);
    const auto v = ro.read("BTC", 60, kT0, kT0 + 86400 * kSec, 10'000);
    CHECK(v.size() >= 116);
    const auto st = ro.stats();
    CHECK(st.files >= 7);
    // A year of 1-second candles is ~2 GB logically; only touched pages take disk space.
    CHECK(st.logical_bytes > u64{1} << 30);
    CHECK(st.allocated_bytes < st.logical_bytes / 100);
}

KX_TEST(candles_put_and_latest) {
    TempDir d;
    CandleStore store(d.path, true);
    Candle c{};
    c.open = 1;
    c.high = 5;
    c.low = 1;
    c.close = 4;
    c.volume = 9;
    c.trades = 3;
    c.stamp = 2;
    store.put("ref.X", 60, kT0 + 120 * kSec, c);
    const auto l = store.latest("ref.X", 60, kT0 + 1000 * kSec);
    REQUIRE(l.has_value());
    CHECK_EQ(l->time_ns, kT0 + 120 * kSec);
    CHECK_EQ(l->c.close, i64{4});
}

KX_TEST(watermark_round_trip) {
    TempDir d;
    CHECK(!load_watermark(d.path).has_value());
    CandleWatermark w{};
    w.last_seq = 42;
    w.last_trade_id = 7;
    save_watermark(d.path, w);
    const auto r = load_watermark(d.path);
    REQUIRE(r.has_value());
    CHECK_EQ(r->last_seq, u64{42});
    CHECK_EQ(r->last_trade_id, u64{7});
}

KX_TEST(binance_kline_lines) {
    Kline k;
    // Spot archives from 2025 on use microseconds.
    CHECK(parse_kline_line("1796256000000000,58934.83,58940.00,58930.10,58935.00,1.234,1796256000999999,72741.2,57,0.6,35361.1,0\r\n", k));
    CHECK_EQ(k.open_ns, kT0);
    CHECK(k.high == 58940.00);
    CHECK_EQ(k.trades, u64{57});
    CHECK(k.taker_buy_base == 0.6);
    // Older archives: milliseconds.
    CHECK(parse_kline_line("1796256000000,1,2,0.5,1.5,10,1796256059999,15,3,5,7,0", k));
    CHECK_EQ(k.open_ns, kT0);
    CHECK(!parse_kline_line("open_time,open,high,low,close,volume,close_time,quote_volume,count,a,b,c", k));
    CHECK(!parse_kline_line("1,2,3", k));
    CHECK(!parse_kline_line("1796256000000,1,0.5,2,1.5,10,1796256059999,15,3,5,7,0", k));  // high < low
}

KX_TEST(itch_round_trip_every_message_type) {
    TempDir d;
    const fs::path f = d.path / "t.itch";
    {
        itch::Writer w(f);
        w.system_event(1, 'O');
        w.stock_directory(2, 7, "ABC", 100);
        w.add(3, 7, 1001, 'B', 300, "ABC", 1'500'000);
        w.add(4, 7, 1002, 'S', 200, "ABC", 1'501'000, true);
        w.executed(5, 7, 1001, 100, 1);
        w.executed_price(6, 7, 1002, 50, 2, 1'500'500);
        w.cancel(7, 7, 1001, 50);
        w.replace(8, 7, 1002, 1003, 120, 1'502'000);
        w.trade(9, 7, 0, 'B', 10, "ABC", 1'501'500, 3);
        w.del(10, 7, 1003);
        CHECK_EQ(w.messages(), u64{10});
    }
    itch::Book book;
    itch::Handlers h;
    std::string stock;
    int adds = 0;
    int mpid = 0;
    u64 last_ts = 0;
    h.system = [&](const itch::SystemEvent& m) { CHECK(m.event == 'O'); };
    h.directory = [&](const itch::StockDirectory& m) {
        stock = m.stock;
        CHECK_EQ(m.h.locate, std::uint16_t{7});
        CHECK_EQ(m.round_lot, 100u);
    };
    h.add = [&](const itch::AddOrder& m) {
        ++adds;
        mpid += m.h.type == 'F' ? 1 : 0;
        last_ts = m.h.timestamp_ns;
        book.add(m);
    };
    h.executed = [&](const itch::OrderExecuted& m) { CHECK_EQ(book.execute(m.ref, m.shares), 1'500'000u); };
    h.executed_price = [&](const itch::OrderExecutedWithPrice& m) {
        CHECK_EQ(m.price, 1'500'500u);
        book.execute(m.ref, m.shares);
    };
    h.cancel = [&](const itch::OrderCancel& m) { book.cancel(m.ref, m.shares); };
    h.replace = [&](const itch::OrderReplace& m) {
        CHECK_EQ(m.new_ref, u64{1003});
        book.replace(m);
    };
    h.trade = [&](const itch::Trade& m) { CHECK_EQ(m.shares, 10u); };
    h.del = [&](const itch::OrderDelete& m) { book.del(m.ref); };
    const auto st = itch::decode_file(f, h);
    CHECK_EQ(st.messages, u64{10});
    CHECK_EQ(st.unknown, u64{0});
    CHECK_EQ(stock, std::string("ABC"));
    CHECK_EQ(adds, 2);
    CHECK_EQ(mpid, 1);
    CHECK_EQ(last_ts, u64{4});
    // 300 - 100 executed - 50 canceled = 150 left on the bid; the ask was replaced then deleted.
    const auto bb = book.best_bid();
    REQUIRE(bb.has_value());
    CHECK_EQ(bb->first, 1'500'000u);
    CHECK_EQ(bb->second, u64{150});
    CHECK(!book.best_ask().has_value());
    CHECK_EQ(book.orders(), std::size_t{1});
}

KX_TEST(itch_rejects_truncated_messages) {
    itch::Handlers h;
    itch::DecodeStats st;
    CHECK(!itch::decode(std::string_view("A\0\1", 3), h, &st));
    CHECK(!itch::decode(std::string_view(), h, &st));
}

KX_TEST(itch_synthetic_feed_is_consistent) {
    TempDir d;
    itch::SynthOptions o;
    o.messages = 20'000;
    o.seed = 11;
    const fs::path f = d.path / "s.itch";
    const auto r = itch::synthesize(f, o);
    CHECK(r.messages >= o.messages);
    CHECK(r.adds > 0 && r.executions > 0 && r.cancels > 0 && r.deletes > 0 && r.replaces > 0);
    itch::Book book;
    itch::Handlers h;
    u64 unknown_exec = 0;
    u64 prev_ts = 0;
    bool monotonic = true;
    auto ts = [&](const itch::Header& hd) {
        monotonic = monotonic && hd.timestamp_ns >= prev_ts;
        prev_ts = hd.timestamp_ns;
    };
    h.add = [&](const itch::AddOrder& m) {
        ts(m.h);
        book.add(m);
        // Adds never cross the book.
        if (m.side == 'B') {
            const auto a = book.best_ask();
            CHECK(!a || a->first > m.price);
        } else {
            const auto b = book.best_bid();
            CHECK(!b || b->first < m.price);
        }
    };
    h.executed = [&](const itch::OrderExecuted& m) {
        ts(m.h);
        unknown_exec += book.find(m.ref) == nullptr ? 1 : 0;
        book.execute(m.ref, m.shares);
    };
    h.executed_price = [&](const itch::OrderExecutedWithPrice& m) {
        ts(m.h);
        unknown_exec += book.find(m.ref) == nullptr ? 1 : 0;
        book.execute(m.ref, m.shares);
    };
    h.cancel = [&](const itch::OrderCancel& m) { book.cancel(m.ref, m.shares); };
    h.del = [&](const itch::OrderDelete& m) { book.del(m.ref); };
    h.replace = [&](const itch::OrderReplace& m) { book.replace(m); };
    const auto st = itch::decode_file(f, h);
    CHECK_EQ(st.messages, r.messages);
    CHECK_EQ(unknown_exec, u64{0});
    CHECK(monotonic);
    const auto bb = book.best_bid();
    const auto ba = book.best_ask();
    REQUIRE(bb.has_value() && ba.has_value());
    CHECK_EQ(bb->first, r.final_bid);
    CHECK_EQ(ba->first, r.final_ask);
    CHECK(bb->first < ba->first);
    // Same seed, same bytes: the generator is deterministic.
    const auto r2 = itch::synthesize(d.path / "s2.itch", o);
    CHECK_EQ(r2.bytes, r.bytes);
    CHECK_EQ(fs::file_size(f), fs::file_size(d.path / "s2.itch"));
}
