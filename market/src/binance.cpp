#include "kx/market/binance.hpp"

#include <charconv>
#include <fstream>
#include <stdexcept>
#include <string>

namespace kx::market {

namespace {

bool to_double(std::string_view s, double& out) {
    const auto r = std::from_chars(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc{};
}

bool to_u64(std::string_view s, schema::u64& out) {
    const auto r = std::from_chars(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size();
}

schema::u64 to_ns(schema::u64 t) {
    // > 1e14 cannot be milliseconds (that would be year 5138): it is microseconds.
    return t > 100'000'000'000'000ULL ? t * 1'000ULL : t * 1'000'000ULL;
}

}  // namespace

bool parse_kline_line(std::string_view line, Kline& k) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.remove_suffix(1);
    }
    std::string_view f[12];
    std::size_t n = 0;
    while (n < 12) {
        const auto comma = line.find(',');
        f[n++] = line.substr(0, comma);
        if (comma == std::string_view::npos) {
            break;
        }
        line.remove_prefix(comma + 1);
    }
    if (n < 9) {
        return false;
    }
    schema::u64 open_t = 0;
    schema::u64 close_t = 0;
    if (!to_u64(f[0], open_t) || !to_u64(f[6], close_t)) {
        return false;  // header row
    }
    k.open_ns = to_ns(open_t);
    k.close_ns = to_ns(close_t);
    if (!to_double(f[1], k.open) || !to_double(f[2], k.high) || !to_double(f[3], k.low) || !to_double(f[4], k.close) ||
        !to_double(f[5], k.volume) || !to_double(f[7], k.quote_volume) || !to_u64(f[8], k.trades)) {
        return false;
    }
    if (n > 9) {
        to_double(f[9], k.taker_buy_base);
    }
    return k.high >= k.low && k.open > 0;
}

std::vector<Kline> load_klines(const std::filesystem::path& csv) {
    std::ifstream in(csv);
    if (!in) {
        throw std::runtime_error("cannot open " + csv.string());
    }
    std::vector<Kline> out;
    std::string line;
    while (std::getline(in, line)) {
        Kline k;
        if (parse_kline_line(line, k)) {
            out.push_back(k);
        }
    }
    return out;
}

}  // namespace kx::market
