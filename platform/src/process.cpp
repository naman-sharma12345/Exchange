#include "kx/win/process.hpp"

#include "kx/win/error.hpp"
#include "kx/win/job.hpp"

#include <memory>
#include <stdexcept>

namespace kx::win {

namespace {

// Quoting rules from "Everyone quotes command line arguments the wrong way" (MSDN blog):
// backslashes are literal unless they precede a quote; then each must be doubled.
void append_quoted(std::wstring& out, const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        out += arg;
        return;
    }
    out += L'"';
    for (auto it = arg.begin();; ++it) {
        std::size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (*it == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out += L'"';
        } else {
            out.append(backslashes, L'\\');
            out += *it;
        }
    }
    out += L'"';
}

// RAII for PROC_THREAD_ATTRIBUTE_LIST.
class AttributeList {
public:
    explicit AttributeList(DWORD count) {
        SIZE_T bytes = 0;
        ::InitializeProcThreadAttributeList(nullptr, count, 0, &bytes);
        storage_ = std::make_unique<std::byte[]>(bytes);
        list_ = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.get());
        if (!::InitializeProcThreadAttributeList(list_, count, 0, &bytes)) {
            throw_last_error("InitializeProcThreadAttributeList");
        }
    }
    ~AttributeList() { ::DeleteProcThreadAttributeList(list_); }
    AttributeList(const AttributeList&) = delete;
    AttributeList& operator=(const AttributeList&) = delete;

    void update(DWORD_PTR attribute, void* value, SIZE_T size) {
        if (!::UpdateProcThreadAttribute(list_, 0, attribute, value, size, nullptr, nullptr)) {
            throw_last_error("UpdateProcThreadAttribute");
        }
    }
    LPPROC_THREAD_ATTRIBUTE_LIST get() const noexcept { return list_; }

private:
    std::unique_ptr<std::byte[]> storage_;
    LPPROC_THREAD_ATTRIBUTE_LIST list_{nullptr};
};

}  // namespace

std::wstring build_command_line(const std::wstring& exe, const std::vector<std::string>& args) {
    std::wstring cmd;
    append_quoted(cmd, exe);
    for (const auto& a : args) {
        cmd += L' ';
        append_quoted(cmd, widen(a));
    }
    return cmd;
}

Process Process::spawn(const SpawnOptions& options) {
    if (options.executable.empty()) {
        throw std::invalid_argument("SpawnOptions.executable is empty");
    }
    const std::wstring exe = widen(options.executable);
    std::wstring cmd = build_command_line(exe, options.args);  // CreateProcessW may modify it
    const std::wstring cwd = widen(options.working_directory);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);

    UniqueHandle out;
    HANDLE inherit[1]{};
    if (!options.output_file.empty()) {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        const std::wstring path = widen(options.output_file);
        out.reset(::CreateFileW(path.c_str(), FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                &sa, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!out) {
            throw_last_error("CreateFile(" + options.output_file + ")");
        }
        inherit[0] = out.get();
        si.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = nullptr;
        si.StartupInfo.hStdOutput = out.get();
        si.StartupInfo.hStdError = out.get();
    }

    // PROC_THREAD_ATTRIBUTE_JOB_LIST puts the child in the job inside CreateProcess, so there
    // is no window where it runs outside the job (the classic create-suspended-then-assign race).
    HANDLE job_handle = nullptr;
    const DWORD attr_count = (options.job != nullptr ? 1u : 0u) + (out ? 1u : 0u);
    std::unique_ptr<AttributeList> attrs;
    DWORD flags = CREATE_UNICODE_ENVIRONMENT;
    if (attr_count > 0) {
        attrs = std::make_unique<AttributeList>(attr_count);
        if (options.job != nullptr) {
            job_handle = options.job->native();
            attrs->update(PROC_THREAD_ATTRIBUTE_JOB_LIST, &job_handle, sizeof(job_handle));
        }
        if (out) {
            attrs->update(PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit));
        }
        si.lpAttributeList = attrs->get();
        flags |= EXTENDED_STARTUPINFO_PRESENT;
    }
    if (options.suspended) {
        flags |= CREATE_SUSPENDED;
    }
    if (options.new_console) {
        flags |= CREATE_NEW_CONSOLE;
    } else if (options.no_window) {
        flags |= CREATE_NO_WINDOW;
    }

    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, out ? TRUE : FALSE, flags, nullptr,
                          cwd.empty() ? nullptr : cwd.c_str(), &si.StartupInfo, &pi)) {
        throw_last_error("CreateProcess(" + options.executable + ")");
    }

    Process p;
    p.process_.reset(pi.hProcess);
    p.main_thread_.reset(pi.hThread);
    p.pid_ = pi.dwProcessId;
    return p;
}

bool Process::wait(std::uint32_t timeout_ms) const {
    const DWORD rc = ::WaitForSingleObject(process_.get(), timeout_ms);
    if (rc == WAIT_OBJECT_0) {
        return true;
    }
    if (rc == WAIT_TIMEOUT) {
        return false;
    }
    throw_last_error("WaitForSingleObject(process)");
}

std::optional<std::uint32_t> Process::exit_code() const {
    // STILL_ACTIVE (259) is also a legal exit code, so check the handle state, not the code.
    if (!wait(0)) {
        return std::nullopt;
    }
    DWORD code = 0;
    if (!::GetExitCodeProcess(process_.get(), &code)) {
        throw_last_error("GetExitCodeProcess");
    }
    return code;
}

void Process::terminate(std::uint32_t exit_code) {
    if (!::TerminateProcess(process_.get(), exit_code)) {
        throw_last_error("TerminateProcess");
    }
}

void Process::resume() {
    if (::ResumeThread(main_thread_.get()) == static_cast<DWORD>(-1)) {
        throw_last_error("ResumeThread");
    }
}

std::string current_executable_path() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) {
            throw_last_error("GetModuleFileName");
        }
        if (n < buf.size()) {
            buf.resize(n);
            return narrow(buf);
        }
        buf.resize(buf.size() * 2);  // truncated: grow and retry
    }
}

std::uint32_t current_pid() noexcept {
    return ::GetCurrentProcessId();
}

}  // namespace kx::win
