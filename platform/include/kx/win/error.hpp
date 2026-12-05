#pragma once

#include <stdexcept>
#include <string>
#include <string_view>

namespace kx::win {

// A failed Win32 call: carries the GetLastError() code and the system's message for it.
class Win32Error : public std::runtime_error {
public:
    Win32Error(std::string_view what, unsigned long code);
    unsigned long code() const noexcept { return code_; }

private:
    unsigned long code_;
};

// "The system cannot find the file specified. (2)"
std::string format_error(unsigned long code);

[[noreturn]] void throw_error(std::string_view what, unsigned long code);
[[noreturn]] void throw_last_error(std::string_view what);

// UTF-8 <-> UTF-16 (Win32 W APIs). Invalid input throws Win32Error.
std::wstring widen(std::string_view utf8);
std::string narrow(std::wstring_view wide);

}  // namespace kx::win
