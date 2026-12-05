#pragma once
// Candle store: one NTFS *sparse* file per (series, resolution, UTC year), memory-mapped.
//
//   <root>/<series>/<seconds>s-<year>.kxc     e.g. candles/BTCUSDT/60s-2026.kxc
//
// Every file holds a slot for every bucket of the year (a 1-second file has 31.6M slots of 64
// bytes = 2 GiB logical), but only pages that were actually written are allocated on disk:
// a day of 1 s candles costs ~5 MiB, not 2 GiB. Lookup is pure arithmetic: slot = (t - year
// start) / resolution. No index, no B-tree, no database - the page tables are the index.
//
// Each record carries a seqlock stamp, so any number of processes (the gateway, kxctl) can map
// the same file read-only and read candles while the candle service writes them.
// Each record also remembers the last trade id it absorbed, so replaying trades twice (crash
// recovery, journal catch-up overlapping the live feed) never double counts: updates are
// idempotent.

#include "kx/schema/messages.hpp"

#include <array>
#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kx::market {

using schema::i64;
using schema::u32;
using schema::u64;

struct Candle {
    i64 open;
    i64 high;
    i64 low;
    i64 close;
    i64 volume;          // integer lots
    double turnover;     // sum(price * qty) in raw ticks x lots (VWAP = turnover / volume)
    u64 last_trade_id;   // idempotence watermark
    u32 trades;
    u32 stamp;           // seqlock: 0 empty, odd = being written, even = stable
};
static_assert(sizeof(Candle) == 64);

inline constexpr std::array<u32, 7> kResolutions{1, 60, 300, 900, 3'600, 14'400, 86'400};

bool valid_resolution(u32 seconds) noexcept;

// Civil calendar helpers (UTC, proleptic Gregorian).
int utc_year_of(u64 unix_ns) noexcept;
u64 utc_year_start_ns(int year) noexcept;

struct CandleAt {
    u64 time_ns;  // bucket start
    Candle c;
};

class CandleFile {
public:
    // Opens (or, when writable, creates as a sparse file) the file for one series/resolution/year.
    static std::unique_ptr<CandleFile> open(const std::filesystem::path& path, u32 resolution_s, int year,
                                            bool writable);
    ~CandleFile();
    CandleFile(const CandleFile&) = delete;
    CandleFile& operator=(const CandleFile&) = delete;

    u64 slots() const noexcept { return slots_; }
    u64 year_start_ns() const noexcept { return start_ns_; }
    u32 resolution() const noexcept { return res_; }

    // Writer side.
    bool add_trade(u64 slot, i64 price, i64 qty, u64 trade_id) noexcept;
    void put(u64 slot, const Candle& c) noexcept;  // overwrite (reference klines)
    // Reader side: false if the slot is empty.
    bool read(u64 slot, Candle& out) const noexcept;

    u64 allocated_bytes() const;  // on-disk (sparse) size
    u64 logical_bytes() const noexcept { return slots_ * sizeof(Candle); }
    void flush() const noexcept;

private:
    CandleFile() = default;
    void* file_{nullptr};
    void* mapping_{nullptr};
    Candle* base_{nullptr};
    u64 slots_{0};
    u64 start_ns_{0};
    u32 res_{0};
    std::wstring path_;
};

struct StoreStats {
    u64 files{0};
    u64 logical_bytes{0};
    u64 allocated_bytes{0};
};

class CandleStore {
public:
    CandleStore(std::filesystem::path root, bool writable);

    // Updates every resolution of 'series' with one trade. Returns false if it was already
    // applied (trade id at or below the bucket's watermark).
    bool add_trade(std::string_view series, u64 time_ns, i64 price, i64 qty, u64 trade_id);
    // Stores one candle at one resolution as-is (externally computed, e.g. exchange klines).
    void put(std::string_view series, u32 resolution_s, u64 bucket_ns, const Candle& c);

    // Up to 'limit' non-empty candles with bucket start in [from_ns, to_ns], oldest first; when
    // more exist, the newest 'limit' are returned.
    std::vector<CandleAt> read(std::string_view series, u32 resolution_s, u64 from_ns, u64 to_ns,
                               std::size_t limit);
    std::optional<CandleAt> latest(std::string_view series, u32 resolution_s, u64 now_ns);

    std::vector<std::string> series() const;
    StoreStats stats();
    void flush();
    const std::filesystem::path& root() const noexcept { return root_; }

private:
    CandleFile* file(std::string_view series, u32 res, int year, bool create);

    std::filesystem::path root_;
    bool writable_;
    std::map<std::string, std::unique_ptr<CandleFile>> files_;
};

// Persistent progress of the candle service (which trades / journal records it has absorbed).
struct CandleWatermark {
    u64 magic{0};
    u64 last_seq{0};
    u64 last_trade_id{0};
    u64 updated_ns{0};
};
std::optional<CandleWatermark> load_watermark(const std::filesystem::path& root);
void save_watermark(const std::filesystem::path& root, const CandleWatermark& w);

}  // namespace kx::market
