// Unit tests for the core data structures, each checked against a naive model.

#include "kx/core/bitmap.hpp"
#include "kx/core/hash.hpp"
#include "kx/core/ladder.hpp"
#include "kx/core/ledger.hpp"
#include "kx/core/serialize.hpp"
#include "kx/core/timer_wheel.hpp"
#include "kx_test.hpp"

#include <algorithm>
#include <map>
#include <random>
#include <set>
#include <span>

using namespace kx::core;

// ----------------------------------------------------------------------------- hashes

KX_TEST(sha256_known_vectors) {
    const std::string abc = "abc";
    CHECK_EQ(to_hex(Sha256::hash(abc.data(), abc.size())),
             std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(to_hex(Sha256::hash("", 0)),
             std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    // Multi-block, fed in odd-sized pieces.
    std::string million(1'000'000, 'a');
    Sha256 h;
    for (std::size_t i = 0; i < million.size(); i += 997) {
        h.update(million.data() + i, std::min<std::size_t>(997, million.size() - i));
    }
    CHECK_EQ(to_hex(h.finish()), std::string("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
}

KX_TEST(sha1_base64_websocket_accept) {
    // RFC 6455 section 1.3 example.
    const std::string key = "dGhlIHNhbXBsZSBub25jZQ==258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    const auto d = Sha1::hash(key.data(), key.size());
    CHECK_EQ(base64_encode(d), std::string("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));
}

KX_TEST(crc32c_known_vector) {
    const std::string s = "123456789";
    CHECK_EQ(crc32c(s.data(), s.size()), 0xE3069283u);
    // Incremental equals one-shot, across unaligned splits.
    std::vector<std::uint8_t> buf(1000);
    for (std::size_t i = 0; i < buf.size(); ++i) {
        buf[i] = static_cast<std::uint8_t>(i * 7 + 3);
    }
    const auto whole = crc32c(buf.data(), buf.size());
    const auto part = crc32c(buf.data() + 13, buf.size() - 13, crc32c(buf.data(), 13));
    CHECK_EQ(whole, part);
}

KX_TEST(serialize_round_trip_and_truncation) {
    ByteWriter w;
    w.put<std::uint32_t>(7);
    w.put_string("hello");
    w.put_vector(std::vector<std::int64_t>{1, -2, 3});
    auto bytes = w.take();
    ByteReader r(bytes.data(), bytes.size());
    CHECK_EQ(r.get<std::uint32_t>(), 7u);
    CHECK_EQ(r.get_string(), std::string("hello"));
    CHECK(r.get_vector<std::int64_t>() == (std::vector<std::int64_t>{1, -2, 3}));
    CHECK(r.at_end());
    ByteReader shorter(bytes.data(), bytes.size() - 1);
    shorter.get<std::uint32_t>();
    shorter.get_string();
    CHECK_THROWS_AS(shorter.get_vector<std::int64_t>(), std::runtime_error);
}

// ----------------------------------------------------------------------------- bitmap

KX_TEST(hier_bitmap_matches_std_set) {
    for (const std::size_t n : {std::size_t{1}, std::size_t{63}, std::size_t{64}, std::size_t{65}, std::size_t{4096},
                                std::size_t{300'001}}) {
        HierBitmap bm(n);
        std::set<std::size_t> ref;
        std::mt19937_64 rng(n);
        for (int step = 0; step < 4000; ++step) {
            const std::size_t i = rng() % n;
            if (rng() % 3 == 0) {
                bm.clear(i);
                ref.erase(i);
            } else {
                bm.set(i);
                ref.insert(i);
            }
            const std::size_t q = rng() % n;
            auto it = ref.lower_bound(q);
            const std::size_t want_next = it == ref.end() ? HierBitmap::npos : *it;
            auto jt = ref.upper_bound(q);
            const std::size_t want_prev = jt == ref.begin() ? HierBitmap::npos : *std::prev(jt);
            REQUIRE_EQ(bm.find_next(q), want_next);
            REQUIRE_EQ(bm.find_prev(q), want_prev);
            REQUIRE_EQ(bm.any(), !ref.empty());
            REQUIRE_EQ(bm.test(q), ref.contains(q));
        }
    }
}

// ----------------------------------------------------------------------------- ladder

KX_TEST(ladder_best_and_iteration_match_sorted_set) {
    for (const bool descending : {true, false}) {
        PriceLadder lad(12, descending, 10'000);  // window of 4096 ticks
        std::set<Price> ref;
        std::mt19937_64 rng(descending ? 1 : 2);
        for (int step = 0; step < 5000; ++step) {
            const Price p = 9'000 + static_cast<Price>(rng() % 2000);
            REQUIRE(lad.ensure_contains(p));
            if (ref.contains(p) && rng() % 2 == 0) {
                lad.on_level_emptied(p);
                ref.erase(p);
            } else if (!ref.contains(p)) {
                Level& l = lad.open(p);
                l.total = 1;
                lad.on_level_filled(p);
                ref.insert(p);
            }
            if (ref.empty()) {
                REQUIRE(!lad.best().has_value());
                continue;
            }
            REQUIRE_EQ(*lad.best(), descending ? *ref.rbegin() : *ref.begin());
            REQUIRE_EQ(*lad.worst(), descending ? *ref.begin() : *ref.rbegin());
            if (step % 250 == 0) {
                std::vector<Price> walk;
                for (auto q = lad.best(); q; q = lad.next_after(*q)) {
                    walk.push_back(*q);
                }
                std::vector<Price> want(ref.begin(), ref.end());
                if (descending) {
                    std::reverse(want.begin(), want.end());
                }
                REQUIRE(walk == want);
            }
        }
        CHECK_EQ(lad.live_levels(), ref.size());
    }
}

KX_TEST(ladder_window_recenters_without_copying) {
    PriceLadder lad(10, false, 500);  // 1024-tick window
    lad.open(500);
    lad.on_level_filled(500);
    // A level 900 ticks away still fits: the window slides, slot math keeps 500 where it was.
    CHECK(lad.ensure_contains(1'400));
    CHECK(lad.in_window(500));
    CHECK(lad.in_window(1'400));
    lad.open(1'400);
    lad.on_level_filled(1'400);
    CHECK_EQ(*lad.best(), 500);
    CHECK_EQ(*lad.next_after(500), 1'400);
    CHECK(!lad.next_after(1'400).has_value());
    // 2000 ticks of live range cannot fit a 1024-tick window.
    CHECK(!lad.ensure_contains(2'600));
    // Once the low level empties, the window can follow the market up.
    lad.on_level_emptied(500);
    CHECK(lad.ensure_contains(2'300));
    CHECK_EQ(*lad.best(), 1'400);
}

KX_TEST(ladder_commits_and_decommits_pages_on_demand) {
    PriceLadder lad(16, true, 30'000);  // 65536 levels = 2 MiB reserved, 512 pages
    CHECK_EQ(lad.stats().committed_pages, 0u);
    for (Price p = 30'000; p < 30'000 + 128 * 5; p += 128) {  // 128 levels per 4 KiB page
        lad.open(p);
        lad.on_level_filled(p);
    }
    CHECK_EQ(lad.stats().committed_pages, 5u);
    CHECK_EQ(lad.stats().total_pages, 512u);
    for (Price p = 30'000; p < 30'000 + 128 * 5; p += 128) {
        lad.on_level_emptied(p);
    }
    lad.sweep(3);
    lad.sweep(3);
    CHECK_EQ(lad.stats().committed_pages, 5u);  // hysteresis: not yet
    lad.sweep(3);
    CHECK_EQ(lad.stats().committed_pages, 0u);
    CHECK_EQ(lad.stats().decommits, 5u);
    // Recommitted pages come back zeroed and usable.
    Level& l = lad.open(30'000);
    CHECK_EQ(l.total, 0);
    CHECK_EQ(l.price, 30'000);
}

// ----------------------------------------------------------------------------- timer wheel

KX_TEST(timer_wheel_matches_naive_multimap) {
    std::mt19937_64 rng(42);
    const u64 start = 1'000 * kNsPerSec;
    TimerWheel wheel(start);
    std::multimap<u64, u64> naive;  // expire -> key
    u64 now = start;
    u64 key = 0;
    for (int step = 0; step < 20'000; ++step) {
        const int action = static_cast<int>(rng() % 10);
        if (action < 6) {
            // Mix of near (sub-ms), medium, far (hours) and very far (overflow) deadlines.
            u64 delta = 0;
            switch (rng() % 5) {
                case 0: delta = rng() % kNsPerMs; break;
                case 1: delta = rng() % (100 * kNsPerMs); break;
                case 2: delta = rng() % (60 * kNsPerSec); break;
                case 3: delta = rng() % (3'600 * kNsPerSec); break;
                default: delta = rng() % (48 * 3'600 * kNsPerSec); break;
            }
            const u64 exp = now + delta;
            wheel.insert(exp, ++key);
            naive.emplace(exp, key);
        } else {
            u64 jump = 0;
            switch (rng() % 4) {
                case 0: jump = rng() % kNsPerMs; break;
                case 1: jump = rng() % (50 * kNsPerMs); break;
                case 2: jump = rng() % (30 * kNsPerSec); break;
                default: jump = rng() % (6 * 3'600 * kNsPerSec); break;
            }
            now += jump;
            std::vector<TimerEntry> got;
            wheel.advance(now, got);
            std::vector<TimerEntry> want;
            while (!naive.empty() && naive.begin()->first <= now) {
                want.push_back({naive.begin()->first, naive.begin()->second});
                naive.erase(naive.begin());
            }
            std::sort(want.begin(), want.end(), [](const TimerEntry& a, const TimerEntry& b) {
                return a.expire_ns != b.expire_ns ? a.expire_ns < b.expire_ns : a.key < b.key;
            });
            REQUIRE_EQ(got.size(), want.size());
            for (std::size_t i = 0; i < got.size(); ++i) {
                REQUIRE_EQ(got[i].expire_ns, want[i].expire_ns);
                REQUIRE_EQ(got[i].key, want[i].key);
            }
            REQUIRE_EQ(wheel.size(), naive.size());
            if (!naive.empty()) {
                REQUIRE(wheel.next_deadline_ns() <= naive.begin()->first + TimerWheel::kTickNs);
            }
        }
    }
}

KX_TEST(timer_wheel_entries_are_canonical) {
    TimerWheel a(0);
    TimerWheel b(0);
    const std::vector<std::pair<u64, u64>> items = {{5 * kNsPerMs, 1}, {70 * kNsPerMs, 2}, {kNsPerSec * 9'000, 3},
                                                    {5 * kNsPerMs, 0}};
    for (const auto& [t, k] : items) {
        a.insert(t, k);
    }
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
        b.insert(it->first, it->second);
    }
    const auto ea = a.entries();
    const auto eb = b.entries();
    REQUIRE_EQ(ea.size(), eb.size());
    for (std::size_t i = 0; i < ea.size(); ++i) {
        CHECK_EQ(ea[i].expire_ns, eb[i].expire_ns);
        CHECK_EQ(ea[i].key, eb[i].key);
    }
    CHECK_EQ(ea.front().key, 0u);
}

// ----------------------------------------------------------------------------- ledger

KX_TEST(ledger_settle_conserves_cash_and_lots) {
    Ledger l;
    l.add_symbol(0);
    const AccountId buyer = l.open_account("alice", 1'000'000, {0});
    const AccountId seller = l.open_account("bob", 0, {100});
    CHECK_EQ(l.open_account("alice", 5, {5}), buyer);  // idempotent by name
    REQUIRE(l.reserve_cash(buyer, 10'100));
    CHECK(!l.reserve_cash(buyer, 1'000'000));  // over the limit: refused, nothing changes
    REQUIRE(l.reserve_qty(seller, 0, 10));
    CHECK(!l.reserve_qty(seller, 0, 91));
    l.settle(buyer, seller, 0, 10, 10'000, 30, 20, 10'100);
    const Account& b = l.account(buyer);
    const Account& s = l.account(seller);
    CHECK_EQ(b.cash, 1'000'000 - 10'030);
    CHECK_EQ(b.reserved_cash, 0);
    CHECK_EQ(b.positions[0].quantity, 10);
    CHECK_EQ(b.positions[0].cost_basis, 10'000);
    CHECK_EQ(s.cash, 10'000 - 20);
    CHECK_EQ(s.positions[0].quantity, 90);
    CHECK_EQ(s.positions[0].reserved, 0);
    CHECK_EQ(l.account(Ledger::kExchangeAccount).cash, 50);
    Cash total = 0;
    Qty lots = 0;
    for (const auto& a : l.accounts()) {
        total += a.cash;
        lots += a.positions[0].quantity;
    }
    CHECK_EQ(total, l.minted_cash());
    CHECK_EQ(lots, l.minted_qty(0));
}

KX_TEST(ledger_realized_pnl_uses_average_cost) {
    Ledger l;
    l.add_symbol(0);
    const AccountId a = l.open_account("a", 1'000'000, {0});
    const AccountId mm = l.open_account("mm", 1'000'000, {1'000});
    // a buys 10 @ 100 and 10 @ 120 -> average 110.
    l.reserve_qty(mm, 0, 20);
    l.reserve_cash(a, 2'200);
    l.settle(a, mm, 0, 10, 1'000, 0, 0, 1'000);
    l.settle(a, mm, 0, 10, 1'200, 0, 0, 1'200);
    // a sells 5 @ 130: P&L = 5 * (130 - 110) = 100.
    l.reserve_qty(a, 0, 5);
    l.reserve_cash(mm, 650);
    l.settle(mm, a, 0, 5, 650, 0, 0, 650);
    CHECK_EQ(l.account(a).positions[0].realized_pnl, 100);
    CHECK_EQ(l.account(a).positions[0].cost_basis, 1'650);
}
