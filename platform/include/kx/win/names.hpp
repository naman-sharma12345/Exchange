#pragma once

#include <string>
#include <string_view>

namespace kx::win {

// Named kernel objects of every type share one namespace per session, so a section and an
// event both called "orders" would collide. Names are therefore tagged with their kind:
//   Local\KernelX.<kind>.<name>
// "Local\" keeps objects inside the user's logon session (no SeCreateGlobalPrivilege needed).
enum class ObjectKind { Section, Event, Semaphore, Mutex, Job };

std::string_view object_kind_tag(ObjectKind kind) noexcept;

// Throws std::invalid_argument for empty names or names containing '\' (namespace separator).
std::wstring object_name(ObjectKind kind, std::string_view name);

}  // namespace kx::win
