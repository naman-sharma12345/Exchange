#include "config.hpp"

#include <charconv>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>

namespace kx::engine {

using namespace kx::schema;

namespace {

constexpr i64 kCashPerQuote = 100'000'000;

AddSymbol make_symbol(u32 id, std::string_view name, i64 ref, u32 price_scale, u32 qty_scale, i64 tick_value,
                      i64 inventory, MarketModel model = MarketModel::Continuous, u64 batch_ms = 0) {
    AddSymbol a{};
    a.symbol_id = id;
    set_str(a.name, name);
    a.reference_price = ref;
    a.price_scale = price_scale;
    a.qty_scale = qty_scale;
    a.tick_value = tick_value;
    a.default_inventory = inventory;
    a.max_order_quantity = 1'000'000'000'000;
    a.ladder_bits = 20;
    a.max_orders = 1u << 20;
    a.collar_bps = 500;
    a.breaker_bps = 1'000;
    a.breaker_window_ms = 60'000;
    a.breaker_halt_ms = 5'000;
    a.model = model;
    a.batch_interval_ns = batch_ms * 1'000'000ULL;
    return a;
}

i64 to_i64(std::string_view v) {
    i64 out = 0;
    const auto r = std::from_chars(v.data(), v.data() + v.size(), out);
    if (r.ec != std::errc{} || r.ptr != v.data() + v.size()) {
        throw std::runtime_error("config: bad number '" + std::string(v) + "'");
    }
    return out;
}

}  // namespace

ExchangeConfig default_config() {
    ExchangeConfig c;
    c.genesis.default_cash = 1'000'000 * kCashPerQuote;  // 1M USD-equivalent per new account
    c.genesis.taker_fee_bps = 5;
    c.genesis.maker_fee_bps = 1;
    c.genesis.max_handles_per_session = 1u << 20;
    // Prices are integer ticks, quantities integer lots. tick_value converts tick x lot into
    // cash units (1e-8 quote): e.g. BTC: tick 0.01 USDT, lot 0.00001 BTC -> 1e-7 USDT = 10.
    c.symbols.push_back(make_symbol(1, "BTCUSDT", 9'500'000, 100, 100'000, 10, 100'000));
    c.symbols.push_back(make_symbol(2, "ETHUSDT", 350'000, 100, 10'000, 100, 100'000));
    c.symbols.push_back(make_symbol(3, "KXOS", 10'000, 100, 1, 1'000'000, 1'000));
    c.symbols.push_back(make_symbol(4, "KXOS.B", 10'000, 100, 1, 1'000'000, 1'000, MarketModel::Batch, 100));
    c.symbols.push_back(make_symbol(5, "NQSYN", 15'000, 100, 1, 1'000'000, 1'000));
    return c;
}

ExchangeConfig load_config(const std::filesystem::path& file) {
    std::ifstream in(file);
    if (!in) {
        throw std::runtime_error("cannot open config " + file.string());
    }
    ExchangeConfig c = default_config();
    c.symbols.clear();
    std::string line;
    int lineno = 0;
    while (std::getline(in, line)) {
        ++lineno;
        if (auto hash = line.find('#'); hash != std::string::npos) {
            line.resize(hash);
        }
        std::istringstream ss(line);
        std::string kind;
        if (!(ss >> kind)) {
            continue;
        }
        std::map<std::string, std::string> kv;
        std::string tok;
        while (ss >> tok) {
            const auto eq = tok.find('=');
            if (eq == std::string::npos) {
                throw std::runtime_error("config line " + std::to_string(lineno) + ": expected key=value");
            }
            kv[tok.substr(0, eq)] = tok.substr(eq + 1);
        }
        auto num = [&](const char* k, i64 def) { return kv.contains(k) ? to_i64(kv[k]) : def; };
        if (kind == "genesis") {
            c.genesis.default_cash = num("default_cash", 1'000'000) * kCashPerQuote;
            c.genesis.taker_fee_bps = static_cast<u32>(num("taker_bps", 5));
            c.genesis.maker_fee_bps = static_cast<u32>(num("maker_bps", 1));
        } else if (kind == "symbol") {
            const auto model = kv["model"] == "batch" ? MarketModel::Batch : MarketModel::Continuous;
            AddSymbol a = make_symbol(static_cast<u32>(num("id", 0)), kv["name"], num("ref", 0),
                                      static_cast<u32>(num("price_scale", 100)), static_cast<u32>(num("qty_scale", 1)),
                                      num("tick_value", 1), num("inventory", 0), model,
                                      static_cast<u64>(num("batch_ms", 100)));
            a.ladder_bits = static_cast<u32>(num("bits", 20));
            a.max_orders = static_cast<u32>(num("orders", 1 << 20));
            a.collar_bps = static_cast<u32>(num("collar", 500));
            a.breaker_bps = static_cast<u32>(num("breaker", 1'000));
            a.breaker_halt_ms = static_cast<u32>(num("halt_ms", 5'000));
            if (a.symbol_id == 0 || get_str(a.name).empty()) {
                throw std::runtime_error("config line " + std::to_string(lineno) + ": symbol needs id and name");
            }
            c.symbols.push_back(a);
        } else {
            throw std::runtime_error("config line " + std::to_string(lineno) + ": unknown directive " + kind);
        }
    }
    return c;
}

std::string describe(const ExchangeConfig& c) {
    std::ostringstream os;
    os << "fees taker " << c.genesis.taker_fee_bps << " bps / maker " << c.genesis.maker_fee_bps << " bps; symbols:";
    for (const auto& s : c.symbols) {
        os << " " << get_str(s.name) << (s.model == MarketModel::Batch ? "(batch)" : "");
    }
    return os.str();
}

}  // namespace kx::engine
