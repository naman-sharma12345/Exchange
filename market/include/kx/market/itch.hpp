#pragma once
// Nasdaq TotalView-ITCH 5.0: decoder, encoder, a reference order book and a synthetic feed.
//
// The binary file format (as Nasdaq distributes it) is a sequence of messages, each preceded by
// a 2-byte big-endian length. Every message starts with: type (1), stock locate (2), tracking
// number (2), timestamp (6, nanoseconds since midnight). Prices are 1e-4 dollars.
//
// Real sample days are 5-10 GB, so KernelX ships a generator that writes protocol-exact files
// from a simulated book (adds never cross the book, executions only hit live orders, replaces
// keep side...). The same decoder reads both.

#include "kx/schema/messages.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kx::market::itch {

using schema::i64;
using schema::u32;
using schema::u64;
using u16 = std::uint16_t;
using u8 = std::uint8_t;

struct Header {
    char type{0};
    u16 locate{0};
    u16 tracking{0};
    u64 timestamp_ns{0};  // since midnight
};

struct SystemEvent { Header h; char event{0}; };
struct StockDirectory { Header h; char stock[9]{}; char market_category{0}; u32 round_lot{0}; };
struct AddOrder { Header h; u64 ref{0}; char side{0}; u32 shares{0}; char stock[9]{}; u32 price{0}; char mpid[5]{}; };
struct OrderExecuted { Header h; u64 ref{0}; u32 shares{0}; u64 match{0}; };
struct OrderExecutedWithPrice { Header h; u64 ref{0}; u32 shares{0}; u64 match{0}; char printable{0}; u32 price{0}; };
struct OrderCancel { Header h; u64 ref{0}; u32 shares{0}; };
struct OrderDelete { Header h; u64 ref{0}; };
struct OrderReplace { Header h; u64 old_ref{0}; u64 new_ref{0}; u32 shares{0}; u32 price{0}; };
struct Trade { Header h; u64 ref{0}; char side{0}; u32 shares{0}; char stock[9]{}; u32 price{0}; u64 match{0}; };

struct Handlers {
    std::function<void(const SystemEvent&)> system;
    std::function<void(const StockDirectory&)> directory;
    std::function<void(const AddOrder&)> add;  // 'A' and 'F'
    std::function<void(const OrderExecuted&)> executed;
    std::function<void(const OrderExecutedWithPrice&)> executed_price;
    std::function<void(const OrderCancel&)> cancel;
    std::function<void(const OrderDelete&)> del;
    std::function<void(const OrderReplace&)> replace;
    std::function<void(const Trade&)> trade;
};

struct DecodeStats {
    u64 messages{0};
    u64 bytes{0};
    u64 unknown{0};
    u64 by_type[128]{};
};

// Decodes one message body (without the length prefix). Returns false if it is malformed.
bool decode(std::string_view msg, const Handlers& h, DecodeStats* stats = nullptr);

// Reads a whole file through a read-only memory mapping (no copies, the OS pages it in).
// Stops early if 'keep_going' returns false.
DecodeStats decode_file(const std::filesystem::path& file, const Handlers& h,
                        const std::function<bool()>& keep_going = {});

// ---- encoder
class Writer {
public:
    explicit Writer(const std::filesystem::path& file);
    ~Writer();
    void system_event(u64 ts, char event);
    void stock_directory(u64 ts, u16 locate, std::string_view stock, u32 round_lot);
    void add(u64 ts, u16 locate, u64 ref, char side, u32 shares, std::string_view stock, u32 price, bool mpid = false);
    void executed(u64 ts, u16 locate, u64 ref, u32 shares, u64 match);
    void executed_price(u64 ts, u16 locate, u64 ref, u32 shares, u64 match, u32 price);
    void cancel(u64 ts, u16 locate, u64 ref, u32 shares);
    void del(u64 ts, u16 locate, u64 ref);
    void replace(u64 ts, u16 locate, u64 old_ref, u64 new_ref, u32 shares, u32 price);
    void trade(u64 ts, u16 locate, u64 ref, char side, u32 shares, std::string_view stock, u32 price, u64 match);
    u64 messages() const noexcept { return messages_; }
    u64 bytes() const noexcept { return bytes_; }

private:
    void emit(const std::string& body);
    std::string header(char type, u16 locate, u64 ts);
    void* file_{nullptr};
    std::string buf_;
    u64 messages_{0};
    u64 bytes_{0};
    u16 tracking_{0};
};

// ---- reference book (independent of KernelX's ladder: used to cross-check replays)
class Book {
public:
    struct Order {
        char side;
        u32 shares;
        u32 price;
        u16 locate;
    };
    void add(const AddOrder& m);
    // Returns the order's price (0 if unknown).
    u32 execute(u64 ref, u32 shares);
    void cancel(u64 ref, u32 shares);
    void del(u64 ref);
    void replace(const OrderReplace& m);
    std::optional<std::pair<u32, u64>> best_bid() const;
    std::optional<std::pair<u32, u64>> best_ask() const;
    std::vector<std::pair<u32, u64>> depth(char side, std::size_t n) const;
    const Order* find(u64 ref) const;
    std::size_t orders() const noexcept { return orders_.size(); }

private:
    void level_add(char side, u32 price, i64 delta);
    std::unordered_map<u64, Order> orders_;
    std::map<u32, u64, std::greater<>> bids_;
    std::map<u32, u64> asks_;
};

// ---- synthetic generator
struct SynthOptions {
    std::string stock{"NQSY"};
    u16 locate{1};
    u64 messages{200'000};
    u64 seed{7};
    double start_price{150.00};
    double tick{0.01};
    double volatility{0.0006};  // per-event drift of the latent mid, relative
    u64 start_ns{34'200'000'000'000ULL};  // 09:30:00
    u64 mean_gap_ns{250'000};             // average time between events
};

struct SynthResult {
    u64 messages{0};
    u64 bytes{0};
    u64 adds{0};
    u64 executions{0};
    u64 cancels{0};
    u64 deletes{0};
    u64 replaces{0};
    u64 trades{0};
    u32 final_bid{0};
    u32 final_ask{0};
};

SynthResult synthesize(const std::filesystem::path& file, const SynthOptions& o);

}  // namespace kx::market::itch
