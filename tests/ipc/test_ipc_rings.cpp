// Shared-memory transport tests: SPSC ring (threads and processes), seqlock, broadcast.

#include "child_process.hpp"
#include "kx/ipc/broadcast.hpp"
#include "kx/ipc/seqlock.hpp"
#include "kx/ipc/spsc_ring.hpp"
#include "kx/win/clock.hpp"
#include "kx/win/shared_section.hpp"
#include "kx_test.hpp"

#include <atomic>
#include <thread>
#include <vector>

using namespace kx::ipc;
using namespace kx::win;
using kx::schema::Slot;

namespace {

Slot numbered(std::uint64_t n) {
    Slot s{};
    s.header.seq = n;
    s.header.type = 1;
    for (std::size_t i = 0; i < sizeof(s.payload); ++i) {
        s.payload[i] = static_cast<std::uint8_t>(n + i);
    }
    return s;
}

bool check_numbered(const Slot& s, std::uint64_t n) {
    if (s.header.seq != n) {
        return false;
    }
    for (std::size_t i = 0; i < sizeof(s.payload); ++i) {
        if (s.payload[i] != static_cast<std::uint8_t>(n + i)) {
            return false;
        }
    }
    return true;
}

}  // namespace

KX_TEST(spsc_ring_single_thread_wraps_and_batches) {
    std::vector<std::byte> mem(SpscRing::bytes_for(8) + 64);
    void* aligned = reinterpret_cast<void*>((reinterpret_cast<std::uintptr_t>(mem.data()) + 63) & ~std::uintptr_t{63});
    SpscRing r(aligned, 8, true);
    std::uint64_t pushed = 0;
    std::uint64_t popped = 0;
    for (int round = 0; round < 100; ++round) {
        std::vector<Slot> batch;
        for (int i = 0; i < 5; ++i) {
            batch.push_back(numbered(pushed + static_cast<std::uint64_t>(i)));
        }
        const std::size_t n = r.try_push(batch);
        pushed += n;
        Slot out[3];
        const std::size_t m = r.try_pop(out);
        for (std::size_t i = 0; i < m; ++i) {
            REQUIRE(check_numbered(out[i], popped++));
        }
    }
    CHECK(r.header().full_events.load() > 0);  // the producer outran a small ring
    Slot s;
    while (r.try_pop(s)) {
        REQUIRE(check_numbered(s, popped++));
    }
    CHECK_EQ(popped, pushed);
    CHECK(r.empty());
    CHECK(r.header().high_water.load() <= 8);
}

KX_TEST(spsc_ring_two_threads_lose_and_reorder_nothing) {
    constexpr std::uint64_t kCount = 2'000'000;
    std::vector<std::byte> mem(SpscRing::bytes_for(1024) + 64);
    void* aligned = reinterpret_cast<void*>((reinterpret_cast<std::uintptr_t>(mem.data()) + 63) & ~std::uintptr_t{63});
    SpscRing prod(aligned, 1024, true);
    SpscRing cons(aligned, 1024, false);
    std::thread t([&] {
        std::uint64_t n = 0;
        Slot batch[16];
        while (n < kCount) {
            std::size_t k = 0;
            for (; k < 16 && n + k < kCount; ++k) {
                batch[k] = numbered(n + k);
            }
            n += prod.try_push(std::span<const Slot>(batch, k));
        }
    });
    std::uint64_t got = 0;
    bool ok = true;
    const Stopwatch sw;
    while (got < kCount && ok) {
        auto view = cons.peek(64);
        for (const Slot& s : view) {
            ok = ok && check_numbered(s, got++);
        }
        cons.release(view.size());
    }
    t.join();
    CHECK(ok);
    CHECK_EQ(got, kCount);
    const double secs = static_cast<double>(sw.elapsed_ns()) / 1e9;
    kx::test::describe_note("ring throughput: " + std::to_string(static_cast<long long>(static_cast<double>(kCount) / secs)) +
                  " msgs/s");
}

KX_CHILD(ring_producer) {
    // args: <section> <doorbell event> <count>
    SharedSection sec = SharedSection::open(args.at(0));
    Event bell = Event::open(args.at(1));
    SpscRing ring(sec.data(), 256, false);
    Doorbell door(&ring.header().consumer_waiting, std::move(bell));
    const std::uint64_t count = std::stoull(args.at(2));
    for (std::uint64_t n = 0; n < count;) {
        if (ring.try_push(numbered(n))) {
            ++n;
            if ((n & 31) == 0 || n == count) {
                door.ring();
            }
        } else {
            door.ring();
            std::this_thread::yield();
        }
    }
    door.ring();
    return 0;
}

KX_TEST(spsc_ring_across_processes_with_doorbell_sleeps) {
    const std::string sec_name = kx::test::unique_name("ring");
    const std::string evt_name = kx::test::unique_name("ring.bell");
    SharedSection sec = SharedSection::create(sec_name, SpscRing::bytes_for(256));
    SpscRing ring(sec.data(), 256, true);
    Event bell = Event::create(ResetMode::Auto, false, evt_name);
    constexpr std::uint64_t kCount = 200'000;
    Process child = kx::test::spawn_child("ring_producer", {sec_name, evt_name, std::to_string(kCount)});
    std::uint64_t got = 0;
    std::uint64_t sleeps = 0;
    bool ok = true;
    while (got < kCount && ok) {
        Slot buf[64];
        const std::size_t n = ring.try_pop(buf);
        for (std::size_t i = 0; i < n; ++i) {
            ok = ok && check_numbered(buf[i], got++);
        }
        if (n == 0) {
            ++sleeps;
            // park() may return false on a stale signal (a wake-up for data already consumed);
            // only a real 5 s silence counts as a lost wake-up.
            const Stopwatch parked;
            while (!park(ring.header().consumer_waiting, bell, 5'000, [&] { return !ring.empty(); })) {
                if (parked.elapsed_ms() > 5'000) {
                    ok = false;
                    break;
                }
            }
        }
    }
    REQUIRE(child.wait(10'000));
    CHECK_EQ(child.exit_code().value_or(999), 0u);
    CHECK(ok);
    CHECK_EQ(got, kCount);
    kx::test::describe_note("consumer parked " + std::to_string(sleeps) + " times");
}

namespace {

struct Payload {
    std::uint64_t words[32];
};

}  // namespace

KX_TEST(seqlock_readers_never_see_torn_writes) {
    auto lock = std::make_unique<Seqlock<Payload>>();
    std::atomic<bool> stop{false};
    std::thread writer([&] {
        Payload p{};
        for (std::uint64_t v = 1; !stop.load(std::memory_order_relaxed); ++v) {
            for (auto& w : p.words) {
                w = v;
            }
            lock->write(p);
            if ((v & 63) == 0) {
                std::this_thread::yield();
            }
        }
    });
    std::atomic<std::uint64_t> torn{0};
    std::atomic<std::uint64_t> reads{0};
    std::vector<std::thread> readers;
    for (int r = 0; r < 3; ++r) {
        readers.emplace_back([&] {
            Payload p{};
            for (int i = 0; i < 20'000; ++i) {
                if (lock->read(p)) {
                    reads.fetch_add(1, std::memory_order_relaxed);
                    for (const auto w : p.words) {
                        if (w != p.words[0]) {
                            torn.fetch_add(1, std::memory_order_relaxed);
                            break;
                        }
                    }
                }
            }
        });
    }
    for (auto& t : readers) {
        t.join();
    }
    stop = true;
    writer.join();
    CHECK_EQ(torn.load(), 0u);
    CHECK(reads.load() > 0);
    CHECK(lock->version() > 0);
}

KX_TEST(broadcast_delivers_in_order_and_reports_overruns) {
    const std::string inst = kx::test::unique_name("bc");
    std::vector<std::byte> mem(BroadcastWriter::bytes_for(64) + 64);
    void* aligned = reinterpret_cast<void*>((reinterpret_cast<std::uintptr_t>(mem.data()) + 63) & ~std::uintptr_t{63});
    BroadcastWriter w(aligned, 64, inst, true);
    BroadcastReader fast(aligned, inst);
    BroadcastReader slow(aligned, inst);
    std::uint64_t next_fast = 0;
    std::vector<Slot> buf(32);
    for (std::uint64_t n = 0; n < 1'000; n += 10) {
        std::vector<Slot> batch;
        for (std::uint64_t i = 0; i < 10; ++i) {
            batch.push_back(numbered(n + i));
        }
        w.publish(batch);
        w.wake();
        auto r = fast.poll(buf);
        CHECK_EQ(r.lost, 0u);
        for (std::size_t i = 0; i < r.count; ++i) {
            REQUIRE(check_numbered(buf[i], next_fast++));
        }
    }
    CHECK_EQ(next_fast, 1'000u);
    // The slow reader never polled: it lost all but the last 64 and is told exactly how many.
    std::uint64_t got = 0;
    std::uint64_t lost = 0;
    while (true) {
        auto r = slow.poll(buf);
        if (r.count == 0 && r.lost == 0) {
            break;
        }
        lost += r.lost;
        for (std::size_t i = 0; i < r.count; ++i) {
            REQUIRE(check_numbered(buf[i], 1'000 - 64 + got));
            ++got;
        }
    }
    CHECK_EQ(lost, 1'000u - 64u);
    CHECK_EQ(got, 64u);
}

KX_TEST(broadcast_reader_wakes_on_publish) {
    const std::string inst = kx::test::unique_name("bcw");
    std::vector<std::byte> mem(BroadcastWriter::bytes_for(64) + 64);
    void* aligned = reinterpret_cast<void*>((reinterpret_cast<std::uintptr_t>(mem.data()) + 63) & ~std::uintptr_t{63});
    BroadcastWriter w(aligned, 64, inst, true);
    BroadcastReader r(aligned, inst);
    std::thread pub([&] {
        ::Sleep(30);
        const Slot s = numbered(0);
        w.publish(std::span<const Slot>(&s, 1));
        w.wake();
    });
    const Stopwatch sw;
    CHECK(r.wait(5'000));
    pub.join();
    CHECK(sw.elapsed_ns() < 2'000'000'000ULL);  // woken by the event, not the timeout
    Slot s;
    CHECK_EQ(r.poll(std::span<Slot>(&s, 1)).count, 1u);
}
