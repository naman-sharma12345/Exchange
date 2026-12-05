// Journal tests: chain integrity, torn tails, tampering, segment rollover, checkpoints,
// the group-commit pipeline and the replica ring.

#include "child_process.hpp"
#include "kx/journal/pipeline.hpp"
#include "kx/win/clock.hpp"
#include "kx/win/handle.hpp"
#include "kx_test.hpp"

#include <cstring>
#include <filesystem>

using namespace kx::journal;
namespace fs = std::filesystem;
using kx::schema::Slot;

namespace {

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() / kx::test::unique_name("kxj");
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

JournalRecord make(u64 seq) {
    JournalRecord r{};
    kx::schema::Tick t{};
    t.logical_time_ns = seq * 1'000;
    r.slot = kx::schema::make_slot(t, static_cast<u32>(seq % 7));
    r.slot.header.seq = seq;
    r.slot.header.logical_time_ns = seq * 1'000;
    r.wall_ns = seq;
    return r;
}

void write_records(const fs::path& dir, u64 from, u64 to, Durability d, u64 per_segment = 1u << 18,
                   kx::core::Digest256 chain = {}) {
    WriterOptions o;
    o.dir = dir;
    o.durability = d;
    o.records_per_segment = per_segment;
    SegmentWriter w(o, from, chain);
    for (u64 s = from; s <= to; ++s) {
        JournalRecord r = make(s);
        w.append(r);
        if (s % 97 == 0) {
            w.commit();  // irregular group sizes
        }
    }
    w.commit();
}

std::vector<u64> scan_seqs(const fs::path& dir, u64 after, ScanResult* res = nullptr) {
    std::vector<u64> seqs;
    auto r = scan(dir, after, [&](const JournalRecord& rec) {
        seqs.push_back(rec.seq());
        return true;
    });
    if (res != nullptr) {
        *res = r;
    }
    return seqs;
}

}  // namespace

KX_TEST(journal_round_trip_and_resume) {
    TempDir d;
    write_records(d.path, 1, 1'000, Durability::Os);
    ScanResult r;
    auto seqs = scan_seqs(d.path, 0, &r);
    REQUIRE_EQ(seqs.size(), 1'000u);
    CHECK_EQ(seqs.front(), 1u);
    CHECK_EQ(seqs.back(), 1'000u);
    CHECK(!r.torn_tail);
    // Resume: a new writer continues the chain in the same segment, mid-page.
    write_records(d.path, 1'001, 1'500, Durability::Os, 1u << 18, r.chain);
    seqs = scan_seqs(d.path, 0, &r);
    CHECK_EQ(seqs.size(), 1'500u);
    CHECK(!r.torn_tail);
    CHECK_EQ(list_segments(d.path).size(), 1u);
    // Records come back exactly as written.
    bool exact = true;
    scan(d.path, 0, [&](const JournalRecord& rec) {
        const JournalRecord want = make(rec.seq());
        exact = exact && std::memcmp(&rec.slot, &want.slot, sizeof(Slot)) == 0;
        return true;
    });
    CHECK(exact);
}

KX_TEST(journal_segments_roll_over_and_scan_can_start_mid_way) {
    TempDir d;
    write_records(d.path, 1, 1'000, Durability::Disk, 100);
    CHECK_EQ(list_segments(d.path).size(), 10u);
    ScanResult r;
    const auto seqs = scan_seqs(d.path, 550, &r);
    REQUIRE_EQ(seqs.size(), 450u);
    CHECK_EQ(seqs.front(), 551u);
    CHECK_EQ(r.last_seq, 1'000u);
    CHECK(!r.torn_tail);
}

KX_TEST(journal_torn_tail_is_detected_and_overwritten) {
    TempDir d;
    write_records(d.path, 1, 300, Durability::Os);
    const fs::path seg = list_segments(d.path).front();
    // Simulate a torn write: scribble over the middle of record 300.
    {
        kx::win::UniqueHandle f(::CreateFileW(seg.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                              FILE_ATTRIBUTE_NORMAL, nullptr));
        REQUIRE(static_cast<bool>(f));
        const u64 off = kPage + 299 * sizeof(JournalRecord) + 40;
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(off);
        const char junk[16] = "torn!torn!torn!";
        DWORD w = 0;
        REQUIRE(::WriteFile(f.get(), junk, sizeof(junk), &w, &ov));
    }
    ScanResult r;
    auto seqs = scan_seqs(d.path, 0, &r);
    CHECK_EQ(seqs.size(), 299u);
    CHECK(r.torn_tail);
    CHECK_EQ(r.last_seq, 299u);
    // Recovery continues from 300 with the chain of 299; the damaged record is replaced.
    write_records(d.path, 300, 400, Durability::Os, 1u << 18, r.chain);
    seqs = scan_seqs(d.path, 0, &r);
    CHECK_EQ(seqs.size(), 400u);
    CHECK(!r.torn_tail);
}

KX_TEST(journal_tampering_breaks_the_hash_chain) {
    TempDir d;
    write_records(d.path, 1, 200, Durability::Os);
    const fs::path seg = list_segments(d.path).front();
    // An attacker edits record 100 and even fixes its CRC: the chain still exposes it.
    kx::win::UniqueHandle f(::CreateFileW(seg.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                          FILE_ATTRIBUTE_NORMAL, nullptr));
    REQUIRE(static_cast<bool>(f));
    const u64 off = kPage + 99 * sizeof(JournalRecord);
    JournalRecord rec{};
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(off);
    DWORD n = 0;
    REQUIRE(::ReadFile(f.get(), &rec, sizeof(rec), &n, &ov));
    rec.slot.payload[0] ^= 0xFF;
    rec.crc = kx::core::crc32c(&rec, kCrcBytes);
    ov = OVERLAPPED{};
    ov.Offset = static_cast<DWORD>(off);
    REQUIRE(::WriteFile(f.get(), &rec, sizeof(rec), &n, &ov));
    f.reset();
    ScanResult r;
    const auto seqs = scan_seqs(d.path, 0, &r);
    CHECK_EQ(seqs.size(), 99u);
    CHECK(r.stopped_because.find("seq 100") != std::string::npos);
}

KX_TEST(checkpoints_are_atomic_and_fall_back_when_damaged) {
    TempDir d;
    Checkpoint a;
    a.seq = 10;
    a.state_hash = 0xAAAA;
    a.snapshot = std::vector<u8>(5'000, 1);
    Checkpoint b;
    b.seq = 20;
    b.state_hash = 0xBBBB;
    b.snapshot = std::vector<u8>(7'000, 2);
    b.chain[0] = 42;
    write_checkpoint(d.path, a);
    const fs::path pb = write_checkpoint(d.path, b);
    auto got = load_latest_checkpoint(d.path);
    REQUIRE(got.has_value());
    CHECK_EQ(got->seq, 20u);
    CHECK_EQ(got->state_hash, 0xBBBBu);
    CHECK_EQ(got->chain[0], 42);
    CHECK(got->snapshot == b.snapshot);
    // Damage the newest: loading falls back to the older one.
    {
        std::FILE* fp = std::fopen(pb.string().c_str(), "r+b");
        REQUIRE(fp != nullptr);
        std::fseek(fp, 200, SEEK_SET);
        std::fputc(0x55, fp);
        std::fclose(fp);
    }
    got = load_latest_checkpoint(d.path);
    REQUIRE(got.has_value());
    CHECK_EQ(got->seq, 10u);
    prune_checkpoints(d.path, 1);
    std::size_t files = 0;
    for ([[maybe_unused]] const auto& e : fs::directory_iterator(d.path)) {
        ++files;
    }
    CHECK_EQ(files, 1u);
}

KX_TEST(pipeline_group_commits_and_mirrors_to_replica_ring) {
    TempDir d;
    const std::string inst = kx::test::unique_name("jp");
    JournalRing ring = JournalRing::create(inst, 1u << 12);
    JournalRing reader = JournalRing::open(inst);
    WriterOptions o;
    o.dir = d.path;
    o.durability = Durability::Os;
    std::atomic<u64> notified{0};
    constexpr u64 kCount = 50'000;
    {
        JournalPipeline p(o, 1, {}, &ring, [&] { notified.fetch_add(1); });
        const kx::win::Stopwatch sw;
        for (u64 s = 1; s <= kCount; ++s) {
            p.submit(make(s));
        }
        p.drain();
        CHECK_EQ(p.durable_seq(), kCount);
        const auto& st = p.stats();
        CHECK_EQ(st.records.load(), kCount);
        CHECK(st.commits.load() < kCount);  // records were grouped
        kx::test::describe_note("50k records in " + std::to_string(sw.elapsed_ms()) + " ms, " +
                                std::to_string(st.commits.load()) + " commits (avg group " +
                                std::to_string(kCount / std::max<u64>(1, st.commits.load())) + ")");
    }
    CHECK(notified.load() > 0);
    ScanResult r;
    CHECK_EQ(scan_seqs(d.path, 0, &r).size(), kCount);
    CHECK(!r.torn_tail);
    // The replica ring holds the newest records, chained exactly like the files.
    JournalRecord last{};
    CHECK(reader.read(kCount, last) == JournalRing::Read::Ok);
    CHECK_EQ(last.seq(), kCount);
    CHECK(std::memcmp(last.chain, r.chain.data(), 32) == 0);
    JournalRecord old{};
    CHECK(reader.read(1, old) == JournalRing::Read::Overrun);  // long gone: read the files
    CHECK(reader.read(kCount + 1, old) == JournalRing::Read::NotYet);
}
