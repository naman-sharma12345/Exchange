// Process spawning and Job Objects: the isolation and kill-switch primitives behind the
// supervisor and cancel-on-death.

#include "child_process.hpp"
#include "kx_test.hpp"

#include "kx/win/clock.hpp"
#include "kx/win/error.hpp"
#include "kx/win/iocp.hpp"
#include "kx/win/job.hpp"
#include "kx/win/process.hpp"

#include <set>
#include <vector>

using namespace kx::win;

KX_CHILD(exit_with) {
    return std::stoi(args.at(0));
}

KX_CHILD(sleeper) {
    ::Sleep(60'000);
    return 0;
}

KX_CHILD(allocate_mb) {
    // Commit (and touch) N MiB. Exit 0 on success, 3 if the OS refused.
    const std::size_t bytes = std::stoull(args.at(0)) * 1024 * 1024;
    void* p = ::VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (p == nullptr) {
        return 3;
    }
    auto* b = static_cast<volatile std::uint8_t*>(p);
    for (std::size_t i = 0; i < bytes; i += 4096) {
        b[i] = 1;
    }
    return 0;
}

KX_TEST(spawned_child_returns_exit_code) {
    Process p = kx::test::spawn_child("exit_with", {"17"});
    CHECK(p.pid() != 0);
    REQUIRE(p.wait(10'000));
    CHECK_EQ(p.exit_code().value_or(0), 17u);
}

KX_TEST(running_process_has_no_exit_code) {
    Process p = kx::test::spawn_child("sleeper");
    CHECK(!p.exit_code().has_value());
    p.terminate(5);
    REQUIRE(p.wait(10'000));
    CHECK_EQ(p.exit_code().value_or(0), 5u);
}

KX_TEST(suspended_child_runs_only_after_resume) {
    SpawnOptions opts;
    opts.executable = current_executable_path();
    opts.args = {"--child", "exit_with", "4"};
    opts.suspended = true;
    Process p = Process::spawn(opts);
    CHECK(!p.wait(100));
    p.resume();
    REQUIRE(p.wait(10'000));
    CHECK_EQ(p.exit_code().value_or(0), 4u);
}

KX_TEST(spawn_missing_executable_throws) {
    SpawnOptions opts;
    opts.executable = "C:\\definitely\\not\\here\\kx.exe";
    CHECK_THROWS_AS(Process::spawn(opts), Win32Error);
}

KX_TEST(child_is_inside_job_from_the_start) {
    JobObject job = JobObject::create();
    job.set_limits({});
    Process p = kx::test::spawn_child("sleeper", {}, &job);
    CHECK(job.contains(p.native()));
    const JobAccounting a = job.accounting();
    CHECK_EQ(a.active_processes, 1u);
    CHECK_EQ(a.total_processes, 1u);

    // Kill switch: one call ends every process in the job.
    job.terminate(77);
    REQUIRE(p.wait(10'000));
    CHECK_EQ(p.exit_code().value_or(0), 77u);
}

KX_TEST(closing_job_kills_members) {
    Process p;
    {
        JobObject job = JobObject::create();
        JobLimits limits;
        limits.kill_on_close = true;
        job.set_limits(limits);
        p = kx::test::spawn_child("sleeper", {}, &job);
        CHECK(!p.wait(50));
    }  // last job handle closed here -> the kernel kills the sleeper (no orphans)
    CHECK(p.wait(10'000));
}

KX_TEST(job_memory_quota_is_enforced) {
    JobObject job = JobObject::create();
    JobLimits limits;
    limits.process_memory = 64ull * 1024 * 1024;
    job.set_limits(limits);

    Process small = kx::test::spawn_child("allocate_mb", {"16"}, &job);
    REQUIRE(small.wait(30'000));
    CHECK_EQ(small.exit_code().value_or(99), 0u);

    Process big = kx::test::spawn_child("allocate_mb", {"256"}, &job);
    REQUIRE(big.wait(30'000));
    CHECK_EQ(big.exit_code().value_or(99), 3u);  // the OS refused the commit
}

KX_TEST(job_reports_process_exits_to_completion_port) {
    CompletionPort port = CompletionPort::create(1);
    JobObject job = JobObject::create();
    job.associate_completion_port(port, 0xC0DE);
    job.set_limits({});

    Process p = kx::test::spawn_child("exit_with", {"0"}, &job);
    REQUIRE(p.wait(10'000));

    std::set<std::uint32_t> seen;
    Stopwatch sw;
    while (sw.elapsed_ms() < 5000 && !seen.contains(static_cast<std::uint32_t>(JobMessage::ActiveProcessZero))) {
        auto c = port.get(500);
        if (!c) {
            continue;
        }
        CHECK_EQ(c->key, 0xC0DEu);
        seen.insert(c->bytes);  // the message id arrives in the "bytes transferred" field
        if (c->bytes == static_cast<std::uint32_t>(JobMessage::NewProcess) ||
            c->bytes == static_cast<std::uint32_t>(JobMessage::ExitProcess)) {
            CHECK_EQ(reinterpret_cast<ULONG_PTR>(c->overlapped), static_cast<ULONG_PTR>(p.pid()));
        }
    }
    CHECK(seen.contains(static_cast<std::uint32_t>(JobMessage::NewProcess)));
    CHECK(seen.contains(static_cast<std::uint32_t>(JobMessage::ExitProcess)));
    CHECK(seen.contains(static_cast<std::uint32_t>(JobMessage::ActiveProcessZero)));
}

KX_TEST(job_cpu_rate_rejects_bad_values) {
    JobObject job = JobObject::create();
    JobLimits limits;
    limits.cpu_rate_percent = 0;
    CHECK_THROWS_AS(job.set_limits(limits), std::invalid_argument);
    limits.cpu_rate_percent = 25;
    CHECK_NOTHROW(job.set_limits(limits));
}
