#pragma once
// Shared-memory pages of the service processes (supervisor, candle service).
//
//   <inst>.supervisor   seqlocked process table + job accounting + event log, and a command
//                       mailbox (kill / stop / start / restart) any tool can post into
//   <inst>.candles      the candle service's progress and storage numbers

#include "kx/ipc/seqlock.hpp"
#include "kx/schema/messages.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <string_view>

namespace kx::ipc {

using schema::i64;
using schema::u32;
using schema::u64;

inline constexpr u64 kSupervisorMagic = 0x5055'5358'4B01'0001ULL;
inline constexpr u64 kCandleStatusMagic = 0x4E41'4358'4B01'0001ULL;
inline constexpr u32 kMaxProcs = 32;
inline constexpr u32 kMaxGroups = 8;
inline constexpr u32 kSupEvents = 64;
inline constexpr u32 kSupCommands = 16;

enum class ProcState : u32 {
    Stopped = 0,   // not running and not supposed to (stopped by command, or never started)
    Starting = 1,
    Running = 2,
    Backoff = 3,   // exited; waiting for the restart delay
    Failed = 4,    // crash loop: gave up until someone starts it again
    Waiting = 5,   // waiting for a condition (e.g. a promoted replica must settle first)
};

inline std::string_view to_string(ProcState s) noexcept {
    switch (s) {
        case ProcState::Stopped: return "stopped";
        case ProcState::Starting: return "starting";
        case ProcState::Running: return "running";
        case ProcState::Backoff: return "backoff";
        case ProcState::Failed: return "failed";
        case ProcState::Waiting: return "waiting";
    }
    return "?";
}

struct SupProc {
    char name[32];
    char group[16];
    char role[16];        // engines: primary / replica
    u32 pid;
    u32 state;            // ProcState
    u32 restarts;
    u32 last_exit_code;
    u64 started_ns;       // wall clock of the current incarnation
    u64 next_start_ns;    // backoff deadline
    u64 cpu_user_ns;
    u64 cpu_kernel_ns;
    u64 working_set;
    u64 private_bytes;
    u64 page_faults;
    u64 handles;
    u64 threads;
    u64 io_read_bytes;
    u64 io_write_bytes;
};

struct SupGroup {
    char name[16];
    u64 memory_limit;     // per-process commit limit (0 = none)
    u32 cpu_rate_percent; // hard cap (0 = none)
    u32 active_processes;
    u32 total_processes;
    u32 terminated_processes;
    u64 cpu_user_ns;
    u64 cpu_kernel_ns;
    u64 peak_process_memory;
    u64 peak_job_memory;
    u32 memory_limit_hits;
    u32 pad;
};

struct SupEvent {
    u64 wall_ns;
    u32 proc;    // index or ~0
    u32 kind;    // 0 info, 1 start, 2 exit, 3 crash, 4 memory limit, 5 failover, 6 command
    char text[112];
};

struct SupervisorStatus {
    u64 pid;
    u64 started_ns;
    u64 heartbeat_ns;
    u32 proc_count;
    u32 group_count;
    u64 event_count;     // total ever; the last kSupEvents are in 'events' (ring)
    u64 iocp_messages;   // job notifications received through the completion port
    u64 dumps;           // crash dumps found in the dump directory
    SupProc procs[kMaxProcs];
    SupGroup groups[kMaxGroups];
    SupEvent events[kSupEvents];
};

enum class SupCommandOp : u32 { None = 0, Kill = 1, Stop = 2, Start = 3, Restart = 4, KillGroup = 5 };

struct SupCommand {
    std::atomic<u32> state{0};  // 0 free, 1 claimed by a poster, 2 posted, 3 done
    u32 op{0};
    u32 result{0};               // 0 ok, 1 unknown process, 2 failed
    u32 pad{0};
    char target[32]{};
};

struct SupervisorSection {
    u64 magic{0};
    std::atomic<u32> supervisor_pid{0};
    u32 pad{0};
    Seqlock<SupervisorStatus> status;
    SupCommand commands[kSupCommands];
};

inline std::string supervisor_event_name(std::string_view inst) { return std::string(inst) + ".supervisor.cmd"; }

// Posts a command into a free mailbox slot. Returns the slot index or -1 if all are busy.
inline int post_supervisor_command(SupervisorSection& s, SupCommandOp op, std::string_view target) noexcept {
    for (u32 i = 0; i < kSupCommands; ++i) {
        u32 expected = 0;
        if (s.commands[i].state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            s.commands[i].op = static_cast<u32>(op);
            s.commands[i].result = 0;
            std::memset(s.commands[i].target, 0, sizeof(s.commands[i].target));
            std::memcpy(s.commands[i].target, target.data(), std::min(target.size(), sizeof(s.commands[i].target) - 1));
            s.commands[i].state.store(2, std::memory_order_release);
            return static_cast<int>(i);
        }
    }
    return -1;
}

struct CandleServiceStatus {
    u64 pid;
    u64 heartbeat_ns;
    u64 trades_applied;
    u64 duplicates_skipped;
    u64 last_trade_id;
    u64 last_seq;
    u64 catchups;          // journal replays (startup, broadcast overrun, trade-id gap)
    u64 catchup_records;
    u64 gaps;
    u64 files;
    u64 logical_bytes;     // what the files claim to be (2 GiB per 1 s year file...)
    u64 allocated_bytes;   // what NTFS actually allocated (sparse)
    u64 broadcast_lost;
    u64 reserved[8];
};

struct CandleSection {
    u64 magic{0};
    u64 pad[7]{};
    Seqlock<CandleServiceStatus> status;
};

// ---- trading agents: each kx-agent claims a slot and publishes its own scoreboard

inline constexpr u64 kAgentsMagic = 0x5447'4E41'4B01'0001ULL;
inline constexpr u32 kMaxAgents = 32;
inline constexpr u32 kAgentSymbols = 8;

struct AgentSymStats {
    u32 symbol_id;
    u32 pad;
    i64 position;      // lots, relative to the start of this incarnation
    i64 volume;        // lots traded
    u64 fills;
    double pnl;        // gross, quote currency, marked to the mid
    double edge_bps;   // average signed edge of fills vs the mid at fill time
};

struct AgentStats {
    char name[32];
    char strategy[16];
    u64 pid;
    u64 heartbeat_ns;
    u64 started_ns;
    u64 sent;
    u64 fills;
    u64 rejects;
    u64 open_orders;
    u64 throttled;     // times the inbound ring was full (backpressure)
    u64 nsym;
    AgentSymStats syms[kAgentSymbols];
};

struct AgentSlot {
    std::atomic<u32> owner_pid{0};
    u32 pad{0};
    u64 pad2[7]{};
    Seqlock<AgentStats> stats;
};

struct AgentSection {
    u64 magic{0};
    u64 pad[7]{};
    AgentSlot slots[kMaxAgents];
};

}  // namespace kx::ipc
