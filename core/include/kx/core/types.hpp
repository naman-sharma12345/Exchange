#pragma once

#include "kx/schema/messages.hpp"

#include <cstdint>
#include <limits>

namespace kx::core {

using schema::i64;
using schema::u16;
using schema::u32;
using schema::u64;
using schema::u8;

using Price = std::int64_t;  // integer ticks
using Qty = std::int64_t;    // integer lots
using Cash = std::int64_t;   // 1e-8 of the quote currency
using SymbolId = std::uint32_t;
using SessionId = std::uint32_t;
using AccountId = std::uint32_t;
using OrderId = std::uint64_t;
using Handle = std::uint32_t;

inline constexpr std::uint32_t kNil = 0xFFFFFFFFu;
inline constexpr std::uint64_t kNever = std::numeric_limits<std::uint64_t>::max();
inline constexpr std::uint64_t kNsPerMs = 1'000'000ULL;
inline constexpr std::uint64_t kNsPerSec = 1'000'000'000ULL;
inline constexpr std::uint64_t kNsPerDay = 86'400ULL * kNsPerSec;
inline constexpr Cash kCashPerQuote = 100'000'000;  // cash units per 1.0 quote currency

}  // namespace kx::core
