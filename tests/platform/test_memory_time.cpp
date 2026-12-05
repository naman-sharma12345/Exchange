// Virtual memory reservations, high-resolution timers, thread placement, shutdown signal.

#include "kx_test.hpp"

#include "kx/win/clock.hpp"
#include "kx/win/shutdown.hpp"
#include "kx/win/thread.hpp"
#include "kx/win/timer.hpp"
#include "kx/win/virtual_memory.hpp"

#include <stdexcept>
#include <thread>

using namespace kx::win;

KX_TEST(reservation_commits_on_demand) {
    constexpr std::size_t kReserve = 64ull * 1024 * 1024;
    VirtualReservation r = VirtualReservation::reserve(kReserve);
    CHECK(r.base() != nullptr);
    CHECK_EQ(r.page_size(), 4096u);
    CHECK(!r.is_committed(0));
    CHECK(!r.is_committed(kReserve - 1));

    const std::size_t off = 10 * 1024 * 1024 + 100;  // middle of some page
    r.commit(off, 1);
    CHECK(r.is_committed(off));
    CHECK(r.is_committed(off - 100));      // whole page committed
    CHECK(!r.is_committed(off + 8192));    // ...and only that page
    r.base()[off] = std::byte{0x5A};
    r.commit(off, 1);                      // re-commit keeps contents
    CHECK(r.base()[off] == std::byte{0x5A});

    r.decommit(off, 1);
    CHECK(!r.is_committed(off));
    r.commit(off, 1);
    CHECK(r.base()[off] == std::byte{0});  // fresh zero page after decommit

    CHECK_THROWS_AS(r.commit(kReserve, 1), std::out_of_range);
    CHECK_THROWS_AS(r.commit(kReserve - 10, 20), std::out_of_range);
}

KX_TEST(reservation_moves_and_releases) {
    VirtualReservation a = VirtualReservation::reserve(1 << 20);
    std::byte* base = a.base();
    VirtualReservation b(std::move(a));
    CHECK(a.base() == nullptr);
    CHECK(b.base() == base);
    b = VirtualReservation{};
    MEMORY_BASIC_INFORMATION mbi{};
    ::VirtualQuery(base, &mbi, sizeof(mbi));
    CHECK_EQ(mbi.State, static_cast<DWORD>(MEM_FREE));  // released back to the OS
}

KX_TEST(high_res_timer_fires_after_delay) {
    HighResTimer t = HighResTimer::create();
    Stopwatch sw;
    t.arm_after_ns(3'000'000);  // 3 ms
    REQUIRE(t.wait(2'000));
    const double ms = sw.elapsed_ms();
    CHECK(ms >= 2.9);
    CHECK(ms < 500.0);

    t.arm_after_ns(50'000'000);
    t.cancel();
    CHECK(!t.wait(80));  // cancelled timers never fire
}

KX_TEST(periodic_ticker_does_not_drift) {
    constexpr std::uint64_t kPeriod = 2'000'000;  // 2 ms
    constexpr int kTicks = 50;
    PeriodicTicker ticker(kPeriod);
    Stopwatch sw;
    std::uint64_t passed = 0;
    while (passed < kTicks) {
        passed += ticker.wait_next();
    }
    const double ms = sw.elapsed_ms();
    // Absolute deadlines: total time stays close to 100 ms however late single wakes are.
    CHECK(ms >= 98.0);
    CHECK(ms < 400.0);
    CHECK_EQ(ticker.ticks(), passed);
}

KX_TEST(thread_can_be_named_pinned_and_prioritized) {
    std::thread t([] {
        CHECK_NOTHROW(set_current_thread_name("kx-test-worker"));
        pin_current_thread(0);
        ::Sleep(1);  // let the scheduler move us
        CHECK_EQ(current_cpu(), 0u);
        CHECK_NOTHROW(set_current_thread_priority(ThreadPriority::AboveNormal));
        CHECK_NOTHROW(set_current_thread_priority(ThreadPriority::Normal));
        MmcssRegistration mmcss;  // may be inactive on some systems; must not throw
        (void)mmcss.active();
    });
    t.join();
    CHECK_THROWS_AS(pin_current_thread(64), std::out_of_range);
}

KX_TEST(shutdown_signal_can_be_requested) {
    ShutdownSignal& s = ShutdownSignal::instance();
    CHECK(&s == &ShutdownSignal::instance());
    CHECK(!s.requested());
    CHECK(!s.wait(0));
    s.request();
    CHECK(s.requested());
    CHECK(s.wait(0));
}
