#pragma once
// kx-engine: the sequencer process (primary) or its hot standby (replica).
//
//  clients --SPSC rings--> [scheduler] -> sequence (seq, logical time) -> journal (async)
//                                              |
//                                              v
//                                        ExchangeCore.apply()
//                                              |
//                     outputs held in the gate until their record is durable
//                                              |
//            private reports -> client rings   public events -> broadcast ring
//            book snapshots  -> seqlock market-data pages
//
// The replica tails durable records from shared memory (falling back to the journal files),
// applies them to its own core, writes checkpoints, and takes over when the primary dies.

#include "config.hpp"
#include "scheduler.hpp"

#include "kx/core/exchange.hpp"
#include "kx/ipc/broadcast.hpp"
#include "kx/ipc/layout.hpp"
#include "kx/ipc/spsc_ring.hpp"
#include "kx/journal/pipeline.hpp"
#include "kx/win/handle.hpp"
#include "kx/win/shared_section.hpp"
#include "kx/win/sync.hpp"
#include "kx/win/timer.hpp"

#include <array>
#include <atomic>
#include <deque>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace kx::engine {

using schema::Slot;
using schema::i64;
using schema::u8;

struct EngineOptions {
    std::string instance{"main"};
    std::filesystem::path data_dir{"data/main"};
    journal::Durability durability{journal::Durability::Os};
    SchedPolicy policy{SchedPolicy::Stride};
    bool external_clock{false};      // replay: logical time comes from Tick messages only
    u64 checkpoint_every{0};         // primary: checkpoint every N records (0 = on shutdown)
    u64 replica_checkpoint_every{50'000};
    int pin_cpu{-1};
    bool mmcss{false};
    bool spin{false};                // busy-poll instead of parking (lowest latency, burns a core)
    u32 batch{256};
    // Admission window: the sequencer runs at most this many records ahead of the journal.
    // Without it, a journal-bound engine builds its queue *after* the fair scheduler (every
    // client then waits behind everyone's backlog: bufferbloat). With it, the backlog stays in
    // the clients' rings, where the intake scheduler decides who gets the journal's capacity.
    // 0 = unbounded (the old behaviour, kept for the experiment).
    u32 window{256};
    std::optional<std::filesystem::path> config_file;
    u32 jring_capacity{1u << 16};
    u32 bcast_capacity{1u << 16};
    bool verbose{true};
};

class Engine {
public:
    explicit Engine(EngineOptions opts);
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    int run_primary();
    int run_replica();

private:
    // ---- per-client connection
    struct Ring {
        u32 slot{0};
        u32 gen{0};
        u32 key{0};
        u32 pid{0};
        kx::win::SharedSection in_section;
        kx::win::SharedSection out_section;
        ipc::SpscRing in;
        ipc::SpscRing out;
        kx::win::Event client_event;
        kx::win::Event space_event;
        kx::win::UniqueHandle process;
        HANDLE wait_handle{nullptr};
        std::atomic<bool> died{false};
        std::atomic<u32> exit_code{0};
        std::deque<std::pair<u64, u64>> inflight;  // (seq, ring position after it): release once durable
        std::deque<Slot> overflow;                 // outputs the client had no room for yet
        bool pushed{false};
        u64 joined_seq{0};  // outputs of inputs at or before this seq belong to an older connection
        u64 msgs_in{0};
        u64 msgs_out{0};
        u64 dropped{0};
        Engine* engine{nullptr};
    };

    // ---- setup / recovery
    void open_registry();
    void open_outputs();
    void recover(bool keep_history);
    void apply_recovered(const journal::JournalRecord& rec, bool keep_history);
    void bootstrap();
    void start_pipeline();
    void take_over_registry();
    void publish_symbol_directory();
    void reconcile_sessions();
    void shutdown();

    // ---- serving
    void serve();
    bool poll_rings();
    void service_registry(bool force);
    void attach(u32 slot);
    void detach(Ring& r, bool sequence_death);
    static void CALLBACK on_process_exit(PVOID ctx, BOOLEAN timed_out);

    u64 logical_now();
    void sequence(Slot s, u64 source, u64 ingress_qpc);
    void collect_dirty_books();
    void release_gate();
    void deliver(Ring& r, const Slot& s);
    void flush_ring(Ring& r);
    Ring* ring_for_session(u32 session);
    Ring* ring_for_key(u32 key);
    void redeliver_history(Ring& r);
    void publish_status(bool force);
    void maybe_checkpoint(bool force);
    void park();
    void log(const std::string& line) const;

    EngineOptions opts_;
    std::string role_{"primary"};
    core::ExchangeCore core_;
    core::Outputs outputs_;
    Scheduler sched_;

    kx::win::SharedSection registry_section_;
    ipc::RegistryHeader* registry_{nullptr};
    kx::win::Event doorbell_;
    kx::win::HighResTimer timer_;
    kx::win::SharedSection md_section_;
    ipc::MdSection* md_{nullptr};
    kx::win::SharedSection bcast_section_;
    ipc::BroadcastWriter bcast_;
    kx::win::SharedSection status_section_;
    ipc::StatusSection* status_{nullptr};
    std::unique_ptr<journal::JournalRing> jring_;
    std::unique_ptr<journal::JournalPipeline> pipeline_;

    std::array<std::unique_ptr<Ring>, ipc::kMaxClients> rings_{};
    std::atomic<bool> any_died_{false};
    u32 last_change_{0xFFFFFFFF};
    u64 epoch_{0};

    u64 last_seq_{0};
    u64 last_t_{0};
    core::Digest256 chain_{};
    std::unordered_map<u32, u64> journaled_pos_;  // ring key -> next unread position

    // output gate
    std::deque<Slot> gate_;
    struct MdPending {
        u64 seq;
        u32 index;
        ipc::MdBook book;
    };
    std::deque<MdPending> md_gate_;
    std::deque<std::pair<u64, u64>> latency_gate_;  // (seq, ingress qpc)
    std::vector<u32> batch_dirty_;
    std::vector<Slot> bcast_batch_;

    // recovery history for exactly-once redelivery
    std::deque<Slot> history_;

    // telemetry
    u64 started_ns_{0};
    u64 msgs_total_{0};
    u64 parks_{0};
    u64 window_stalls_{0};
    u64 wakeups_{0};
    u64 doorbells_{0};
    u64 ticks_injected_{0};
    u64 dropped_foreign_{0};
    u64 last_status_ns_{0};
    u64 last_rate_ns_{0};
    u64 last_rate_msgs_{0};
    u64 rate_{0};
    u64 fairness_ppm_{1'000'000};
    u64 last_fair_ns_{0};
    std::array<u64, ipc::kLatencyBuckets> lat_hist_{};
    std::array<u64, ipc::kLatencyBuckets> apply_hist_{};
    u64 lat_max_ns_{0};
    u64 last_checkpoint_seq_{0};
    u64 last_sweep_ns_{0};
    u64 replica_seq_{0};
    u64 replica_state_{0};
    i64 qpc_freq_{0};
};

}  // namespace kx::engine
