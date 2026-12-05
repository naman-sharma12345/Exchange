#pragma once
// C++ side of schema/messages.def, generated at compile time by X-macro passes.
// Each pass defines every KX_* macro, includes the .def file, then undefines them.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>
#include <type_traits>

namespace kx::schema {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i64 = std::int64_t;

// ----------------------------------------------------------------------------- pass 1: constants + enums
#define KX_CONSTANT(Name, Value) inline constexpr u32 Name = Value;
#define KX_ENUM_BEGIN(Name, Under) enum class Name : Under {
#define KX_ENUM_VALUE(Enum, Name, Num) Name = Num,
#define KX_ENUM_END(Name) };
#define KX_STRUCT_BEGIN(Name)
#define KX_STRUCT_END(Name)
#define KX_MSG_BEGIN(Name, Id)
#define KX_MSG_END(Name)
#define KX_FIELD(Type, Name)
#define KX_STR(Name, N)
#define KX_PAD(Name, N)
#include "../../../messages.def"
#include "undef_macros.inc"

// ----------------------------------------------------------------------------- pass 2: MsgType
enum class MsgType : u16 {
    None = 0,
#define KX_CONSTANT(Name, Value)
#define KX_ENUM_BEGIN(Name, Under)
#define KX_ENUM_VALUE(Enum, Name, Num)
#define KX_ENUM_END(Name)
#define KX_STRUCT_BEGIN(Name)
#define KX_STRUCT_END(Name)
#define KX_MSG_BEGIN(Name, Id) Name = Id,
#define KX_MSG_END(Name)
#define KX_FIELD(Type, Name)
#define KX_STR(Name, N)
#define KX_PAD(Name, N)
#include "../../../messages.def"
#include "undef_macros.inc"
};

// ----------------------------------------------------------------------------- pass 3: structs
#define KX_CONSTANT(Name, Value)
#define KX_ENUM_BEGIN(Name, Under)
#define KX_ENUM_VALUE(Enum, Name, Num)
#define KX_ENUM_END(Name)
#define KX_STRUCT_BEGIN(Name) struct Name {
#define KX_STRUCT_END(Name) };
#define KX_MSG_BEGIN(Name, Id)                          \
    struct Name {                                       \
        static constexpr MsgType kType = MsgType::Name; \
        static constexpr std::string_view kName = #Name;
#define KX_MSG_END(Name) };
#define KX_FIELD(Type, Name) Type Name{};
#define KX_STR(Name, N) char Name[N]{};
#define KX_PAD(Name, N) u8 Name[N]{};
#include "../../../messages.def"
#include "undef_macros.inc"

// ----------------------------------------------------------------------------- pass 4: layout checks
// sizeof(T) must equal the sum of its declared fields: proves there are no hidden padding bytes.
#define KX_CONSTANT(Name, Value)
#define KX_ENUM_BEGIN(Name, Under)
#define KX_ENUM_VALUE(Enum, Name, Num)
#define KX_ENUM_END(Name)
#define KX_STRUCT_BEGIN(Name) static_assert(sizeof(Name) == (std::size_t{0}
#define KX_MSG_BEGIN(Name, Id) static_assert(sizeof(Name) == (std::size_t{0}
#define KX_FIELD(Type, Name) +sizeof(Type)
#define KX_STR(Name, N) +std::size_t{N}
#define KX_PAD(Name, N) +std::size_t{N}
#define KX_STRUCT_END(Name)                                                                \
    ), #Name " has implicit padding: reorder fields largest-first or add KX_PAD");          \
    static_assert(std::is_trivially_copyable_v<Name>, #Name " must be trivially copyable"); \
    static_assert(std::is_standard_layout_v<Name>, #Name " must be standard layout");
#define KX_MSG_END(Name) KX_STRUCT_END(Name)
#include "../../../messages.def"
#include "undef_macros.inc"

// ----------------------------------------------------------------------------- pass 5: field visitors
// visit_fields(msg, f) calls f("field_name", msg.field) for each field in declaration order
// (padding skipped; KX_STR fields are passed as char arrays).
#define KX_CONSTANT(Name, Value)
#define KX_ENUM_BEGIN(Name, Under)
#define KX_ENUM_VALUE(Enum, Name, Num)
#define KX_ENUM_END(Name)
#define KX_STRUCT_BEGIN(Name)                                 \
    template <class S, class F>                               \
        requires std::is_same_v<std::remove_cvref_t<S>, Name> \
    constexpr void visit_fields(S&& s, F&& f) {
#define KX_MSG_BEGIN(Name, Id) KX_STRUCT_BEGIN(Name)
#define KX_FIELD(Type, Name) f(std::string_view{#Name}, s.Name);
#define KX_STR(Name, N) f(std::string_view{#Name}, s.Name);
#define KX_PAD(Name, N)
#define KX_STRUCT_END(Name) }
#define KX_MSG_END(Name) }
#include "../../../messages.def"
#include "undef_macros.inc"

// ----------------------------------------------------------------------------- pass 6: enum names + parsing
#define KX_CONSTANT(Name, Value)
#define KX_ENUM_BEGIN(Name, Under)                     \
    constexpr std::string_view to_string(Name value) { \
        switch (value) {
#define KX_ENUM_VALUE(Enum, Name, Num) \
    case Enum::Name:                   \
        return #Name;
#define KX_ENUM_END(Name) \
    }                     \
    return "?";           \
    }
#define KX_STRUCT_BEGIN(Name)
#define KX_STRUCT_END(Name)
#define KX_MSG_BEGIN(Name, Id)
#define KX_MSG_END(Name)
#define KX_FIELD(Type, Name)
#define KX_STR(Name, N)
#define KX_PAD(Name, N)
#include "../../../messages.def"
#include "undef_macros.inc"

template <class E>
struct EnumTag {};

#define KX_CONSTANT(Name, Value)
#define KX_ENUM_BEGIN(Name, Under)                                                     \
    constexpr std::optional<Name> parse_enum(EnumTag<Name>, std::string_view text) {
#define KX_ENUM_VALUE(Enum, Name, Num) \
    if (text == #Name) {               \
        return Enum::Name;             \
    }
#define KX_ENUM_END(Name) \
    return std::nullopt;  \
    }
#define KX_STRUCT_BEGIN(Name)
#define KX_STRUCT_END(Name)
#define KX_MSG_BEGIN(Name, Id)
#define KX_MSG_END(Name)
#define KX_FIELD(Type, Name)
#define KX_STR(Name, N)
#define KX_PAD(Name, N)
#include "../../../messages.def"
#include "undef_macros.inc"

template <class E>
constexpr std::optional<E> parse_enum(std::string_view text) {
    return parse_enum(EnumTag<E>{}, text);
}

// ----------------------------------------------------------------------------- pass 7: MsgType info
struct MsgInfo {
    MsgType type;
    std::string_view name;
    std::size_t size;
};

inline constexpr MsgInfo kMessages[] = {
#define KX_CONSTANT(Name, Value)
#define KX_ENUM_BEGIN(Name, Under)
#define KX_ENUM_VALUE(Enum, Name, Num)
#define KX_ENUM_END(Name)
#define KX_STRUCT_BEGIN(Name)
#define KX_STRUCT_END(Name)
#define KX_MSG_BEGIN(Name, Id) MsgInfo{MsgType::Name, #Name, sizeof(Name)},
#define KX_MSG_END(Name)
#define KX_FIELD(Type, Name)
#define KX_STR(Name, N)
#define KX_PAD(Name, N)
#include "../../../messages.def"
#include "undef_macros.inc"
};

constexpr const MsgInfo* find_message(MsgType type) {
    for (const auto& m : kMessages) {
        if (m.type == type) {
            return &m;
        }
    }
    return nullptr;
}

constexpr std::string_view to_string(MsgType type) {
    const MsgInfo* m = find_message(type);
    return m ? m->name : std::string_view{"?"};
}

constexpr std::size_t max_message_size() {
    std::size_t largest = 0;
    for (const auto& m : kMessages) {
        largest = m.size > largest ? m.size : largest;
    }
    return largest;
}

// Unique ids: two messages may not share an id.
constexpr bool message_ids_unique() {
    for (std::size_t i = 0; i < std::size(kMessages); ++i) {
        for (std::size_t j = i + 1; j < std::size(kMessages); ++j) {
            if (kMessages[i].type == kMessages[j].type) {
                return false;
            }
        }
    }
    return true;
}
static_assert(message_ids_unique(), "duplicate message id in messages.def");

// ----------------------------------------------------------------------------- slots

// Ring slots and journal payloads: header + payload, exactly two cache lines.
inline constexpr std::size_t kMaxPayload = 104;
inline constexpr std::size_t kSlotSize = 128;
static_assert(sizeof(MessageHeader) == 24);
static_assert(max_message_size() <= kMaxPayload, "a message no longer fits in one ring slot");

struct alignas(64) Slot {
    MessageHeader header;
    u8 payload[kMaxPayload];

    MsgType type() const noexcept { return static_cast<MsgType>(header.type); }

    template <class T>
    const T* as() const noexcept {
        static_assert(sizeof(T) <= kMaxPayload);
        if (header.type != static_cast<u16>(T::kType) || header.length != sizeof(T)) {
            return nullptr;
        }
        return reinterpret_cast<const T*>(payload);
    }

    template <class T>
    T get() const noexcept {
        T out{};
        std::memcpy(&out, payload, sizeof(T));
        return out;
    }
};
static_assert(sizeof(Slot) == kSlotSize);
static_assert(std::is_trivially_copyable_v<Slot>);

template <class T>
Slot make_slot(const T& msg, u32 session_id = 0) noexcept {
    static_assert(sizeof(T) <= kMaxPayload);
    Slot s{};
    s.header.type = static_cast<u16>(T::kType);
    s.header.length = static_cast<u16>(sizeof(T));
    s.header.session_id = session_id;
    std::memcpy(s.payload, &msg, sizeof(T));
    return s;
}

// True if the slot's type is known and its length matches that type's size.
constexpr bool slot_is_well_formed(const Slot& s) {
    const MsgInfo* info = find_message(static_cast<MsgType>(s.header.type));
    return info != nullptr && info->size == s.header.length;
}

// Calls f(const T&) with the decoded message. Returns false for unknown / malformed types.
#define KX_CONSTANT(Name, Value)
#define KX_ENUM_BEGIN(Name, Under)
#define KX_ENUM_VALUE(Enum, Name, Num)
#define KX_ENUM_END(Name)
#define KX_STRUCT_BEGIN(Name)
#define KX_STRUCT_END(Name)
#define KX_MSG_BEGIN(Name, Id)                       \
    case MsgType::Name: {                            \
        if (slot.header.length != sizeof(Name)) {    \
            return false;                            \
        }                                            \
        f(slot.get<Name>());                         \
        return true;                                 \
    }
#define KX_MSG_END(Name)
#define KX_FIELD(Type, Name)
#define KX_STR(Name, N)
#define KX_PAD(Name, N)
template <class F>
bool dispatch(const Slot& slot, F&& f) {
    switch (slot.type()) {
#include "../../../messages.def"
        default:
            return false;
    }
}
#include "undef_macros.inc"

// ----------------------------------------------------------------------------- fixed strings

template <std::size_t N>
constexpr std::string_view get_str(const char (&field)[N]) noexcept {
    std::size_t len = 0;
    while (len < N && field[len] != '\0') {
        ++len;
    }
    return std::string_view(field, len);
}

// Copies at most N bytes (no terminator needed when full); truncates longer input.
template <std::size_t N>
constexpr void set_str(char (&field)[N], std::string_view text) noexcept {
    const std::size_t n = std::min(N, text.size());
    for (std::size_t i = 0; i < N; ++i) {
        field[i] = i < n ? text[i] : '\0';
    }
}

}  // namespace kx::schema
