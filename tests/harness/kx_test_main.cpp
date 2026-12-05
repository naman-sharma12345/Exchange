#include "kx_test.hpp"

#include <chrono>
#include <cstdio>
#include <exception>
#include <string>
#include <vector>

namespace kx::test {

namespace {

int g_failures_in_test = 0;

std::string_view short_file(std::string_view path) {
    const auto pos = path.find_last_of("/\\");
    return pos == std::string_view::npos ? path : path.substr(pos + 1);
}

int run_child(const std::vector<std::string>& argv) {
    // argv: <role> <args...>
    if (argv.empty()) {
        std::fprintf(stderr, "--child needs a role\n");
        return 90;
    }
    for (const auto& c : child_registry()) {
        if (c.role == argv[0]) {
            try {
                return c.fn(std::vector<std::string>(argv.begin() + 1, argv.end()));
            } catch (const std::exception& e) {
                std::fprintf(stderr, "child %s threw: %s\n", argv[0].c_str(), e.what());
                return 91;
            }
        }
    }
    std::fprintf(stderr, "unknown child role: %s\n", argv[0].c_str());
    return 92;
}

}  // namespace

void record_failure(std::string_view file, int line, std::string_view message) {
    ++g_failures_in_test;
    std::printf("    FAIL %.*s:%d\n      %.*s\n", static_cast<int>(short_file(file).size()), short_file(file).data(),
                line, static_cast<int>(message.size()), message.data());
    std::fflush(stdout);
}

}  // namespace kx::test

int main(int argc, char** argv) {
    using namespace kx::test;

    std::vector<std::string> args(argv + 1, argv + argc);
    if (!args.empty() && args[0] == "--child") {
        return run_child(std::vector<std::string>(args.begin() + 1, args.end()));
    }

    const std::string filter = args.empty() ? std::string{} : args[0];
    int passed = 0;
    int failed = 0;
    int skipped = 0;

    const auto suite_start = std::chrono::steady_clock::now();
    for (const auto& t : registry()) {
        if (!filter.empty() && t.name.find(filter) == std::string_view::npos) {
            ++skipped;
            continue;
        }
        g_failures_in_test = 0;
        const auto start = std::chrono::steady_clock::now();
        try {
            t.fn();
        } catch (const RequireFailed&) {
            // already recorded
        } catch (const std::exception& e) {
            record_failure(t.file, t.line, std::string("uncaught exception: ") + e.what());
        } catch (...) {
            record_failure(t.file, t.line, "uncaught non-standard exception");
        }
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (g_failures_in_test == 0) {
            ++passed;
            std::printf("  ok   %-48.*s %8.2f ms\n", static_cast<int>(t.name.size()), t.name.data(), ms);
        } else {
            ++failed;
            std::printf("  FAIL %-48.*s %8.2f ms\n", static_cast<int>(t.name.size()), t.name.data(), ms);
        }
        std::fflush(stdout);
    }
    const double total_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - suite_start).count();
    std::printf("\n%d passed, %d failed, %d filtered out (%.1f ms)\n", passed, failed, skipped, total_ms);
    return failed == 0 ? 0 : 1;
}
