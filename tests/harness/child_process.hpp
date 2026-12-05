#pragma once
// Helpers for tests that need a second process: the test binary re-launches itself with
// "--child <role> <args...>" (see KX_CHILD in kx_test.hpp).

#include "kx/win/process.hpp"

#include <string>
#include <vector>

namespace kx::test {

inline kx::win::Process spawn_child(const std::string& role, std::vector<std::string> args = {},
                                    kx::win::JobObject* job = nullptr) {
    kx::win::SpawnOptions opts;
    opts.executable = kx::win::current_executable_path();
    opts.args.push_back("--child");
    opts.args.push_back(role);
    opts.args.insert(opts.args.end(), args.begin(), args.end());
    opts.job = job;
    return kx::win::Process::spawn(opts);
}

// A name no other test run (or parallel ctest job) will use.
inline std::string unique_name(const std::string& base) {
    static int counter = 0;
    return base + "." + std::to_string(kx::win::current_pid()) + "." + std::to_string(++counter);
}

}  // namespace kx::test
