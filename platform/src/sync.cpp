#include "kx/win/sync.hpp"

#include "kx/win/error.hpp"
#include "kx/win/names.hpp"

#include <stdexcept>
#include <string>

static_assert(sizeof(std::atomic<std::uint32_t>) == sizeof(std::uint32_t),
              "atomic<uint32_t> must have the same size as uint32_t for WaitOnAddress");

namespace kx::win {

namespace {

std::wstring optional_name(ObjectKind kind, std::string_view name) {
    return name.empty() ? std::wstring{} : object_name(kind, name);
}

const wchar_t* c_str_or_null(const std::wstring& s) noexcept {
    return s.empty() ? nullptr : s.c_str();
}

bool wait_handle(HANDLE h, std::uint32_t timeout_ms, const char* what) {
    const DWORD rc = ::WaitForSingleObject(h, timeout_ms);
    switch (rc) {
        case WAIT_OBJECT_0:
        case WAIT_ABANDONED:
            return true;
        case WAIT_TIMEOUT:
            return false;
        default:
            throw_last_error(what);
    }
}

}  // namespace

// ----------------------------------------------------------------------------- Event

Event Event::create(ResetMode mode, bool initially_set, std::string_view name) {
    const std::wstring wname = optional_name(ObjectKind::Event, name);
    HANDLE h = ::CreateEventW(nullptr, mode == ResetMode::Manual ? TRUE : FALSE, initially_set ? TRUE : FALSE,
                              c_str_or_null(wname));
    if (h == nullptr) {
        throw_last_error("CreateEvent(" + std::string(name) + ")");
    }
    return Event(h);
}

Event Event::open(std::string_view name) {
    const std::wstring wname = object_name(ObjectKind::Event, name);
    HANDLE h = ::OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, wname.c_str());
    if (h == nullptr) {
        throw_last_error("OpenEvent(" + std::string(name) + ")");
    }
    return Event(h);
}

void Event::set() {
    if (!::SetEvent(h_.get())) {
        throw_last_error("SetEvent");
    }
}

void Event::reset() {
    if (!::ResetEvent(h_.get())) {
        throw_last_error("ResetEvent");
    }
}

bool Event::wait(std::uint32_t timeout_ms) const {
    return wait_handle(h_.get(), timeout_ms, "WaitForSingleObject(event)");
}

// ----------------------------------------------------------------------------- Semaphore

Semaphore Semaphore::create(std::int32_t initial, std::int32_t maximum, std::string_view name) {
    if (initial < 0 || maximum <= 0 || initial > maximum) {
        throw std::invalid_argument("Semaphore: need 0 <= initial <= maximum, maximum > 0");
    }
    const std::wstring wname = optional_name(ObjectKind::Semaphore, name);
    HANDLE h = ::CreateSemaphoreW(nullptr, initial, maximum, c_str_or_null(wname));
    if (h == nullptr) {
        throw_last_error("CreateSemaphore(" + std::string(name) + ")");
    }
    return Semaphore(h);
}

Semaphore Semaphore::open(std::string_view name) {
    const std::wstring wname = object_name(ObjectKind::Semaphore, name);
    HANDLE h = ::OpenSemaphoreW(SEMAPHORE_MODIFY_STATE | SYNCHRONIZE, FALSE, wname.c_str());
    if (h == nullptr) {
        throw_last_error("OpenSemaphore(" + std::string(name) + ")");
    }
    return Semaphore(h);
}

std::int32_t Semaphore::release(std::int32_t count) {
    LONG previous = 0;
    if (!::ReleaseSemaphore(h_.get(), count, &previous)) {
        throw_last_error("ReleaseSemaphore");
    }
    return previous;
}

bool Semaphore::wait(std::uint32_t timeout_ms) const {
    return wait_handle(h_.get(), timeout_ms, "WaitForSingleObject(semaphore)");
}

// ----------------------------------------------------------------------------- wait_any

std::optional<std::size_t> wait_any(std::span<const HANDLE> handles, std::uint32_t timeout_ms) {
    if (handles.empty() || handles.size() > MAXIMUM_WAIT_OBJECTS) {
        throw std::invalid_argument("wait_any: need 1..64 handles");
    }
    const auto count = static_cast<DWORD>(handles.size());
    const DWORD rc = ::WaitForMultipleObjects(count, handles.data(), FALSE, timeout_ms);
    if (rc < WAIT_OBJECT_0 + count) {
        return static_cast<std::size_t>(rc - WAIT_OBJECT_0);
    }
    if (rc >= WAIT_ABANDONED_0 && rc < WAIT_ABANDONED_0 + count) {
        return static_cast<std::size_t>(rc - WAIT_ABANDONED_0);
    }
    if (rc == WAIT_TIMEOUT) {
        return std::nullopt;
    }
    throw_last_error("WaitForMultipleObjects");
}

// ----------------------------------------------------------------------------- futex

bool wait_on_address(const std::atomic<std::uint32_t>& word, std::uint32_t expected,
                     std::uint32_t timeout_ms) noexcept {
    // WaitOnAddress takes a non-const volatile pointer but never writes through it.
    auto* address = const_cast<std::atomic<std::uint32_t>*>(&word);
    if (::WaitOnAddress(address, &expected, sizeof(expected), timeout_ms)) {
        return true;
    }
    return ::GetLastError() != ERROR_TIMEOUT;
}

void wake_one(std::atomic<std::uint32_t>& word) noexcept {
    ::WakeByAddressSingle(&word);
}

void wake_all(std::atomic<std::uint32_t>& word) noexcept {
    ::WakeByAddressAll(&word);
}

}  // namespace kx::win
