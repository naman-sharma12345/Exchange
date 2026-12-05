#pragma once
// Binance public-data kline archives (data.binance.vision), e.g. BTCUSDT-1s-2026-12-03.csv:
//   open_time, open, high, low, close, volume, close_time, quote_volume, trades,
//   taker_buy_base, taker_buy_quote, ignore
// Spot timestamps are microseconds since 2025 (milliseconds before); both are accepted.

#include "kx/schema/messages.hpp"

#include <filesystem>
#include <string_view>
#include <vector>

namespace kx::market {

struct Kline {
    schema::u64 open_ns{0};
    schema::u64 close_ns{0};
    double open{0};
    double high{0};
    double low{0};
    double close{0};
    double volume{0};       // base asset
    double quote_volume{0};
    schema::u64 trades{0};
    double taker_buy_base{0};
};

// Parses one CSV line; false if it is a header or malformed.
bool parse_kline_line(std::string_view line, Kline& out);
std::vector<Kline> load_klines(const std::filesystem::path& csv);

}  // namespace kx::market
