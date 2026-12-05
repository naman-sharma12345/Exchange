#include "kx/market/candles.hpp"

#include "kx/win/error.hpp"
#include "kx/win/win.hpp"

#include <winioctl.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace kx::market {

namespace fs = std::filesystem;

namespace {

constexpr u64 kNsPerSec = 1'000'000'000ULL;
constexpr u64 kWatermarkMagic = 0x4B52'414D'5245'5441ULL;

// Howard Hinnant's days_from_civil.
i64 days_from_civil(i64 y, unsigned m, unsigned d) noexcept {
    y -= m <= 2 ? 1 : 0;
    const i64 era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? static_cast<unsigned>(-3) : 9u)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<i64>(doe) - 719468;
}

bool is_leap(int y) noexcept { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

u64 bucket_index(const CandleFile& f, u64 t_ns) noexcept { return (t_ns - f.year_start_ns()) / (u64{f.resolution()} * kNsPerSec); }

}  // namespace

bool valid_resolution(u32 seconds) noexcept {
    return std::find(kResolutions.begin(), kResolutions.end(), seconds) != kResolutions.end();
}

u64 utc_year_start_ns(int year) noexcept {
    return static_cast<u64>(days_from_civil(year, 1, 1)) * 86'400ULL * kNsPerSec;
}

int utc_year_of(u64 unix_ns) noexcept {
    const auto days = static_cast<i64>(unix_ns / (86'400ULL * kNsPerSec));
    // civil_from_days, year only.
    const i64 z = days + 719468;
    const i64 era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    return static_cast<int>(static_cast<i64>(yoe) + era * 400 + (m <= 2 ? 1 : 0));
}

// ----------------------------------------------------------------------------- CandleFile

std::unique_ptr<CandleFile> CandleFile::open(const fs::path& path, u32 resolution_s, int year, bool writable) {
    if (!valid_resolution(resolution_s)) {
        throw std::invalid_argument("unsupported candle resolution");
    }
    auto f = std::unique_ptr<CandleFile>(new CandleFile());
    f->res_ = resolution_s;
    f->start_ns_ = utc_year_start_ns(year);
    const u64 secs = (is_leap(year) ? 366ULL : 365ULL) * 86'400ULL;
    f->slots_ = secs / resolution_s;
    f->path_ = path.wstring();
    const u64 bytes = f->slots_ * sizeof(Candle);

    if (writable) {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
    } else if (!fs::exists(path)) {
        return nullptr;
    }
    HANDLE h = ::CreateFileW(f->path_.c_str(), writable ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             writable ? OPEN_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (!writable) {
            return nullptr;
        }
        kx::win::throw_last_error("CreateFile(candles)");
    }
    f->file_ = h;
    if (writable) {
        LARGE_INTEGER size{};
        ::GetFileSizeEx(h, &size);
        if (static_cast<u64>(size.QuadPart) < bytes) {
            // Sparse first, then extend: the 2 GiB logical size costs no disk until written.
            DWORD ret = 0;
            if (!::DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &ret, nullptr)) {
                // Not NTFS/ReFS (e.g. FAT): still works, just not sparse.
            }
            LARGE_INTEGER want{};
            want.QuadPart = static_cast<LONGLONG>(bytes);
            if (!::SetFilePointerEx(h, want, nullptr, FILE_BEGIN) || !::SetEndOfFile(h)) {
                kx::win::throw_last_error("SetEndOfFile(candles)");
            }
        }
    } else {
        LARGE_INTEGER size{};
        ::GetFileSizeEx(h, &size);
        if (static_cast<u64>(size.QuadPart) < bytes) {
            return nullptr;  // being created right now: try again later
        }
    }
    f->mapping_ = ::CreateFileMappingW(h, nullptr, writable ? PAGE_READWRITE : PAGE_READONLY, 0, 0, nullptr);
    if (f->mapping_ == nullptr) {
        kx::win::throw_last_error("CreateFileMapping(candles)");
    }
    f->base_ = static_cast<Candle*>(
        ::MapViewOfFile(f->mapping_, writable ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, static_cast<SIZE_T>(bytes)));
    if (f->base_ == nullptr) {
        kx::win::throw_last_error("MapViewOfFile(candles)");
    }
    return f;
}

CandleFile::~CandleFile() {
    if (base_ != nullptr) {
        ::UnmapViewOfFile(base_);
    }
    if (mapping_ != nullptr) {
        ::CloseHandle(mapping_);
    }
    if (file_ != nullptr) {
        ::CloseHandle(file_);
    }
}

bool CandleFile::add_trade(u64 slot, i64 price, i64 qty, u64 trade_id) noexcept {
    if (slot >= slots_) {
        return false;
    }
    Candle& c = base_[slot];
    std::atomic_ref<u32> stamp(c.stamp);
    const u32 s = stamp.load(std::memory_order_relaxed);
    if (s != 0 && trade_id <= c.last_trade_id) {
        return false;
    }
    stamp.store(s + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    if (s == 0) {
        c.open = c.high = c.low = price;
        c.volume = 0;
        c.turnover = 0;
        c.trades = 0;
    }
    c.high = std::max(c.high, price);
    c.low = std::min(c.low, price);
    c.close = price;
    c.volume += qty;
    c.turnover += static_cast<double>(price) * static_cast<double>(qty);
    c.trades += 1;
    c.last_trade_id = trade_id;
    stamp.store(s + 2, std::memory_order_release);
    return true;
}

void CandleFile::put(u64 slot, const Candle& in) noexcept {
    if (slot >= slots_) {
        return;
    }
    Candle& c = base_[slot];
    std::atomic_ref<u32> stamp(c.stamp);
    const u32 s = stamp.load(std::memory_order_relaxed);
    stamp.store(s + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    c.open = in.open;
    c.high = in.high;
    c.low = in.low;
    c.close = in.close;
    c.volume = in.volume;
    c.turnover = in.turnover;
    c.trades = in.trades;
    c.last_trade_id = in.last_trade_id;
    stamp.store(s + 2, std::memory_order_release);
}

bool CandleFile::read(u64 slot, Candle& out) const noexcept {
    if (slot >= slots_) {
        return false;
    }
    Candle& c = base_[slot];
    std::atomic_ref<u32> stamp(c.stamp);
    for (int attempt = 0; attempt < 1'000; ++attempt) {
        const u32 s1 = stamp.load(std::memory_order_acquire);
        if (s1 == 0) {
            return false;
        }
        if ((s1 & 1) != 0) {
            continue;
        }
        auto* src = reinterpret_cast<u64*>(&c);
        auto* dst = reinterpret_cast<u64*>(&out);
        for (std::size_t w = 0; w < sizeof(Candle) / 8; ++w) {
            dst[w] = std::atomic_ref<u64>(src[w]).load(std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if (stamp.load(std::memory_order_relaxed) == s1) {
            return true;
        }
    }
    return false;
}

u64 CandleFile::allocated_bytes() const {
    DWORD high = 0;
    const DWORD low = ::GetCompressedFileSizeW(path_.c_str(), &high);
    if (low == INVALID_FILE_SIZE && ::GetLastError() != NO_ERROR) {
        return 0;
    }
    return (static_cast<u64>(high) << 32) | low;
}

void CandleFile::flush() const noexcept {
    if (base_ != nullptr) {
        ::FlushViewOfFile(base_, 0);
    }
}

// ----------------------------------------------------------------------------- CandleStore

CandleStore::CandleStore(fs::path root, bool writable) : root_(std::move(root)), writable_(writable) {
    if (writable_) {
        fs::create_directories(root_);
    }
}

CandleFile* CandleStore::file(std::string_view series, u32 res, int year, bool create) {
    std::string key = std::string(series) + "|" + std::to_string(res) + "|" + std::to_string(year);
    if (auto it = files_.find(key); it != files_.end()) {
        return it->second.get();
    }
    const fs::path path = root_ / std::string(series) / (std::to_string(res) + "s-" + std::to_string(year) + ".kxc");
    auto f = CandleFile::open(path, res, year, writable_ && create);
    if (!f) {
        return nullptr;
    }
    CandleFile* raw = f.get();
    files_.emplace(std::move(key), std::move(f));
    return raw;
}

bool CandleStore::add_trade(std::string_view series, u64 time_ns, i64 price, i64 qty, u64 trade_id) {
    const int year = utc_year_of(time_ns);
    bool applied = false;
    for (u32 res : kResolutions) {
        CandleFile* f = file(series, res, year, true);
        applied = f->add_trade(bucket_index(*f, time_ns), price, qty, trade_id) || applied;
    }
    return applied;
}

void CandleStore::put(std::string_view series, u32 resolution_s, u64 bucket_ns, const Candle& c) {
    CandleFile* f = file(series, resolution_s, utc_year_of(bucket_ns), true);
    f->put(bucket_index(*f, bucket_ns), c);
}

std::vector<CandleAt> CandleStore::read(std::string_view series, u32 res, u64 from_ns, u64 to_ns, std::size_t limit) {
    std::vector<CandleAt> out;
    if (!valid_resolution(res) || to_ns < from_ns || limit == 0) {
        return out;
    }
    const u64 step = u64{res} * kNsPerSec;
    // Walk backwards from 'to' so the newest candles win when the limit cuts; cap the number of
    // slots inspected (empty sparse pages read as zeros, but still cost a page-in).
    u64 budget = std::max<u64>(limit * 64, 200'000);
    int year = utc_year_of(to_ns);
    u64 t = to_ns;
    while (out.size() < limit && budget > 0) {
        CandleFile* f = file(series, res, year, false);
        const u64 ys = utc_year_start_ns(year);
        if (f != nullptr) {
            u64 slot = (t - ys) / step;
            slot = std::min(slot, f->slots() - 1);
            while (budget > 0 && out.size() < limit) {
                const u64 at = ys + slot * step;
                if (at < from_ns) {
                    budget = 0;
                    break;
                }
                Candle c{};
                if (f->read(slot, c)) {
                    out.push_back({at, c});
                }
                --budget;
                if (slot == 0) {
                    break;
                }
                --slot;
            }
        }
        if (ys <= from_ns || year <= 1970) {
            break;
        }
        --year;
        t = ys - 1;
        if (f == nullptr) {
            // Skip a whole missing year quickly.
            budget = budget > 1'000 ? budget - 1'000 : 0;
        }
    }
    std::reverse(out.begin(), out.end());
    return out;
}

std::optional<CandleAt> CandleStore::latest(std::string_view series, u32 res, u64 now_ns) {
    auto v = read(series, res, now_ns > 400ULL * 86'400ULL * kNsPerSec ? now_ns - 400ULL * 86'400ULL * kNsPerSec : 0,
                  now_ns, 1);
    if (v.empty()) {
        return std::nullopt;
    }
    return v.back();
}

std::vector<std::string> CandleStore::series() const {
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(root_, ec)) {
        if (e.is_directory()) {
            out.push_back(e.path().filename().string());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

StoreStats CandleStore::stats() {
    StoreStats s;
    std::error_code ec;
    for (const auto& e : fs::recursive_directory_iterator(root_, ec)) {
        if (!e.is_regular_file() || e.path().extension() != ".kxc") {
            continue;
        }
        ++s.files;
        s.logical_bytes += static_cast<u64>(e.file_size());
        DWORD high = 0;
        const DWORD low = ::GetCompressedFileSizeW(e.path().c_str(), &high);
        if (low != INVALID_FILE_SIZE || ::GetLastError() == NO_ERROR) {
            s.allocated_bytes += (static_cast<u64>(high) << 32) | low;
        }
    }
    return s;
}

void CandleStore::flush() {
    for (auto& [k, f] : files_) {
        f->flush();
    }
}

std::optional<CandleWatermark> load_watermark(const fs::path& root) {
    std::ifstream in(root / "watermark.bin", std::ios::binary);
    CandleWatermark w{};
    if (!in.read(reinterpret_cast<char*>(&w), sizeof(w)) || w.magic != kWatermarkMagic) {
        return std::nullopt;
    }
    return w;
}

void save_watermark(const fs::path& root, const CandleWatermark& w0) {
    CandleWatermark w = w0;
    w.magic = kWatermarkMagic;
    const fs::path tmp = root / "watermark.tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(&w), sizeof(w));
    }
    ::MoveFileExW(tmp.c_str(), (root / "watermark.bin").c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

}  // namespace kx::market
