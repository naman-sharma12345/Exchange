#pragma once
// Shared-memory layout of one KernelX instance. Every process maps the same named sections:
//
//   <inst>.registry        client table: who is connected, through which rings (64 slots)
//   <inst>.ring.<s>.<g>.in   client -> engine SPSC ring for slot s, generation g
//   <inst>.ring.<s>.<g>.out  engine -> client SPSC ring
//   <inst>.md              market-data pages: one seqlocked depth snapshot per symbol
//   <inst>.bcast           public event stream (trades, status) for any number of readers
//   <inst>.status          engine telemetry for the kernel view (seqlocked)
//   <inst>.jring           journal ring: durable records streamed to the hot standby
//
// The engine's doorbell (an auto-reset Event) wakes it when any client publishes; each
// client's own Event wakes it when the engine publishes to it.

#include "kx/ipc/seqlock.hpp"
#include "kx/schema/messages.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace kx::ipc {

using schema::i64;
using schema::u16;
using schema::u32;
using schema::u64;
using schema::u8;

inline constexpr u32 kMaxClients = 64;
inline constexpr u32 kMaxSymbols = 32;
inline constexpr u32 kMdDepth = 20;
inline constexpr u64 kRegistryMagic = 0x5447'4552'5858'4B01ULL;
inline constexpr u64 kMdMagic = 0x4154'4144'4D58'4B01ULL;
inline constexpr u64 kStatusMagic = 0x5355'5441'5458'4B01ULL;

// ----------------------------------------------------------------------------- names

inline std::string section_name(std::string_view inst, std::string_view what) {
    return std::string(inst) + "." + std::string(what);
}
inline std::string ring_name(std::string_view inst, u32 slot, u32 gen, bool inbound) {
    return std::string(inst) + ".ring." + std::to_string(slot) + "." + std::to_string(gen) + (inbound ? ".in" : ".out");
}
inline std::string client_event_name(std::string_view inst, u32 slot, u32 gen) {
    return std::string(inst) + ".client." + std::to_string(slot) + "." + std::to_string(gen);
}
inline std::string client_space_event_name(std::string_view inst, u32 slot, u32 gen) {
    return std::string(inst) + ".space." + std::to_string(slot) + "." + std::to_string(gen);
}
inline std::string doorbell_name(std::string_view inst) { return std::string(inst) + ".doorbell"; }

// ----------------------------------------------------------------------------- latency stamps

// Clients stamp the QPC tick at which they publish into the last 8 bytes of the payload when
// the message is short enough (every order-entry message is). QPC is one clock for the whole
// machine, so the engine can measure true client-to-publish latency across processes.
inline constexpr std::size_t kIngressStampOffset = 96;

inline void stamp_ingress(schema::Slot& s, u64 qpc) noexcept {
    if (s.header.length <= kIngressStampOffset) {
        std::memcpy(s.payload + kIngressStampOffset, &qpc, sizeof(qpc));
    }
}
inline u64 ingress_of(const schema::Slot& s) noexcept {
    u64 q = 0;
    if (s.header.length <= kIngressStampOffset) {
        std::memcpy(&q, s.payload + kIngressStampOffset, sizeof(q));
    }
    return q;
}

// Ring key: identifies one client connection (slot + generation). Sessions remember the key
// of the ring they logged on through; RingDied names it.
inline u32 ring_key(u32 slot, u32 generation) noexcept { return ((generation & 0xFFFF) << 8) | (slot & 0xFF); }
inline u32 ring_key_slot(u32 key) noexcept { return key & 0xFF; }

// ----------------------------------------------------------------------------- registry

enum class SlotState : u32 {
    Free = 0,
    Claimed = 1,   // a client owns the slot and is building its rings
    Active = 2,    // rings ready; the engine may attach
    Closing = 3,   // the client is leaving (graceful); the engine cancels and frees
    Dead = 4,      // the engine saw the process die; reclaimed after RingDied is sequenced
};

struct alignas(64) ClientSlot {
    std::atomic<u32> state{0};
    u32 generation{0};          // bumped by each claim: names of rings and events include it
    u32 pid{0};
    u32 kind{0};                // schema::ClientKind
    char name[32]{};
    u32 in_capacity{0};
    u32 out_capacity{0};
    u32 tickets{100};           // scheduler weight requested by the client
    u32 flags{0};
    std::atomic<u64> attached_epoch{0};      // engine epoch that attached the rings
    std::atomic<u64> last_delivered_seq{0};  // highest input seq whose outputs were pushed here
    std::atomic<u64> claimed_at_ns{0};
    u64 reserved[5]{};
};
static_assert(sizeof(ClientSlot) == 128);

struct RegistryHeader {
    u64 magic{0};
    u32 version{0};
    u32 max_clients{0};
    std::atomic<u32> engine_pid{0};
    std::atomic<u32> engine_state{0};  // 0 none, 1 recovering, 2 running, 3 stopping
    std::atomic<u64> engine_epoch{0};   // bumped every time an engine (re)takes ownership
    std::atomic<u64> heartbeat_ns{0};   // wall clock, written by the engine ~every 100 ms
    alignas(64) std::atomic<u32> engine_waiting{0};  // the engine is parked on its doorbell
    alignas(64) std::atomic<u32> change_counter{0};  // clients bump on claim / close
    alignas(64) ClientSlot slots[kMaxClients];
};

// ----------------------------------------------------------------------------- market data

struct MdLevel {
    i64 price;
    i64 quantity;
    u32 orders;
    u32 pad;
};
static_assert(sizeof(MdLevel) == 24);

struct MdBook {
    u64 seq;  // input sequence number this snapshot reflects
    u64 logical_time_ns;
    u32 symbol_id;
    u8 model;
    u8 state;
    u8 pad[2];
    i64 last_price;
    i64 reference;
    i64 volume;
    i64 turnover;
    u64 trade_count;
    i64 indicative_price;
    i64 indicative_volume;
    u64 next_auction_ns;
    u64 halt_until_ns;
    u32 bid_count;
    u32 ask_count;
    MdLevel bids[kMdDepth];
    MdLevel asks[kMdDepth];
};
static_assert(sizeof(MdBook) % 8 == 0);

struct MdSymbol {
    char name[16];
    u32 symbol_id;
    u32 price_scale;
    u32 qty_scale;
    u32 pad;
};

struct MdSection {
    u64 magic{0};
    std::atomic<u32> symbol_count{0};
    u32 pad{0};
    MdSymbol symbols[kMaxSymbols]{};
    Seqlock<MdBook> books[kMaxSymbols];
};

// ----------------------------------------------------------------------------- engine status

inline constexpr u32 kLatencyBuckets = 40;  // log2(ns) buckets: 1 ns .. ~18 min

struct ClientStatus {
    u32 slot;
    u32 generation;
    u32 pid;
    u32 kind;
    char name[32];
    u64 in_depth;
    u64 out_depth;
    u64 in_high_water;
    u64 out_full_events;
    u64 msgs_in;
    u64 msgs_out;
    u64 dropped;      // outputs dropped because the client stopped reading (slow consumer)
    u32 tickets;
    u32 sessions;
    u64 pass;         // stride scheduler virtual time
};

struct LadderStatus {
    u32 symbol_id;
    u32 bits;
    u64 committed_pages;
    u64 total_pages;
    u64 live_levels;
    u64 commits;
    u64 decommits;
    u64 pool_used;
    u64 pool_high_water;
    u64 pool_committed_bytes;
};

struct EngineStatus {
    u64 pid;
    u64 role;   // 1 primary, 2 replica
    u64 epoch;
    u64 seq;
    u64 logical_time_ns;
    u64 wall_time_ns;
    u64 started_ns;
    u64 msgs_total;
    u64 msgs_per_sec;
    u64 trades;
    u64 orders;
    u64 rejects;
    u64 cancels;
    u64 auctions;
    u64 halts;
    u64 parks;          // times the sequencer slept on its doorbell
    u64 wakeups;        // doorbell wakeups
    u64 doorbells_rung; // client events the engine signalled
    u64 ticks_injected;
    u64 scheduler_policy;   // 0 fifo, 1 drr, 2 stride, 3 cancel-first
    u64 jain_fairness_ppm;  // Jain's index over served counts of backlogged clients, x1e6
    // journal
    u64 journal_records;
    u64 journal_bytes;
    u64 journal_commits;
    u64 journal_durable_seq;
    u64 journal_group_avg_x100;
    u64 journal_flush_p50_ns;
    u64 journal_flush_p99_ns;
    u64 journal_flush_max_ns;
    u64 gate_held;          // outputs waiting for their records to become durable
    u64 admission_window;   // max records the sequencer may run ahead of the journal (0 = unbounded)
    u64 window_stalls;      // polls skipped because the window was full (journal-bound)
    u64 durability_mode;    // 0 none, 1 os (buffered), 2 disk (write-through)
    // replica
    u64 replica_seq;
    u64 replica_state;      // 0 none, 1 tailing, 2 promoted
    u64 checkpoint_seq;
    u64 state_hash;
    // latency: ingress (client push) -> egress (outputs published), from QPC stamps
    u64 lat_p50_ns;
    u64 lat_p99_ns;
    u64 lat_p999_ns;
    u64 lat_max_ns;
    u64 apply_p50_ns;
    u64 apply_p99_ns;
    u64 lat_hist[kLatencyBuckets];
    u64 timer_wheel_size;
    u64 client_count;
    u64 symbol_count;
    u64 working_set_bytes;
    u64 commit_bytes;
    u64 page_faults;
    u64 cpu_user_ns;
    u64 cpu_kernel_ns;
    u64 context_switches;
    u64 sequencer_cpu;
    u64 reserved[8];
    ClientStatus clients[kMaxClients];
    LadderStatus ladders[kMaxSymbols];
};

struct StatusSection {
    u64 magic{0};
    u64 pad[7]{};
    Seqlock<EngineStatus> status;
};

}  // namespace kx::ipc
