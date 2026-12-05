// Hot standby: tails the primary's durable records, applies them to its own core, writes the
// checkpoints (so the primary never pauses for one), and takes over when the primary dies.

#include "engine.hpp"

#include "kx/core/hash.hpp"
#include "kx/win/clock.hpp"
#include "kx/win/process.hpp"
#include "kx/win/shutdown.hpp"

#include <algorithm>
#include <cstring>

namespace kx::engine {

int Engine::run_replica() {
    role_ = "replica";
    auto& stop = kx::win::ShutdownSignal::instance();
    // 1. Find the primary.
    open_registry();
    while (registry_->engine_state.load() != 2) {
        if (stop.wait(100)) {
            return 0;
        }
    }
    std::unique_ptr<journal::JournalRing> ring;
    while (!ring) {
        try {
            ring = std::make_unique<journal::JournalRing>(journal::JournalRing::open(opts_.instance));
        } catch (const std::exception&) {
            if (stop.wait(100)) {
                return 0;
            }
        }
    }
    u32 primary_pid = registry_->engine_pid.load();
    kx::win::UniqueHandle primary(::OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, primary_pid));
    log("standing by for primary pid " + std::to_string(primary_pid));

    // 2. Catch up from the latest checkpoint and the journal files.
    recover(true);
    log("caught up to seq " + std::to_string(last_seq_) + "; tailing the journal ring");

    u64 last_cp_ns = kx::win::wall_clock_ns();
    u64 last_trim_ns = last_cp_ns;
    bool promote = false;
    while (!promote) {
        if (stop.requested()) {
            ring->header().reader_seq.store(0);
            return 0;
        }
        // Apply everything available in the ring.
        u32 applied = 0;
        while (applied < 4096) {
            journal::JournalRecord rec{};
            const auto res = ring->read(last_seq_ + 1, rec);
            if (res == journal::JournalRing::Read::Ok) {
                if (!journal::verify(rec, chain_)) {
                    log("record " + std::to_string(rec.seq()) + " breaks the hash chain; re-reading from disk");
                    break;
                }
                apply_recovered(rec, true);
                std::memcpy(chain_.data(), rec.chain, 32);
                ++applied;
                continue;
            }
            if (res == journal::JournalRing::Read::Overrun) {
                // We fell more than a ring behind: the files have everything durable.
                const u64 before = last_seq_;
                const auto scan = journal::scan(opts_.data_dir, last_seq_, [&](const journal::JournalRecord& r) {
                    apply_recovered(r, true);
                    return true;
                });
                if (scan.last_seq == last_seq_) {
                    chain_ = scan.chain;
                }
                log("ring overrun: caught up " + std::to_string(last_seq_ - before) + " records from disk");
            }
            break;
        }
        ring->header().reader_seq.store(last_seq_, std::memory_order_release);

        const u64 now = kx::win::wall_clock_ns();
        // 3. Checkpoints are the replica's job: the primary keeps sequencing meanwhile.
        if (last_seq_ > last_checkpoint_seq_ &&
            (last_seq_ - last_checkpoint_seq_ >= opts_.replica_checkpoint_every ||
             (now - last_cp_ns > 30'000'000'000ULL && last_seq_ != last_checkpoint_seq_))) {
            journal::Checkpoint cp;
            cp.seq = last_seq_;
            cp.snapshot = core_.snapshot();
            cp.state_hash = core::fnv1a64(cp.snapshot.data(), cp.snapshot.size());
            cp.chain = chain_;
            journal::write_checkpoint(opts_.data_dir, cp);
            journal::prune_checkpoints(opts_.data_dir, 3);
            last_checkpoint_seq_ = last_seq_;
            last_cp_ns = now;
            ring->header().reader_checkpoint_seq.store(cp.seq);
            ring->header().reader_state_hash.store(cp.state_hash);
            log("checkpoint at seq " + std::to_string(cp.seq) + " (state hash " + std::to_string(cp.state_hash) + ")");
        }
        // Keep only the outputs some client has not been handed yet.
        if (now - last_trim_ns > 1'000'000'000ULL) {
            last_trim_ns = now;
            u64 min_delivered = last_seq_;
            for (const auto& s : registry_->slots) {
                if (s.state.load() == static_cast<u32>(ipc::SlotState::Active)) {
                    min_delivered = std::min(min_delivered, s.last_delivered_seq.load());
                }
            }
            while (!history_.empty() && history_.front().header.seq <= min_delivered) {
                history_.pop_front();
            }
        }
        if (applied > 0) {
            continue;
        }
        // 4. Is the primary still there?
        if (registry_->engine_pid.load() != primary_pid && registry_->engine_state.load() == 2) {
            primary_pid = registry_->engine_pid.load();
            primary.reset(::OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, primary_pid));
            log("primary is now pid " + std::to_string(primary_pid));
        }
        const bool exited = !primary || ::WaitForSingleObject(primary.get(), 0) == WAIT_OBJECT_0;
        if (exited) {
            if (registry_->engine_state.load() == 0) {
                log("primary stopped cleanly; standing down");
                return 0;
            }
            log("primary pid " + std::to_string(primary_pid) + " died: taking over");
            promote = true;
            break;
        }
        const u64 hb = registry_->heartbeat_ns.load();
        if (registry_->engine_state.load() == 2 && now > hb && now - hb > 2'000'000'000ULL) {
            // Alive but silent (hung, or suspended in a debugger). Two primaries must never
            // run at once, so fence it first: terminate, wait for the kernel to confirm.
            log("primary pid " + std::to_string(primary_pid) + " missed its heartbeat for " +
                std::to_string((now - hb) / 1'000'000) + " ms: fencing it");
            ::TerminateProcess(primary.get(), 0xFE11CE);
            ::WaitForSingleObject(primary.get(), 5'000);
            promote = true;
            break;
        }
        ring->wait(last_seq_ + 1, 50);
    }

    // 5. Promotion: drain what reached the disk but not the ring, then become the primary.
    const auto tail = journal::scan(opts_.data_dir, last_seq_, [&](const journal::JournalRecord& r) {
        apply_recovered(r, true);
        return true;
    });
    if (tail.last_seq == last_seq_ && tail.records > 0) {
        chain_ = tail.chain;
    }
    ring.reset();
    role_ = "primary";
    registry_->engine_state.store(1);
    open_outputs();
    start_pipeline();
    take_over_registry();
    service_registry(true);
    reconcile_sessions();
    publish_symbol_directory();
    log("promoted at seq " + std::to_string(last_seq_) + " (epoch " + std::to_string(epoch_) + ")");
    serve();
    shutdown();
    return 0;
}

}  // namespace kx::engine
