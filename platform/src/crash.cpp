#include "kx/win/crash.hpp"

#include "kx/win/win.hpp"

#include <dbghelp.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>

namespace kx::win {

namespace {

wchar_t g_dir[MAX_PATH]{};
wchar_t g_name[64]{};

void write_dump(EXCEPTION_POINTERS* ep) noexcept {
    SYSTEMTIME t{};
    ::GetLocalTime(&t);
    wchar_t path[MAX_PATH * 2]{};
    std::swprintf(path, MAX_PATH * 2, L"%ls/%ls-%lu-%04u%02u%02u-%02u%02u%02u.dmp", g_dir, g_name,
                  ::GetCurrentProcessId(), t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    HANDLE f = ::CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        return;
    }
    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId = ::GetCurrentThreadId();
    mei.ExceptionPointers = ep;
    mei.ClientPointers = FALSE;
    const auto type = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory |
                                                 MiniDumpWithDataSegs);
    ::MiniDumpWriteDump(::GetCurrentProcess(), ::GetCurrentProcessId(), f, type, ep != nullptr ? &mei : nullptr,
                        nullptr, nullptr);
    ::CloseHandle(f);
    std::fwprintf(stderr, L"crash: minidump written to %ls\n", path);
}

LONG WINAPI on_unhandled(EXCEPTION_POINTERS* ep) {
    write_dump(ep);
    return EXCEPTION_EXECUTE_HANDLER;  // terminate without the WER dialog
}

}  // namespace

void install_crash_handler(const std::filesystem::path& dump_dir, std::string_view process_name) {
    std::error_code ec;
    std::filesystem::create_directories(dump_dir, ec);
    const std::wstring d = std::filesystem::absolute(dump_dir, ec).wstring();
    wcsncpy_s(g_dir, d.c_str(), _TRUNCATE);
    const std::wstring n(process_name.begin(), process_name.end());
    wcsncpy_s(g_name, n.c_str(), _TRUNCATE);
    ::SetUnhandledExceptionFilter(&on_unhandled);
    std::set_terminate([] {
        write_dump(nullptr);
        std::_Exit(3);
    });
}

}  // namespace kx::win
