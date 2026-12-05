// Errors, strings, handles, clocks, object names, command-line quoting, system info.

#include "kx_test.hpp"

#include "kx/win/clock.hpp"
#include "kx/win/error.hpp"
#include "kx/win/handle.hpp"
#include "kx/win/names.hpp"
#include "kx/win/process.hpp"
#include "kx/win/sysinfo.hpp"

#include <shellapi.h>

#include <stdexcept>
#include <string>
#include <vector>

using namespace kx::win;

KX_TEST(error_message_names_the_code) {
    const std::string msg = format_error(ERROR_FILE_NOT_FOUND);
    CHECK(msg.find("(2)") != std::string::npos);
    CHECK(msg.size() > 5);
}

KX_TEST(throw_last_error_carries_code) {
    ::SetLastError(ERROR_ACCESS_DENIED);
    try {
        throw_last_error("probe");
    } catch (const Win32Error& e) {
        CHECK_EQ(e.code(), ERROR_ACCESS_DENIED);
        CHECK(std::string(e.what()).rfind("probe: ", 0) == 0);
        return;
    }
    CHECK(false);
}

KX_TEST(utf8_utf16_round_trip) {
    const std::string s = "KernelX \xE2\x82\xB9 \xC3\xA4 \xE6\x97\xA5\xE6\x9C\xAC";  // ₹ ä 日本
    CHECK_EQ(narrow(widen(s)), s);
    CHECK(widen("").empty());
    CHECK_THROWS_AS(widen(std::string("\xFF\xFE bad")), Win32Error);
}

KX_TEST(unique_handle_closes_and_moves) {
    HANDLE raw = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    REQUIRE(raw != nullptr);
    UniqueHandle a(raw);
    CHECK(static_cast<bool>(a));
    UniqueHandle b(std::move(a));
    CHECK(!a);
    CHECK_EQ(b.get(), raw);
    b.reset();
    DWORD flags = 0;
    CHECK(!::GetHandleInformation(raw, &flags));  // closed

    UniqueHandle invalid(INVALID_HANDLE_VALUE);
    CHECK(!invalid);  // INVALID_HANDLE_VALUE is normalized to "empty"
}

KX_TEST(qpc_to_ns_has_no_overflow) {
    // 10 MHz QPC after ~58 years of uptime would overflow ticks * 1e9 in 64 bits.
    constexpr std::int64_t freq = 10'000'000;
    constexpr std::int64_t ticks = 18'000'000'000'000'000;
    CHECK_EQ(qpc_to_ns(ticks, freq), 1'800'000'000'000'000'000ULL);
    CHECK_EQ(qpc_to_ns(1, freq), 100ULL);
    CHECK_EQ(qpc_to_ns(3, 3'000'000'000), 1ULL);
}

KX_TEST(clock_is_monotonic_and_sane) {
    CHECK(qpc_frequency() > 0);
    std::uint64_t prev = now_ns();
    for (int i = 0; i < 100'000; ++i) {
        const std::uint64_t t = now_ns();
        REQUIRE(t >= prev);
        prev = t;
    }
    Stopwatch sw;
    ::Sleep(20);
    CHECK(sw.elapsed_ms() >= 15.0);
    CHECK(sw.elapsed_ms() < 2000.0);

    // Wall clock: after 2025-01-01 and before 2100-01-01.
    const std::uint64_t wall = wall_clock_ns();
    CHECK(wall > 1'735'689'600ULL * 1'000'000'000ULL);
    CHECK(wall < 4'102'444'800ULL * 1'000'000'000ULL);
}

KX_TEST(object_names_are_kind_tagged) {
    CHECK(object_name(ObjectKind::Section, "orders") == L"Local\\KernelX.sec.orders");
    CHECK(object_name(ObjectKind::Event, "orders") == L"Local\\KernelX.evt.orders");
    CHECK_THROWS_AS(object_name(ObjectKind::Event, ""), std::invalid_argument);
    CHECK_THROWS_AS(object_name(ObjectKind::Event, "a\\b"), std::invalid_argument);
}

KX_TEST(command_line_quoting_round_trips) {
    const std::vector<std::vector<std::string>> cases = {
        {"simple", "two words", ""},
        {"quote\"inside", "trailing\\", "both\\\" mixed", "C:\\Program Files\\x\\"},
        {"\\\\server\\share", "tab\there", "a\\\\\"b"},
    };
    for (const auto& args : cases) {
        const std::wstring cmd = build_command_line(L"C:\\kx\\tool.exe", args);
        int argc = 0;
        LPWSTR* argv = ::CommandLineToArgvW(cmd.c_str(), &argc);
        REQUIRE(argv != nullptr);
        REQUIRE_EQ(argc, static_cast<int>(args.size() + 1));
        CHECK(std::wstring(argv[0]) == L"C:\\kx\\tool.exe");
        for (std::size_t i = 0; i < args.size(); ++i) {
            CHECK_EQ(narrow(argv[i + 1]), args[i]);
        }
        ::LocalFree(argv);
    }
}

KX_TEST(system_info_is_populated) {
    const SystemInfo s = query_system_info();
    CHECK(s.logical_cpus > 0);
    CHECK(s.physical_cores > 0);
    CHECK(s.physical_cores <= s.logical_cpus);
    CHECK_EQ(s.page_size, 4096u);
    CHECK_EQ(s.allocation_granularity, 65536u);
    CHECK(s.total_physical_memory > 0);
    CHECK(!s.cpu_brand.empty());
    CHECK(s.windows_version.rfind("10.", 0) == 0);
}
