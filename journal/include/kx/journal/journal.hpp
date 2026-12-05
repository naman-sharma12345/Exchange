#pragma once
// The journal: KernelX's write-ahead log and its source of truth.
//
//  * Every sequenced input is one 192-byte record: the slot exactly as the core applied it,
//    plus a SHA-256 hash chain (each record commits to every record before it, so history
//    cannot be edited without breaking every later link) and a CRC32C (catches torn writes).
//  * Group commit: the journal thread takes everything the sequencer produced since its last
//    write and makes it durable with ONE write. Under load the group grows and the cost per
//    record shrinks - the same trick the NT log file service (CLFS) and databases use.
//  * Durability modes: 'os' = buffered WriteFile (survives a process crash), 'disk' =
//    FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH (survives power loss on honest drives).
//  * Segments are preallocated files (journal-<first seq>.kxj) with a 4 KiB header that
//    carries the previous segment's last chain value, so the chain spans files.
//  * Recovery scans forward and stops at the first record whose magic, CRC, sequence number
//    or chain link is wrong: that is the torn tail of the last write, and it is discarded.

#include "kx/core/hash.hpp"
#include "kx/schema/messages.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace kx::journal {

using schema::Slot;
using schema::u32;
using schema::u64;
using schema::u8;

inline constexpr u32 kRecordMagic = 0x4C4A584B;  // "KXJL"
inline constexpr u64 kSegmentMagic = 0x4745'534A'5858'4B01ULL;
inline constexpr u64 kCheckpointMagic = 0x5450'4B43'5858'4B01ULL;
inline constexpr std::size_t kPage = 4096;

struct alignas(64) JournalRecord {
    Slot slot;                 // header (seq, logical time, session, type) + payload
    u64 wall_ns{0};            // wall clock when the sequencer accepted it (telemetry)
    u64 ingress_qpc{0};        // QPC tick when the client published it (latency tracing)
    u8 chain[32]{};            // SHA-256(previous chain || bytes [0, 144))
    u32 crc{0};                // CRC32C over bytes [0, 176)
    u32 magic{0};
    u64 reserved[1]{};

    u64 seq() const noexcept { return slot.header.seq; }
};
static_assert(sizeof(JournalRecord) == 192);
inline constexpr std::size_t kChainedBytes = offsetof(JournalRecord, chain);  // 144
inline constexpr std::size_t kCrcBytes = offsetof(JournalRecord, crc);       // 176

struct SegmentHeader {
    u64 magic;
    u32 version;
    u32 record_size;
    u64 first_seq;
    u64 capacity;           // records
    u8 prev_chain[32];
    u64 created_wall_ns;
    u32 crc;                // over the bytes before it
    u32 pad;
};

// Seals a record: chain link and CRC. Returns the new chain value.
core::Digest256 seal(JournalRecord& r, const core::Digest256& prev_chain) noexcept;
// Verifies magic, CRC and the chain link against prev_chain.
bool verify(const JournalRecord& r, const core::Digest256& prev_chain) noexcept;

enum class Durability : u32 { None = 0, Os = 1, Disk = 2 };
std::optional<Durability> parse_durability(std::string_view s);
std::string_view to_string(Durability d) noexcept;

// ----------------------------------------------------------------------------- recovery

struct ScanResult {
    u64 first_seq{0};       // first record found (0 if none)
    u64 last_seq{0};        // last valid record (0 if none)
    u64 records{0};
    core::Digest256 chain{};  // chain value after the last valid record
    bool torn_tail{false};    // a damaged record was found (and ignored) at the end
    std::string stopped_because;
    std::filesystem::path last_segment;
};

// Reads every valid record with seq > after_seq in order. Records at or below after_seq are
// still verified (the chain must be continuous from the start of the first segment that
// contains after_seq + 1). The callback may return false to stop early.
ScanResult scan(const std::filesystem::path& dir, u64 after_seq,
                const std::function<bool(const JournalRecord&)>& on_record);

std::vector<std::filesystem::path> list_segments(const std::filesystem::path& dir);

// ----------------------------------------------------------------------------- checkpoints

struct Checkpoint {
    u64 seq{0};
    u64 state_hash{0};
    core::Digest256 chain{};  // journal chain value at seq
    std::vector<u8> snapshot;
};

// Atomic: written to a temp file, flushed, then renamed over (MoveFileEx WRITE_THROUGH).
std::filesystem::path write_checkpoint(const std::filesystem::path& dir, const Checkpoint& cp);
// Newest checkpoint that passes its CRC (std::nullopt if none).
// at_most: ignore checkpoints newer than this seq (a reader catching up to its own watermark).
std::optional<Checkpoint> load_latest_checkpoint(const std::filesystem::path& dir, u64 at_most = ~u64{0});
// Removes checkpoints older than the newest 'keep'.
void prune_checkpoints(const std::filesystem::path& dir, std::size_t keep);

// ----------------------------------------------------------------------------- writer

struct WriterOptions {
    std::filesystem::path dir;
    Durability durability{Durability::Os};
    u64 records_per_segment{1u << 18};  // 48 MiB segments
};

struct WriterStats {
    u64 records{0};
    u64 bytes{0};
    u64 commits{0};
    u64 segments{0};
    u64 max_group{0};
    u64 last_flush_ns{0};
};

// Writes sealed records into segment files. Single-threaded: the engine's journal thread owns
// it. append() buffers; commit() makes everything appended so far durable in one write.
class SegmentWriter {
public:
    // Continues after next_seq - 1 with the given chain value (from recovery).
    SegmentWriter(WriterOptions opts, u64 next_seq, const core::Digest256& chain);
    ~SegmentWriter();
    SegmentWriter(const SegmentWriter&) = delete;
    SegmentWriter& operator=(const SegmentWriter&) = delete;

    // Seals and buffers one record (its seq must be next_seq()).
    void append(JournalRecord& r);
    // Writes everything appended since the last commit; returns the number of records.
    std::size_t commit();

    u64 next_seq() const noexcept { return next_seq_; }
    u64 durable_seq() const noexcept { return durable_seq_; }
    const core::Digest256& chain() const noexcept { return chain_; }
    const WriterStats& stats() const noexcept { return stats_; }
    Durability durability() const noexcept { return opts_.durability; }

private:
    struct Segment;
    void open_segment(u64 first_seq);
    void flush_pages();

    WriterOptions opts_;
    u64 next_seq_;
    u64 durable_seq_;
    core::Digest256 chain_;
    std::unique_ptr<Segment> seg_;
    WriterStats stats_;
};

}  // namespace kx::journal
