#include "kx/win/error.hpp"

#include "kx/win/win.hpp"

#include <climits>

namespace kx::win {

namespace {

std::string build_message(std::string_view what, unsigned long code) {
    std::string msg(what);
    msg += ": ";
    msg += format_error(code);
    return msg;
}

int checked_int(std::size_t n) {
    if (n > static_cast<std::size_t>(INT_MAX)) {
        throw std::length_error("string too long for Win32 conversion");
    }
    return static_cast<int>(n);
}

}  // namespace

Win32Error::Win32Error(std::string_view what, unsigned long code)
    : std::runtime_error(build_message(what, code)), code_(code) {}

std::string format_error(unsigned long code) {
    wchar_t* buffer = nullptr;
    const DWORD len = ::FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, MAKELANGID(LANG_ENGLISH, SUBLANG_DEFAULT),
        reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);

    std::string text;
    if (len > 0 && buffer != nullptr) {
        std::wstring_view view(buffer, len);
        while (!view.empty() && (view.back() == L'\n' || view.back() == L'\r' || view.back() == L' ' ||
                                 view.back() == L'.')) {
            view.remove_suffix(1);
        }
        try {
            text = narrow(view);
        } catch (...) {
            text = "unknown error";
        }
    } else {
        text = "unknown error";
    }
    if (buffer != nullptr) {
        ::LocalFree(buffer);
    }
    return text + " (" + std::to_string(code) + ")";
}

void throw_error(std::string_view what, unsigned long code) {
    throw Win32Error(what, code);
}

void throw_last_error(std::string_view what) {
    throw Win32Error(what, ::GetLastError());
}

std::wstring widen(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int in_len = checked_int(utf8.size());
    const int out_len = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), in_len, nullptr, 0);
    if (out_len <= 0) {
        throw_last_error("MultiByteToWideChar");
    }
    std::wstring out(static_cast<std::size_t>(out_len), L'\0');
    ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), in_len, out.data(), out_len);
    return out;
}

std::string narrow(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int in_len = checked_int(wide.size());
    const int out_len =
        ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), in_len, nullptr, 0, nullptr, nullptr);
    if (out_len <= 0) {
        throw_last_error("WideCharToMultiByte");
    }
    std::string out(static_cast<std::size_t>(out_len), '\0');
    ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), in_len, out.data(), out_len, nullptr,
                          nullptr);
    return out;
}

}  // namespace kx::win
