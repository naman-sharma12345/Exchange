#pragma once
// Exchange configuration: the Genesis message and the symbol list sequenced at first boot.
// File format (one directive per line, '#' comments):
//   genesis default_cash=1000000 taker_bps=5 maker_bps=1
//   symbol id=1 name=BTCUSDT ref=9500000 price_scale=100 qty_scale=100000 tick_value=10 ...

#include "kx/schema/messages.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace kx::engine {

struct ExchangeConfig {
    schema::Genesis genesis{};
    std::vector<schema::AddSymbol> symbols;
};

ExchangeConfig default_config();
ExchangeConfig load_config(const std::filesystem::path& file);
std::string describe(const ExchangeConfig& c);

}  // namespace kx::engine
