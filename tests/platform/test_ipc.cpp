// Shared memory, kernel events/semaphores, futex waits and completion ports, including the
// cross-process cases the exchange depends on.

#include "child_process.hpp"
#include "kx_test.hpp"

#include "kx/win/clock.hpp"
#include "kx/win/error.hpp"
#include "kx/win/iocp.hpp"
#include "kx/win/shared_section.hpp"
#include "kx/win/sync.hpp"

#include <array>
#include <atomic>
#include <cstring>
#include <thread>

using namespace kx::win;

namespace {

// Layout shared between the test and its child process.
struct SharedBlock {
    std::atomic<std::uint32_t> writer_pid;
    std::atomic<std::uint64_t> counter;
    std::uint8_t payload[4096];
};

}  // namespace

KX_TEST(section_create_open_share_memory) {
    const std::string name = kx::test::unique_name("sec");
    SharedSection a = SharedSection::create(name, 10'000);
    CHECK(a.created());
    CHECK(a.size() >= 10'000);
    CHECK_EQ(a.size() % 4096, 0u);
    // Pagefile-backed sections start zeroed.
    const auto* bytes = a.as<const std::uint8_t>();
    bool all_zero = true;
    for (std::size_t i = 0; i < 10'000; ++i) {
        all_zero = all_zero && bytes[i] == 0;
    }
    CHECK(all_zero);

    SharedSection b = SharedSection::open(name);
    CHECK(!b.created());
    CHECK(a.data() != b.data());  // two views...
    std::memcpy(a.data(), "kernelx", 8);
    CHECK(std::memcmp(b.data(), "kernelx", 8) == 0);  // ...of the same physical pages

    SharedSection c = SharedSection::create_or_open(name, 10'000);
    CHECK(!c.created());
}

KX_TEST(section_errors_are_precise) {
    const std::string name = kx::test::unique_name("sec");
    SharedSection a = SharedSection::create(name, 4096);
    try {
        (void)SharedSection::create(name, 4096);
        CHECK(false);
    } catch (const Win32Error& e) {
        CHECK_EQ(e.code(), ERROR_ALREADY_EXISTS);
    }
    try {
        (void)SharedSection::open(kx::test::unique_name("missing"));
        CHECK(false);
    } catch (const Win32Error& e) {
        CHECK_EQ(e.code(), ERROR_FILE_NOT_FOUND);
    }
    // Attaching with a larger size than the existing section must not silently overrun.
    CHECK_THROWS_AS(SharedSection::create_or_open(name, 1 << 20), std::runtime_error);
}

KX_CHILD(section_writer) {
    // args: <section> <ready-event> <iterations>
    SharedSection sec = SharedSection::open(args.at(0));
    Event ready = Event::open(args.at(1));
    auto* block = sec.as<SharedBlock>();
    for (std::size_t i = 0; i < sizeof(block->payload); ++i) {
        block->payload[i] = static_cast<std::uint8_t>(i * 7);
    }
    const std::uint64_t n = std::stoull(args.at(2));
    for (std::uint64_t i = 0; i < n; ++i) {
        block->counter.fetch_add(1, std::memory_order_relaxed);
    }
    block->writer_pid.store(current_pid(), std::memory_order_release);
    ready.set();
    return 0;
}

KX_TEST(section_and_event_work_across_processes) {
    const std::string sec_name = kx::test::unique_name("xproc");
    const std::string evt_name = kx::test::unique_name("xproc.ready");
    SharedSection sec = SharedSection::create(sec_name, sizeof(SharedBlock));
    Event ready = Event::create(ResetMode::Manual, false, evt_name);

    Process child = kx::test::spawn_child("section_writer", {sec_name, evt_name, "100000"});
    REQUIRE(ready.wait(10'000));
    REQUIRE(child.wait(10'000));
    CHECK_EQ(child.exit_code().value_or(999), 0u);

    const auto* block = sec.as<SharedBlock>();
    CHECK_EQ(block->writer_pid.load(std::memory_order_acquire), child.pid());
    CHECK_EQ(block->counter.load(), 100'000u);
    bool pattern_ok = true;
    for (std::size_t i = 0; i < sizeof(block->payload); ++i) {
        pattern_ok = pattern_ok && block->payload[i] == static_cast<std::uint8_t>(i * 7);
    }
    CHECK(pattern_ok);
}

KX_TEST(event_auto_and_manual_reset) {
    Event automatic = Event::create(ResetMode::Auto, false);
    CHECK(!automatic.wait(0));
    automatic.set();
    CHECK(automatic.wait(0));
    CHECK(!automatic.wait(0));  // consumed by the first wait

    Event manual = Event::create(ResetMode::Manual, true);
    CHECK(manual.wait(0));
    CHECK(manual.wait(0));  // stays set
    manual.reset();
    CHECK(!manual.wait(0));
}

KX_TEST(semaphore_counts) {
    Semaphore s = Semaphore::create(0, 3);
    CHECK(!s.wait(0));
    CHECK_EQ(s.release(2), 0);
    CHECK(s.wait(0));
    CHECK(s.wait(0));
    CHECK(!s.wait(0));
    CHECK_THROWS_AS(Semaphore::create(4, 3), std::invalid_argument);
}

KX_TEST(wait_any_reports_index_and_timeout) {
    Event e0 = Event::create(ResetMode::Manual, false);
    Event e1 = Event::create(ResetMode::Manual, false);
    const std::array<HANDLE, 2> hs{e0.native(), e1.native()};
    CHECK(!wait_any(hs, 0).has_value());
    e1.set();
    CHECK_EQ(wait_any(hs, 0).value_or(99), 1u);
}

KX_TEST(wait_on_address_wakes_and_times_out) {
    std::atomic<std::uint32_t> word{0};
    Stopwatch sw;
    CHECK(!wait_on_address(word, 0, 20));  // value unchanged -> times out
    CHECK(sw.elapsed_ms() >= 10.0);

    std::atomic<bool> woke{false};
    std::thread waiter([&] {
        while (word.load() == 0) {
            wait_on_address(word, 0, 5'000);
        }
        woke = true;
    });
    ::Sleep(10);
    word.store(1);
    wake_all(word);
    waiter.join();
    CHECK(woke.load());

    // A mismatching expected value returns immediately.
    sw.restart();
    CHECK(wait_on_address(word, 0, 5'000));
    CHECK(sw.elapsed_ms() < 1000.0);
}

KX_TEST(completion_port_post_get_and_batch) {
    CompletionPort port = CompletionPort::create();
    CHECK(!port.get(0).has_value());

    port.post(42, 7);
    auto c = port.get(1000);
    REQUIRE(c.has_value());
    CHECK_EQ(c->key, 42u);
    CHECK_EQ(c->bytes, 7u);
    CHECK(c->ok);

    for (ULONG_PTR k = 1; k <= 5; ++k) {
        port.post(k);
    }
    std::array<OVERLAPPED_ENTRY, 16> entries{};
    const std::size_t n = port.get_many(entries, 1000);
    CHECK_EQ(n, 5u);
    CHECK_EQ(port.get_many(entries, 0), 0u);
}

KX_TEST(completion_port_feeds_worker_threads) {
    CompletionPort port = CompletionPort::create(2);
    constexpr int kItems = 10'000;
    std::atomic<int> done{0};
    std::vector<std::thread> workers;
    for (int w = 0; w < 4; ++w) {
        workers.emplace_back([&] {
            for (;;) {
                auto c = port.get(5'000);
                if (!c || c->key == 0) {
                    return;  // key 0 = stop
                }
                done.fetch_add(1);
            }
        });
    }
    for (int i = 0; i < kItems; ++i) {
        port.post(1);
    }
    for (int w = 0; w < 4; ++w) {
        port.post(0);
    }
    for (auto& t : workers) {
        t.join();
    }
    CHECK_EQ(done.load(), kItems);
}
