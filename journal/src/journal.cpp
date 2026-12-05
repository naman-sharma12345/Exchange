#include "kx/journal/journal.hpp"

#include "kx/win/clock.hpp"
#include "kx/win/error.hpp"
#include "kx/win/handle.hpp"
#include "kx/win/win.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace kx::journal {

namespace fs = std::filesystem;
using kx::win::UniqueHandle;

namespace {

std::string seq_name(const char* prefix, u64 seq, const char* ext) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s-%020llu.%s", prefix, static_cast<unsigned long long>(seq), ext);
    return buf;
}

std::optional<u64> parse_seq_name(const fs::path& p, std::string_view prefix, std::string_view ext) {
    const std::string name = p.filename().string();
    if (name.size() != prefix.size() + 1 + 20 + 1 + ext.size() || name.rfind(prefix, 0) != 0 ||
        name.substr(name.size() - ext.size()) != ext) {
        return std::nullopt;
    }
    u64 v = 0;
    for (std::size_t i = prefix.size() + 1; i < prefix.size() + 21; ++i) {
        if (name[i] < '0' || name[i] > '9') {
            return std::nullopt;
        }
        v = v * 10 + static_cast<u64>(name[i] - '0');
    }
    return v;
}

void write_at(HANDLE h, u64 offset, const void* data, std::size_t len) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    while (len > 0) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFF);
        ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD written = 0;
        const auto chunk = static_cast<DWORD>(std::min<std::size_t>(len, 1u << 30));
        if (!::WriteFile(h, p, chunk, &written, &ov)) {
            kx::win::throw_last_error("journal write");
        }
        p += written;
        offset += written;
        len -= written;
    }
}

std::size_t read_at(HANDLE h, u64 offset, void* data, std::size_t len) {
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFF);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD got = 0;
    if (!::ReadFile(h, data, static_cast<DWORD>(len), &got, &ov)) {
        const DWORD e = ::GetLastError();
        if (e == ERROR_HANDLE_EOF) {
            return 0;
        }
        kx::win::throw_error("journal read", e);
    }
    return got;
}

UniqueHandle open_read(const fs::path& p) {
    UniqueHandle h(::CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!h) {
        kx::win::throw_last_error("open " + p.string());
    }
    return h;
}

u32 header_crc(const SegmentHeader& h) { return core::crc32c(&h, offsetof(SegmentHeader, crc)); }

// Page-aligned heap buffer (FILE_FLAG_NO_BUFFERING needs sector-aligned memory and sizes).
struct AlignedBuffer {
    std::uint8_t* p{nullptr};
    std::size_t size{0};
    explicit AlignedBuffer(std::size_t n) : size(n) {
        p = static_cast<std::uint8_t*>(::VirtualAlloc(nullptr, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (p == nullptr) {
            kx::win::throw_last_error("journal buffer");
        }
    }
    ~AlignedBuffer() {
        if (p != nullptr) {
            ::VirtualFree(p, 0, MEM_RELEASE);
        }
    }
    AlignedBuffer(const AlignedBuffer&) = delete;
    AlignedBuffer& operator=(const AlignedBuffer&) = delete;
};

}  // namespace

// ----------------------------------------------------------------------------- records

core::Digest256 seal(JournalRecord& r, const core::Digest256& prev_chain) noexcept {
    r.magic = kRecordMagic;
    core::Sha256 h;
    h.update(prev_chain.data(), prev_chain.size());
    h.update(&r, kChainedBytes);
    const core::Digest256 link = h.finish();
    std::memcpy(r.chain, link.data(), link.size());
    r.crc = core::crc32c(&r, kCrcBytes);
    return link;
}

bool verify(const JournalRecord& r, const core::Digest256& prev_chain) noexcept {
    if (r.magic != kRecordMagic || r.crc != core::crc32c(&r, kCrcBytes)) {
        return false;
    }
    core::Sha256 h;
    h.update(prev_chain.data(), prev_chain.size());
    h.update(&r, kChainedBytes);
    const core::Digest256 link = h.finish();
    return std::memcmp(link.data(), r.chain, link.size()) == 0;
}

std::optional<Durability> parse_durability(std::string_view s) {
    if (s == "none") {
        return Durability::None;
    }
    if (s == "os") {
        return Durability::Os;
    }
    if (s == "disk") {
        return Durability::Disk;
    }
    return std::nullopt;
}

std::string_view to_string(Durability d) noexcept {
    switch (d) {
        case Durability::None: return "none";
        case Durability::Os: return "os";
        case Durability::Disk: return "disk";
    }
    return "?";
}

// ----------------------------------------------------------------------------- scan

std::vector<fs::path> list_segments(const fs::path& dir) {
    std::vector<std::pair<u64, fs::path>> found;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (auto s = parse_seq_name(e.path(), "journal", "kxj")) {
            found.emplace_back(*s, e.path());
        }
    }
    std::sort(found.begin(), found.end());
    std::vector<fs::path> out;
    for (auto& [s, p] : found) {
        out.push_back(std::move(p));
    }
    return out;
}

ScanResult scan(const fs::path& dir, u64 after_seq, const std::function<bool(const JournalRecord&)>& on_record) {
    ScanResult res;
    const auto segments = list_segments(dir);
    if (segments.empty()) {
        res.stopped_because = "no segments";
        return res;
    }
    // Start at the last segment whose first record is <= after_seq + 1.
    std::size_t start = 0;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        if (auto s = parse_seq_name(segments[i], "journal", "kxj"); s && *s <= after_seq + 1) {
            start = i;
        }
    }
    bool have_chain = false;
    u64 expect = 0;
    std::vector<std::uint8_t> buf(1u << 20);
    for (std::size_t si = start; si < segments.size(); ++si) {
        UniqueHandle h = open_read(segments[si]);
        SegmentHeader sh{};
        if (read_at(h.get(), 0, &sh, sizeof(sh)) != sizeof(sh) || sh.magic != kSegmentMagic ||
            sh.crc != header_crc(sh) || sh.record_size != sizeof(JournalRecord)) {
            res.stopped_because = "bad segment header: " + segments[si].filename().string();
            res.torn_tail = true;
            return res;
        }
        core::Digest256 prev{};
        std::memcpy(prev.data(), sh.prev_chain, prev.size());
        if (!have_chain) {
            res.chain = prev;
            expect = sh.first_seq;
            have_chain = true;
        } else if (prev != res.chain || sh.first_seq != expect) {
            res.stopped_because = "segment chain discontinuity at " + segments[si].filename().string();
            return res;
        }
        res.last_segment = segments[si];
        u64 offset = kPage;
        u64 in_segment = 0;
        bool segment_done = false;
        while (!segment_done && in_segment < sh.capacity) {
            const std::size_t got = read_at(h.get(), offset, buf.data(), buf.size());
            const std::size_t recs = got / sizeof(JournalRecord);
            if (recs == 0) {
                break;
            }
            for (std::size_t i = 0; i < recs && in_segment < sh.capacity; ++i, ++in_segment) {
                JournalRecord r;
                std::memcpy(&r, buf.data() + i * sizeof(JournalRecord), sizeof(r));
                if (r.magic == 0 && r.crc == 0 && r.slot.header.seq == 0) {
                    segment_done = true;  // preallocated, never written: end of data
                    res.stopped_because = "end of data";
                    break;
                }
                if (r.slot.header.seq != expect || !verify(r, res.chain)) {
                    res.torn_tail = true;
                    res.stopped_because = "invalid record at seq " + std::to_string(expect);
                    return res;
                }
                std::memcpy(res.chain.data(), r.chain, res.chain.size());
                if (res.first_seq == 0) {
                    res.first_seq = r.seq();
                }
                res.last_seq = r.seq();
                ++res.records;
                ++expect;
                if (r.seq() > after_seq && on_record && !on_record(r)) {
                    res.stopped_because = "stopped by caller";
                    return res;
                }
            }
            offset += recs * sizeof(JournalRecord);
        }
        if (!segment_done && in_segment < sh.capacity) {
            res.stopped_because = "end of file";
            return res;
        }
    }
    if (res.stopped_because.empty()) {
        res.stopped_because = "end of journal";
    }
    return res;
}

// ----------------------------------------------------------------------------- checkpoints

namespace {

struct CheckpointHeader {
    u64 magic;
    u64 seq;
    u64 state_hash;
    u8 chain[32];
    u64 size;
    u32 crc;  // over the header bytes before it and the snapshot
    u32 pad;
};

}  // namespace

fs::path write_checkpoint(const fs::path& dir, const Checkpoint& cp) {
    fs::create_directories(dir);
    CheckpointHeader h{};
    h.magic = kCheckpointMagic;
    h.seq = cp.seq;
    h.state_hash = cp.state_hash;
    std::memcpy(h.chain, cp.chain.data(), 32);
    h.size = cp.snapshot.size();
    h.crc = core::crc32c(cp.snapshot.data(), cp.snapshot.size(), core::crc32c(&h, offsetof(CheckpointHeader, crc)));
    const fs::path final_path = dir / seq_name("checkpoint", cp.seq, "kxc");
    const fs::path tmp = dir / (final_path.filename().string() + ".tmp");
    {
        UniqueHandle f(::CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                                     nullptr));
        if (!f) {
            kx::win::throw_last_error("create checkpoint");
        }
        write_at(f.get(), 0, &h, sizeof(h));
        write_at(f.get(), sizeof(h), cp.snapshot.data(), cp.snapshot.size());
        if (!::FlushFileBuffers(f.get())) {
            kx::win::throw_last_error("flush checkpoint");
        }
    }
    // The rename is the commit point: a crash leaves either the old set or the new one.
    if (!::MoveFileExW(tmp.c_str(), final_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        kx::win::throw_last_error("publish checkpoint");
    }
    return final_path;
}

std::optional<Checkpoint> load_latest_checkpoint(const fs::path& dir, u64 at_most) {
    std::vector<std::pair<u64, fs::path>> found;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (auto s = parse_seq_name(e.path(), "checkpoint", "kxc")) {
            found.emplace_back(*s, e.path());
        }
    }
    std::sort(found.rbegin(), found.rend());
    for (const auto& [seq, path] : found) {
        if (seq > at_most) {
            continue;
        }
        try {
            UniqueHandle f = open_read(path);
            CheckpointHeader h{};
            if (read_at(f.get(), 0, &h, sizeof(h)) != sizeof(h) || h.magic != kCheckpointMagic || h.seq != seq ||
                h.size > (1ULL << 34)) {
                continue;
            }
            Checkpoint cp;
            cp.seq = h.seq;
            cp.state_hash = h.state_hash;
            std::memcpy(cp.chain.data(), h.chain, 32);
            cp.snapshot.resize(static_cast<std::size_t>(h.size));
            std::size_t got = 0;
            while (got < cp.snapshot.size()) {
                const std::size_t n = read_at(f.get(), sizeof(h) + got, cp.snapshot.data() + got,
                                              std::min<std::size_t>(cp.snapshot.size() - got, 1u << 26));
                if (n == 0) {
                    break;
                }
                got += n;
            }
            if (got != cp.snapshot.size() ||
                h.crc != core::crc32c(cp.snapshot.data(), cp.snapshot.size(),
                                      core::crc32c(&h, offsetof(CheckpointHeader, crc)))) {
                continue;
            }
            return cp;
        } catch (...) {
            continue;
        }
    }
    return std::nullopt;
}

void prune_checkpoints(const fs::path& dir, std::size_t keep) {
    std::vector<std::pair<u64, fs::path>> found;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (auto s = parse_seq_name(e.path(), "checkpoint", "kxc")) {
            found.emplace_back(*s, e.path());
        }
    }
    std::sort(found.rbegin(), found.rend());
    for (std::size_t i = keep; i < found.size(); ++i) {
        fs::remove(found[i].second, ec);
    }
}

// ----------------------------------------------------------------------------- writer

struct SegmentWriter::Segment {
    UniqueHandle file;
    fs::path path;
    u64 first_seq{0};
    u64 capacity{0};
    u64 count{0};              // records appended (durable or staged)
    AlignedBuffer staging;     // bytes from 'base' onwards: the tail page + new records
    u64 base{0};               // file offset of staging[0] (page aligned)
    u64 end{0};                // file offset just past the last appended record
    u64 staged_records{0};

    explicit Segment(std::size_t staging_bytes) : staging(staging_bytes) {}
};

namespace {
constexpr std::size_t kStagingBytes = 8u << 20;  // ~43'000 records per group, max
}

SegmentWriter::SegmentWriter(WriterOptions opts, u64 next_seq, const core::Digest256& chain)
    : opts_(std::move(opts)), next_seq_(next_seq), durable_seq_(next_seq - 1), chain_(chain) {
    if (next_seq == 0) {
        throw std::invalid_argument("journal sequence numbers start at 1");
    }
    fs::create_directories(opts_.dir);
    // Continue inside the last segment if next_seq falls in it, else start a new one.
    const auto segs = list_segments(opts_.dir);
    if (!segs.empty()) {
        const fs::path& last = segs.back();
        const auto first = parse_seq_name(last, "journal", "kxj");
        UniqueHandle h = open_read(last);
        SegmentHeader sh{};
        if (first && read_at(h.get(), 0, &sh, sizeof(sh)) == sizeof(sh) && sh.magic == kSegmentMagic &&
            sh.crc == header_crc(sh) && next_seq >= sh.first_seq && next_seq < sh.first_seq + sh.capacity) {
            h.reset();
            seg_ = std::make_unique<Segment>(kStagingBytes);
            seg_->path = last;
            seg_->first_seq = sh.first_seq;
            seg_->capacity = sh.capacity;
            seg_->count = next_seq - sh.first_seq;
            DWORD flags = FILE_ATTRIBUTE_NORMAL;
            if (opts_.durability == Durability::Disk) {
                flags |= FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH;
            }
            seg_->file.reset(::CreateFileW(last.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                           OPEN_EXISTING, flags, nullptr));
            if (!seg_->file) {
                kx::win::throw_last_error("reopen journal segment");
            }
            seg_->end = kPage + seg_->count * sizeof(JournalRecord);
            seg_->base = seg_->end / kPage * kPage;
            // Reload the valid part of the tail page; anything after it (a torn tail) is dropped.
            std::memset(seg_->staging.p, 0, kPage);
            const std::size_t keep = static_cast<std::size_t>(seg_->end - seg_->base);
            if (keep > 0) {
                AlignedBuffer page(kPage);
                read_at(seg_->file.get(), seg_->base, page.p, kPage);
                std::memcpy(seg_->staging.p, page.p, keep);
            }
            // Erase the torn remainder on disk now so a later scan cannot misread it.
            write_at(seg_->file.get(), seg_->base, seg_->staging.p, kPage);
            stats_.segments = segs.size();
            return;
        }
    }
    open_segment(next_seq);
}

SegmentWriter::~SegmentWriter() {
    try {
        commit();
    } catch (...) {
    }
}

void SegmentWriter::open_segment(u64 first_seq) {
    const std::size_t file_bytes = kPage + static_cast<std::size_t>(opts_.records_per_segment) * sizeof(JournalRecord);
    const std::size_t rounded = (file_bytes + kPage - 1) / kPage * kPage;
    auto seg = std::make_unique<Segment>(kStagingBytes);
    seg->path = opts_.dir / seq_name("journal", first_seq, "kxj");
    seg->first_seq = first_seq;
    seg->capacity = opts_.records_per_segment;
    DWORD flags = FILE_ATTRIBUTE_NORMAL;
    if (opts_.durability == Durability::Disk) {
        flags |= FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH;
    }
    seg->file.reset(::CreateFileW(seg->path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                  CREATE_ALWAYS, flags, nullptr));
    if (!seg->file) {
        kx::win::throw_last_error("create journal segment");
    }
    // Preallocate: the file never grows while it is written, so the file system never has to
    // update its size (a metadata write) inside the commit path.
    LARGE_INTEGER size;
    size.QuadPart = static_cast<LONGLONG>(rounded);
    if (!::SetFilePointerEx(seg->file.get(), size, nullptr, FILE_BEGIN) || !::SetEndOfFile(seg->file.get())) {
        kx::win::throw_last_error("preallocate journal segment");
    }
    AlignedBuffer page(kPage);
    std::memset(page.p, 0, kPage);
    SegmentHeader sh{};
    sh.magic = kSegmentMagic;
    sh.version = 1;
    sh.record_size = sizeof(JournalRecord);
    sh.first_seq = first_seq;
    sh.capacity = opts_.records_per_segment;
    std::memcpy(sh.prev_chain, chain_.data(), 32);
    sh.created_wall_ns = kx::win::wall_clock_ns();
    sh.crc = header_crc(sh);
    std::memcpy(page.p, &sh, sizeof(sh));
    write_at(seg->file.get(), 0, page.p, kPage);
    if (opts_.durability != Durability::Disk) {
        ::FlushFileBuffers(seg->file.get());
    }
    seg->base = kPage;
    seg->end = kPage;
    std::memset(seg->staging.p, 0, kPage);
    seg_ = std::move(seg);
    ++stats_.segments;
}

void SegmentWriter::append(JournalRecord& r) {
    if (r.seq() != next_seq_) {
        throw std::logic_error("journal: out-of-order append (" + std::to_string(r.seq()) + ", expected " +
                               std::to_string(next_seq_) + ")");
    }
    if (seg_->count == seg_->capacity) {
        flush_pages();
        open_segment(next_seq_);
    }
    if (seg_->end + sizeof(JournalRecord) - seg_->base > seg_->staging.size - kPage) {
        flush_pages();  // staging full: write this part of the group now
    }
    chain_ = seal(r, chain_);
    std::memcpy(seg_->staging.p + (seg_->end - seg_->base), &r, sizeof(r));
    seg_->end += sizeof(r);
    ++seg_->count;
    ++seg_->staged_records;
    ++next_seq_;
}

void SegmentWriter::flush_pages() {
    if (seg_->staged_records == 0) {
        return;
    }
    const u64 used = seg_->end - seg_->base;
    const u64 len = (used + kPage - 1) / kPage * kPage;
    // Bytes after the last record in its page must be zero on disk (stale staging data
    // from an earlier, larger group would otherwise look like a damaged record).
    std::memset(seg_->staging.p + used, 0, static_cast<std::size_t>(len - used));
    const kx::win::Stopwatch sw;
    write_at(seg_->file.get(), seg_->base, seg_->staging.p, static_cast<std::size_t>(len));
    stats_.last_flush_ns = sw.elapsed_ns();
    stats_.bytes += seg_->staged_records * sizeof(JournalRecord);
    stats_.records += seg_->staged_records;
    stats_.max_group = std::max(stats_.max_group, seg_->staged_records);
    ++stats_.commits;
    seg_->staged_records = 0;
    // Keep the partially filled last page: the next group rewrites it with more records.
    const u64 new_base = seg_->end / kPage * kPage;
    const std::size_t keep = static_cast<std::size_t>(seg_->end - new_base);
    if (new_base != seg_->base) {
        std::memmove(seg_->staging.p, seg_->staging.p + (new_base - seg_->base), keep);
    }
    std::memset(seg_->staging.p + keep, 0, kPage - keep);
    seg_->base = new_base;
}

std::size_t SegmentWriter::commit() {
    const u64 before = stats_.records;
    flush_pages();
    durable_seq_ = next_seq_ - 1;
    return static_cast<std::size_t>(stats_.records - before);
}

}  // namespace kx::journal
