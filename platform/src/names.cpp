#include "kx/win/names.hpp"

#include "kx/win/error.hpp"

#include <stdexcept>

namespace kx::win {

std::string_view object_kind_tag(ObjectKind kind) noexcept {
    switch (kind) {
        case ObjectKind::Section:
            return "sec";
        case ObjectKind::Event:
            return "evt";
        case ObjectKind::Semaphore:
            return "sem";
        case ObjectKind::Mutex:
            return "mtx";
        case ObjectKind::Job:
            return "job";
    }
    return "obj";
}

std::wstring object_name(ObjectKind kind, std::string_view name) {
    if (name.empty() || name.size() > 200) {
        throw std::invalid_argument("kernel object name must be 1..200 characters");
    }
    if (name.find('\\') != std::string_view::npos) {
        throw std::invalid_argument("kernel object name must not contain '\\'");
    }
    std::string full = "Local\\KernelX.";
    full += object_kind_tag(kind);
    full += '.';
    full += name;
    return widen(full);
}

}  // namespace kx::win
