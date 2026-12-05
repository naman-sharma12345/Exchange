#pragma once
// Crash capture: an unhandled SEH exception (access violation, ...) or std::terminate writes a
// minidump (dbghelp MiniDumpWriteDump) to <dir>/<name>-<pid>-<time>.dmp before the process
// dies, so a supervisor restart never loses the evidence. Open it in WinDbg / Visual Studio.

#include <filesystem>
#include <string_view>

namespace kx::win {

void install_crash_handler(const std::filesystem::path& dump_dir, std::string_view process_name);

}  // namespace kx::win
