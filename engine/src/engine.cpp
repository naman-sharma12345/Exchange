#include "engine.hpp"

#include "kx/core/hash.hpp"
#include "kx/win/clock.hpp"
#include "kx/win/error.hpp"
#include "kx/win/process.hpp"
#include "kx/win/shutdown.hpp"
#include "kx/win/thread.hpp"

#include <psapi.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace kx::engine {

using namespace kx::schema;
using kx::ipc::ClientSlot;
using kx::ipc::SlotState;

namespace {

constexpr u64 kPosMask = (u64{1} << 40) - 1;
constexpr std::size_t kHistoryMax = 1u << 20;
constexpr std::size_t kOverflowMax = 1u << 16;

u32 bucket_of(u64 ns) noexcept {
    return std::min<u32>(static_cast<u32>(std::bit_width(ns)), ipc::kLatencyBuckets - 1);
}

u64 percentile(const std::array<u64, ipc::kLatencyBuckets>& h, double q) noexcept {
    u64 total = 0;
    for (const u64 v : h) {
        total += v;
    }
    if (total == 0) {
        return 0;
    }
    const auto target = static_cast<u64>(static_cast<double>(total) * q);
    u64 acc = 0;
    for (std::size_t b = 0; b < h.size(); ++b) {
        acc += h[b];
        if (acc > target) {
            return b == 0 ? 0 : (u64{1} << b);  // upper edge of the bucket
        }
    }
    return u64{1} << (h.size() - 1);
}

bool is_cancel(MsgType t) noexcept {
    return t == MsgType::CancelOrder || t == MsgType::CancelAll || t == MsgType::Logoff;
}

}  // namespace

Engine::Engine(EngineOptions opts) : opts_(std::move(opts)) {
    sched_.set_policy(opts_.policy);
    qpc_freq_ = kx::win::qpc_frequency();
    started_ns_ = kx::win::wall_clock_ns();
    timer_ = kx::win::HighResTimer::create();
}

Engine::~Engine() {
    for (auto& r : rings_) {
        if (r && r->wait_handle != nullptr) {
            ::UnregisterWaitEx(r->wait_handle, INVALID_HANDLE_VALUE);
            r->wait_handle = nullptr;
        }
    }
}

void Engine::log(const std::string& line) const {
    if (opts_.verbose) {
        std::fprintf(stderr, "[%s] %s\n", role_.c_str(), line.c_str());
        std::fflush(stderr);
    }
}

// ----------------------------------------------------------------------------- shared objects

void Engine::open_registry() {
    registry_section_ =
        kx::win::SharedSection::create_or_open(ipc::section_name(opts_.instance, "registry"), sizeof(ipc::RegistryHeader));
    registry_ = registry_section_.as<ipc::RegistryHeader>();
    if (registry_section_.created() || registry_->magic != ipc::kRegistryMagic) {
        new (registry_) ipc::RegistryHeader{};
        registry_->version = 1;
        registry_->max_clients = ipc::kMaxClients;
        std::atomic_thread_fence(std::memory_order_release);
        registry_->magic = ipc::kRegistryMagic;
    }
    doorbell_ = kx::win::Event::create(kx::win::ResetMode::Auto, false, ipc::doorbell_name(opts_.instance));
}

void Engine::open_outputs() {
    md_section_ = kx::win::SharedSection::create_or_open(ipc::section_name(opts_.instance, "md"), sizeof(ipc::MdSection));
    md_ = md_section_.as<ipc::MdSection>();
    if (md_section_.created() || md_->magic != ipc::kMdMagic) {
        new (md_) ipc::MdSection{};
        md_->magic = ipc::kMdMagic;
    }
    bcast_section_ = kx::win::SharedSection::create_or_open(ipc::section_name(opts_.instance, "bcast"),
                                                           ipc::BroadcastWriter::bytes_for(opts_.bcast_capacity));
    const bool init = bcast_section_.created() ||
                      bcast_section_.as<ipc::BroadcastHeader>()->magic != ipc::kBroadcastMagic ||
                      bcast_section_.as<ipc::BroadcastHeader>()->capacity != opts_.bcast_capacity;
    bcast_ = ipc::BroadcastWriter(bcast_section_.data(), opts_.bcast_capacity, opts_.instance, init);
    status_section_ =
        kx::win::SharedSection::create_or_open(ipc::section_name(opts_.instance, "status"), sizeof(ipc::StatusSection));
    status_ = status_section_.as<ipc::StatusSection>();
    if (status_section_.created() || status_->magic != ipc::kStatusMagic) {
        new (status_) ipc::StatusSection{};
        status_->magic = ipc::kStatusMagic;
    }
}

// ----------------------------------------------------------------------------- recovery

void Engine::apply_recovered(const journal::JournalRecord& rec, bool keep_history) {
    if (rec.seq() != last_seq_ + 1) {
        throw std::runtime_error("journal gap: expected " + std::to_string(last_seq_ + 1) + ", found " +
                                 std::to_string(rec.seq()));
    }
    outputs_.clear();
    core_.apply(rec.slot, outputs_);
    last_seq_ = rec.seq();
    last_t_ = std::max(last_t_, rec.slot.header.logical_time_ns);
    if (rec.reserved[0] != 0) {
        const auto key = static_cast<u32>(rec.reserved[0] >> 40);
        u64& p = journaled_pos_[key];
        p = std::max(p, (rec.reserved[0] & kPosMask) + 1);
    }
    if (keep_history) {
        for (Slot o : outputs_.msgs) {
            if (o.header.session_id != 0) {
                o.header.seq = rec.seq();
                o.header.logical_time_ns = rec.slot.header.logical_time_ns;
                history_.push_back(o);
            }
        }
        while (history_.size() > kHistoryMax) {
            history_.pop_front();
        }
    }
}

void Engine::recover(bool keep_history) {
    std::filesystem::create_directories(opts_.data_dir);
    const kx::win::Stopwatch sw;
    if (auto cp = journal::load_latest_checkpoint(opts_.data_dir)) {
        core_.restore(cp->snapshot);
        const u64 h = core_.state_hash();
        if (h != cp->state_hash) {
            throw std::runtime_error("checkpoint " + std::to_string(cp->seq) + " fails its state hash");
        }
        last_seq_ = cp->seq;
        chain_ = cp->chain;
        last_t_ = core_.now_ns();
        last_checkpoint_seq_ = cp->seq;
        log("checkpoint " + std::to_string(cp->seq) + " restored (" + std::to_string(cp->snapshot.size() / 1024) +
            " KiB, hash " + std::to_string(h) + ")");
    }
    // Re-read a little before the checkpoint too: positions of ring messages journaled just
    // before a crash are needed to skip them when the rings are re-attached.
    const u64 from = last_seq_ > 4096 ? last_seq_ - 4096 : 0;
    const u64 cp_seq = last_seq_;
    u64 applied = 0;
    const auto res = journal::scan(opts_.data_dir, from, [&](const journal::JournalRecord& rec) {
        if (rec.seq() <= cp_seq) {
            if (rec.reserved[0] != 0) {
                u64& p = journaled_pos_[static_cast<u32>(rec.reserved[0] >> 40)];
                p = std::max(p, (rec.reserved[0] & kPosMask) + 1);
            }
            if (rec.seq() == cp_seq && cp_seq != 0 && std::memcmp(rec.chain, chain_.data(), 32) != 0) {
                throw std::runtime_error("checkpoint chain does not match the journal at seq " + std::to_string(cp_seq));
            }
            return true;
        }
        apply_recovered(rec, keep_history);
        ++applied;
        return true;
    });
    if (res.records > 0 && res.last_seq == last_seq_) {
        chain_ = res.chain;
    }
    if (res.torn_tail) {
        log("journal: discarded a torn tail (" + res.stopped_because + ")");
    }
    if (last_seq_ > 0) {
        log("recovered to seq " + std::to_string(last_seq_) + " (" + std::to_string(applied) +
            " records replayed in " + std::to_string(static_cast<long long>(sw.elapsed_ms())) + " ms)");
    }
}

void Engine::bootstrap() {
    const ExchangeConfig cfg = opts_.config_file ? load_config(*opts_.config_file) : default_config();
    Genesis g = cfg.genesis;
    g.epoch_time_ns = logical_now();
    sequence(make_slot(g, 0), 0, 0);
    for (const AddSymbol& a : cfg.symbols) {
        sequence(make_slot(a, 0), 0, 0);
    }
    log("genesis: " + describe(cfg));
}

void Engine::start_pipeline() {
    jring_ = std::make_unique<journal::JournalRing>(journal::JournalRing::create(opts_.instance, opts_.jring_capacity));
    jring_->header().primary_pid.store(kx::win::current_pid());
    journal::WriterOptions wo;
    wo.dir = opts_.data_dir;
    wo.durability = opts_.durability;
    pipeline_ = std::make_unique<journal::JournalPipeline>(wo, last_seq_ + 1, chain_, jring_.get(), [this] {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (registry_->engine_waiting.load(std::memory_order_relaxed) != 0) {
            doorbell_.set();
        }
    });
}

void Engine::take_over_registry() {
    epoch_ = registry_->engine_epoch.fetch_add(1) + 1;
    registry_->engine_pid.store(kx::win::current_pid());
    registry_->heartbeat_ns.store(kx::win::wall_clock_ns());
    registry_->engine_state.store(2, std::memory_order_release);
}

void Engine::publish_symbol_directory() {
    const auto n = static_cast<u32>(std::min<std::size_t>(core_.symbol_count(), ipc::kMaxSymbols));
    for (u32 i = 0; i < n; ++i) {
        const core::Book* b = core_.book_by_index(i);
        ipc::MdSymbol& s = md_->symbols[i];
        std::memset(&s, 0, sizeof(s));
        std::memcpy(s.name, b->cfg.name.data(), std::min<std::size_t>(b->cfg.name.size(), sizeof(s.name) - 1));
        s.symbol_id = b->cfg.id;
        s.price_scale = b->cfg.price_scale;
        s.qty_scale = b->cfg.qty_scale;
        batch_dirty_.push_back(b->cfg.id);
    }
    md_->symbol_count.store(n, std::memory_order_release);
    collect_dirty_books();
}

void Engine::reconcile_sessions() {
    // Sessions whose connection did not survive the restart / failover are dead now.
    std::vector<u32> keys;
    for (std::size_t sid = 1; sid < core_.session_count(); ++sid) {
        const core::Session* s = core_.session(static_cast<u32>(sid));
        if (s == nullptr || !s->alive) {
            continue;
        }
        if (ring_for_key(s->ring_slot) == nullptr &&
            std::find(keys.begin(), keys.end(), s->ring_slot) == keys.end()) {
            keys.push_back(s->ring_slot);
        }
    }
    for (const u32 key : keys) {
        RingDied rd{};
        rd.ring_slot = key;
        rd.exit_code = 0xDEAD;
        sequence(make_slot(rd, 0), 0, 0);
    }
    if (!keys.empty()) {
        log("reconciled " + std::to_string(keys.size()) + " connection(s) that did not survive");
    }
    history_.clear();
    history_.shrink_to_fit();
}

// ----------------------------------------------------------------------------- run

int Engine::run_primary() {
    role_ = "primary";
    open_registry();
    if (registry_->engine_state.load() == 2 && registry_->engine_pid.load() != 0) {
        kx::win::UniqueHandle other(::OpenProcess(SYNCHRONIZE, FALSE, registry_->engine_pid.load()));
        if (other && ::WaitForSingleObject(other.get(), 0) == WAIT_TIMEOUT &&
            registry_->engine_pid.load() != kx::win::current_pid()) {
            log("another engine (pid " + std::to_string(registry_->engine_pid.load()) + ") owns instance '" +
                opts_.instance + "'; start this one with --role replica");
            return 2;
        }
    }
    registry_->engine_state.store(1);
    open_outputs();
    recover(true);
    start_pipeline();
    take_over_registry();
    if (last_seq_ == 0) {
        bootstrap();
    }
    service_registry(true);
    reconcile_sessions();
    publish_symbol_directory();
    log("serving instance '" + opts_.instance + "' (epoch " + std::to_string(epoch_) + ", durability " +
        std::string(journal::to_string(opts_.durability)) + ", scheduler " + std::string(to_string(opts_.policy)) +
        (opts_.external_clock ? ", external clock" : "") + ")");
    serve();
    shutdown();
    return 0;
}

void Engine::serve() {
    kx::win::set_current_thread_name("kx-sequencer");
    if (opts_.pin_cpu >= 0) {
        kx::win::pin_current_thread(static_cast<u32>(opts_.pin_cpu));
    }
    std::optional<kx::win::MmcssRegistration> mmcss;
    if (opts_.mmcss) {
        mmcss.emplace();
    }
    auto& stop = kx::win::ShutdownSignal::instance();
    while (!stop.requested()) {
        service_registry(false);
        bool did = poll_rings();
        if (!opts_.external_clock) {
            const u64 t = logical_now();
            if (t >= core_.next_deadline_ns()) {
                Tick tk{};
                tk.logical_time_ns = t;
                sequence(make_slot(tk, 0), 0, 0);
                ++ticks_injected_;
                did = true;
            }
        }
        collect_dirty_books();
        release_gate();
        publish_status(false);
        maybe_checkpoint(false);
        if (!did) {
            park();
        }
    }
}

void Engine::shutdown() {
    log("shutting down at seq " + std::to_string(last_seq_));
    registry_->engine_state.store(3);
    if (pipeline_) {
        pipeline_->drain();
    }
    collect_dirty_books();
    release_gate();
    if (opts_.durability != journal::Durability::None) {
        maybe_checkpoint(true);
    }
    publish_status(true);
    if (pipeline_) {
        pipeline_->stop();
    }
    for (auto& r : rings_) {
        if (r && r->wait_handle != nullptr) {
            ::UnregisterWaitEx(r->wait_handle, INVALID_HANDLE_VALUE);
            r->wait_handle = nullptr;
        }
    }
    registry_->engine_state.store(0);
    registry_->engine_pid.store(0);
}

// ----------------------------------------------------------------------------- clients

void CALLBACK Engine::on_process_exit(PVOID ctx, BOOLEAN /*timed_out*/) {
    // Runs on a thread-pool thread: the kernel told us a client process ended (any reason,
    // including TerminateProcess or a crash). Flag it and wake the sequencer.
    auto* r = static_cast<Ring*>(ctx);
    DWORD code = 0;
    if (::GetExitCodeProcess(r->process.get(), &code)) {
        r->exit_code.store(code);
    }
    r->died.store(true, std::memory_order_release);
    r->engine->any_died_.store(true, std::memory_order_release);
    r->engine->doorbell_.set();
}

void Engine::attach(u32 slot) {
    ClientSlot& cs = registry_->slots[slot];
    auto r = std::make_unique<Ring>();
    r->slot = slot;
    r->gen = cs.generation;
    r->key = ipc::ring_key(slot, cs.generation);
    r->pid = cs.pid;
    r->engine = this;
    try {
        r->in_section = kx::win::SharedSection::open(ipc::ring_name(opts_.instance, slot, r->gen, true));
        r->out_section = kx::win::SharedSection::open(ipc::ring_name(opts_.instance, slot, r->gen, false));
        r->in = ipc::SpscRing(r->in_section.data(), cs.in_capacity, false);
        r->out = ipc::SpscRing(r->out_section.data(), cs.out_capacity, false);
        r->client_event = kx::win::Event::open(ipc::client_event_name(opts_.instance, slot, r->gen));
        r->space_event = kx::win::Event::open(ipc::client_space_event_name(opts_.instance, slot, r->gen));
    } catch (const std::exception& e) {
        log("slot " + std::to_string(slot) + ": cannot attach (" + e.what() + "); freeing it");
        cs.state.store(static_cast<u32>(SlotState::Free), std::memory_order_release);
        return;
    }
    r->process.reset(::OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, r->pid));
    if (!r->process) {
        r->died.store(true);
        any_died_.store(true);
    } else if (!::RegisterWaitForSingleObject(&r->wait_handle, r->process.get(), &Engine::on_process_exit, r.get(),
                                              INFINITE, WT_EXECUTEONLYONCE)) {
        r->wait_handle = nullptr;
    }
    // A connection no engine has attached before is brand new. Its key (slot + generation) can
    // still match one from the journal: a fresh registry after a full restart numbers
    // generations from zero again. Whatever the journal remembers under that key belongs to a
    // process that is gone, so retire it first: cancel its sessions, forget its ring positions,
    // and never replay its reports into the new client.
    const bool fresh = cs.attached_epoch.load() == 0;
    if (fresh) {
        journaled_pos_.erase(r->key);
        bool stale = false;
        for (std::size_t sid = 1; sid < core_.session_count() && !stale; ++sid) {
            const core::Session* s = core_.session(static_cast<u32>(sid));
            stale = s != nullptr && s->alive && s->ring_slot == r->key;
        }
        if (stale) {
            RingDied rd{};
            rd.ring_slot = r->key;
            rd.exit_code = 0xDEAD;
            sequence(make_slot(rd, 0), 0, 0);
            log("slot " + std::to_string(slot) + ": retired sessions a previous process left under the same key");
        }
        r->joined_seq = last_seq_;  // e.g. the cancels that RingDied just produced are not ours
    } else if (auto it = journaled_pos_.find(r->key); it != journaled_pos_.end() && it->second > r->in.read_pos()) {
        // A connection that survived an engine restart: messages journaled before the crash but
        // never released back to the client are skipped.
        r->in.set_read_pos(it->second);
        r->in.release_to(it->second);
    }
    sched_.add(slot, cs.tickets);
    cs.attached_epoch.store(epoch_);
    std::string name(cs.name, strnlen(cs.name, sizeof(cs.name)));
    Ring& ref = *r;
    rings_[slot] = std::move(r);
    log("attached slot " + std::to_string(slot) + " '" + name + "' (pid " + std::to_string(ref.pid) + ")" +
        (fresh ? "" : " [survived a restart]"));
    if (!fresh) {
        redeliver_history(ref);
    }
}

void Engine::detach(Ring& r, bool sequence_death) {
    if (r.wait_handle != nullptr) {
        ::UnregisterWaitEx(r.wait_handle, INVALID_HANDLE_VALUE);  // waits for a running callback
        r.wait_handle = nullptr;
    }
    const u32 slot = r.slot;
    if (sequence_death) {
        // Cancel-on-death is an ordinary sequenced message: replicas and replays see it too.
        RingDied rd{};
        rd.ring_slot = r.key;
        rd.exit_code = r.exit_code.load();
        sequence(make_slot(rd, 0), 0, 0);
    }
    sched_.remove(slot);
    ClientSlot& cs = registry_->slots[slot];
    if (cs.generation == r.gen) {
        cs.state.store(static_cast<u32>(SlotState::Free), std::memory_order_release);
        registry_->change_counter.fetch_add(1);
    }
    log("detached slot " + std::to_string(slot) + (r.died.load() ? " (process exited, code " +
                                                                         std::to_string(r.exit_code.load()) + ")"
                                                                   : " (closed)"));
    rings_[slot].reset();
}

void Engine::service_registry(bool force) {
    const u32 cc = registry_->change_counter.load(std::memory_order_acquire);
    const bool died = any_died_.exchange(false, std::memory_order_acq_rel);
    if (!force && cc == last_change_ && !died) {
        return;
    }
    last_change_ = cc;
    for (u32 i = 0; i < ipc::kMaxClients; ++i) {
        ClientSlot& cs = registry_->slots[i];
        const auto st = static_cast<SlotState>(cs.state.load(std::memory_order_acquire));
        Ring* r = rings_[i].get();
        if (r != nullptr) {
            const bool gone = r->died.load() || st == SlotState::Closing || st == SlotState::Dead ||
                              st == SlotState::Free || cs.generation != r->gen;
            if (gone) {
                detach(*r, true);
                r = nullptr;
            }
        }
        if (r == nullptr && st == SlotState::Active && cs.state.load() == static_cast<u32>(SlotState::Active)) {
            attach(i);
        } else if (r == nullptr && (st == SlotState::Closing || st == SlotState::Dead)) {
            cs.state.store(static_cast<u32>(SlotState::Free), std::memory_order_release);
        } else if (r == nullptr && st == SlotState::Claimed) {
            // A client that died halfway through connecting leaves a Claimed slot behind.
            const u64 age = kx::win::wall_clock_ns() - cs.claimed_at_ns.load();
            if (age > 10'000'000'000ULL) {
                kx::win::UniqueHandle p(::OpenProcess(SYNCHRONIZE, FALSE, cs.pid));
                if (!p || ::WaitForSingleObject(p.get(), 0) == WAIT_OBJECT_0) {
                    cs.state.store(static_cast<u32>(SlotState::Free), std::memory_order_release);
                }
            }
        }
    }
}

Engine::Ring* Engine::ring_for_key(u32 key) {
    Ring* r = rings_[ipc::ring_key_slot(key)].get();
    return r != nullptr && r->key == key ? r : nullptr;
}

Engine::Ring* Engine::ring_for_session(u32 session) {
    const core::Session* s = core_.session(session);
    return s != nullptr ? ring_for_key(s->ring_slot) : nullptr;
}

void Engine::redeliver_history(Ring& r) {
    if (history_.empty()) {
        return;
    }
    const u64 last = registry_->slots[r.slot].last_delivered_seq.load();
    u64 n = 0;
    for (const Slot& h : history_) {
        if (h.header.seq > last && ring_for_session(h.header.session_id) == &r) {
            deliver(r, h);
            ++n;
        }
    }
    if (n > 0) {
        log("redelivered " + std::to_string(n) + " message(s) to slot " + std::to_string(r.slot) +
            " (exactly-once across the restart)");
    }
}

// ----------------------------------------------------------------------------- sequencing

u64 Engine::logical_now() {
    if (!opts_.external_clock) {
        last_t_ = std::max(last_t_, kx::win::wall_clock_ns());
    }
    return last_t_;
}

void Engine::sequence(Slot s, u64 source, u64 ingress_qpc) {
    u64 t = logical_now();
    if (opts_.external_clock && s.type() == MsgType::Tick) {
        t = std::max(t, s.get<Tick>().logical_time_ns);
        last_t_ = t;
    }
    s.header.seq = ++last_seq_;
    s.header.logical_time_ns = t;
    if (pipeline_) {
        journal::JournalRecord rec{};
        rec.slot = s;
        rec.wall_ns = kx::win::wall_clock_ns();
        rec.ingress_qpc = ingress_qpc;
        rec.reserved[0] = source;
        pipeline_->submit(rec);
    }
    const i64 a0 = kx::win::qpc_now();
    outputs_.clear();
    core_.apply(s, outputs_);
    ++apply_hist_[bucket_of(kx::win::qpc_to_ns(kx::win::qpc_now() - a0, qpc_freq_))];
    for (Slot o : outputs_.msgs) {
        o.header.seq = s.header.seq;
        o.header.logical_time_ns = t;
        gate_.push_back(o);
    }
    for (const u32 id : outputs_.dirty_symbols) {
        if (std::find(batch_dirty_.begin(), batch_dirty_.end(), id) == batch_dirty_.end()) {
            batch_dirty_.push_back(id);
        }
    }
    if (ingress_qpc != 0) {
        latency_gate_.emplace_back(s.header.seq, ingress_qpc);
    }
    if (source != 0) {
        u64& p = journaled_pos_[static_cast<u32>(source >> 40)];
        p = std::max(p, (source & kPosMask) + 1);
    }
    ++msgs_total_;
}

bool Engine::poll_rings() {
    std::array<u64, kMaxRings> backlog{};
    std::array<bool, kMaxRings> cancel{};
    bool any = false;
    for (u32 i = 0; i < ipc::kMaxClients; ++i) {
        if (Ring* r = rings_[i].get(); r != nullptr && !r->died.load(std::memory_order_relaxed)) {
            backlog[i] = r->in.unread();
            if (backlog[i] > 0) {
                any = true;
                const auto head = r->in.peek_next(1);
                cancel[i] = !head.empty() && is_cancel(head[0].type());
            }
        }
    }
    if (!any) {
        return false;
    }
    u32 budget = opts_.batch;
    if (opts_.window != 0 && pipeline_) {
        const u64 ahead = last_seq_ - std::min(last_seq_, pipeline_->durable_seq());
        if (ahead >= opts_.window) {
            ++window_stalls_;
            return false;  // the journal is the bottleneck: leave the backlog in the rings
        }
        budget = std::min<u32>(budget, static_cast<u32>(opts_.window - ahead));
    }
    u32 taken = 0;
    while (taken < budget) {
        const auto pick = sched_.pick(backlog, cancel);
        if (!pick) {
            break;
        }
        Ring& r = *rings_[pick->ring];
        const auto view = r.in.peek_next(std::min<u32>(pick->burst, budget - taken));
        u32 n = 0;
        for (const Slot& in : view) {
            const u64 pos = r.in.read_pos() + n;
            ++n;
            if (!slot_is_well_formed(in)) {
                ++dropped_foreign_;
                continue;
            }
            Slot m = in;
            const MsgType t = m.type();
            if (t == MsgType::Logon) {
                Logon l = m.get<Logon>();
                l.ring_slot = r.key;  // a client cannot claim someone else's connection
                const u64 stamp = ipc::ingress_of(m);
                m = make_slot(l, 0);
                ipc::stamp_ingress(m, stamp);
            } else if (t == MsgType::Tick && !opts_.external_clock) {
                ++dropped_foreign_;  // nobody but the engine moves the clock in wall mode
                continue;
            } else {
                const core::Session* s = core_.session(m.header.session_id);
                if (s == nullptr || !s->alive || s->ring_slot != r.key) {
                    ++dropped_foreign_;  // not a session of this connection: impersonation
                    continue;
                }
            }
            sequence(m, (static_cast<u64>(r.key) << 40) | (pos & kPosMask), ipc::ingress_of(m));
            ++r.msgs_in;
        }
        r.in.consume(n);
        r.inflight.emplace_back(last_seq_, r.in.read_pos());
        backlog[pick->ring] = r.in.unread();
        if (backlog[pick->ring] > 0) {
            const auto head = r.in.peek_next(1);
            cancel[pick->ring] = !head.empty() && is_cancel(head[0].type());
        } else {
            cancel[pick->ring] = false;
        }
        sched_.charge(pick->ring, n, backlog[pick->ring] == 0);
        taken += n;
        if (n == 0) {
            break;
        }
    }
    return taken > 0;
}

// ----------------------------------------------------------------------------- output gate

void Engine::collect_dirty_books() {
    for (const u32 id : batch_dirty_) {
        const core::Book* b = core_.book(id);
        if (b == nullptr || b->index >= ipc::kMaxSymbols) {
            continue;
        }
        const core::BookView v = core_.view(id, ipc::kMdDepth);
        MdPending p{};
        p.seq = last_seq_;
        p.index = b->index;
        ipc::MdBook& m = p.book;
        m.seq = last_seq_;
        m.logical_time_ns = last_t_;
        m.symbol_id = id;
        m.model = static_cast<u8>(v.model);
        m.state = static_cast<u8>(v.state);
        m.last_price = v.last_price;
        m.reference = v.reference;
        m.volume = v.volume;
        m.turnover = b->turnover;
        m.trade_count = v.trade_count;
        m.indicative_price = v.indicative_price;
        m.indicative_volume = v.indicative_volume;
        m.next_auction_ns = v.model == MarketModel::Batch ? v.next_auction_ns : 0;
        m.halt_until_ns = v.state == TradingState::Halted ? v.halt_until_ns : 0;
        m.bid_count = static_cast<u32>(v.bids.size());
        m.ask_count = static_cast<u32>(v.asks.size());
        for (std::size_t i = 0; i < v.bids.size(); ++i) {
            m.bids[i] = ipc::MdLevel{v.bids[i].price, v.bids[i].quantity, v.bids[i].orders, 0};
        }
        for (std::size_t i = 0; i < v.asks.size(); ++i) {
            m.asks[i] = ipc::MdLevel{v.asks[i].price, v.asks[i].quantity, v.asks[i].orders, 0};
        }
        // Coalesce: a newer snapshot of the same book that is not yet released replaces it.
        if (!md_gate_.empty() && md_gate_.back().index == p.index && md_gate_.back().seq <= p.seq) {
            md_gate_.back() = p;
        } else {
            md_gate_.push_back(p);
        }
    }
    batch_dirty_.clear();
}

void Engine::deliver(Ring& r, const Slot& s) {
    if (s.header.seq <= r.joined_seq) {
        return;  // addressed to the previous owner of this ring key
    }
    if (!r.overflow.empty() || !r.out.try_push(s)) {
        if (r.overflow.size() >= kOverflowMax) {
            // A client that stops reading is disconnected, the way a kernel kills a process
            // that blows its memory quota - one slow reader never stalls the exchange.
            ++r.dropped;
            ClientSlot& cs = registry_->slots[r.slot];
            if (cs.generation == r.gen && cs.state.load() == static_cast<u32>(SlotState::Active)) {
                log("slot " + std::to_string(r.slot) + " is not reading its reports: disconnecting it");
                cs.state.store(static_cast<u32>(SlotState::Closing));
                registry_->change_counter.fetch_add(1);
            }
            return;
        }
        r.overflow.push_back(s);
        return;
    }
    r.pushed = true;
    ++r.msgs_out;
}

void Engine::flush_ring(Ring& r) {
    while (!r.overflow.empty() && r.out.try_push(r.overflow.front())) {
        r.overflow.pop_front();
        r.pushed = true;
        ++r.msgs_out;
    }
}

void Engine::release_gate() {
    const u64 durable = pipeline_ ? pipeline_->durable_seq() : last_seq_;
    while (!gate_.empty() && gate_.front().header.seq <= durable) {
        const Slot& o = gate_.front();
        if (o.header.session_id == 0) {
            bcast_batch_.push_back(o);
        } else if (Ring* r = ring_for_session(o.header.session_id)) {
            deliver(*r, o);
        }
        gate_.pop_front();
    }
    if (!bcast_batch_.empty()) {
        bcast_.publish(bcast_batch_);
        bcast_.wake();
        bcast_batch_.clear();
    }
    while (!md_gate_.empty() && md_gate_.front().seq <= durable) {
        md_->books[md_gate_.front().index].write(md_gate_.front().book);
        md_gate_.pop_front();
    }
    const i64 now_qpc = kx::win::qpc_now();
    while (!latency_gate_.empty() && latency_gate_.front().first <= durable) {
        const i64 start = static_cast<i64>(latency_gate_.front().second);
        if (start > 0 && start <= now_qpc) {
            const u64 ns = kx::win::qpc_to_ns(now_qpc - start, qpc_freq_);
            ++lat_hist_[bucket_of(ns)];
            lat_max_ns_ = std::max(lat_max_ns_, ns);
        }
        latency_gate_.pop_front();
    }
    for (auto& rp : rings_) {
        if (!rp) {
            continue;
        }
        Ring& r = *rp;
        flush_ring(r);
        if (r.pushed) {
            r.pushed = false;
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (r.out.header().consumer_waiting.load(std::memory_order_relaxed) != 0) {
                r.client_event.set();
                ++doorbells_;
            }
        }
        const u64 delivered = r.overflow.empty() ? durable : r.overflow.front().header.seq - 1;
        registry_->slots[r.slot].last_delivered_seq.store(std::min(delivered, durable), std::memory_order_release);
        bool released = false;
        while (!r.inflight.empty() && r.inflight.front().first <= durable) {
            r.in.release_to(r.inflight.front().second);
            r.inflight.pop_front();
            released = true;
        }
        if (released) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (r.in.header().producer_waiting.load(std::memory_order_relaxed) != 0) {
                r.space_event.set();
            }
        }
    }
}

// ----------------------------------------------------------------------------- idle

void Engine::park() {
    if (opts_.spin) {
        for (int i = 0; i < 64; ++i) {
            _mm_pause();
        }
        return;
    }
    u32 timeout_ms = 100;
    bool timer_armed = false;
    if (!opts_.external_clock) {
        const u64 d = core_.next_deadline_ns();
        if (d != core::kNever) {
            const u64 t = logical_now();
            if (d <= t) {
                return;  // already due
            }
            // A high-resolution waitable timer wakes us exactly at the next auction / expiry,
            // instead of polling on a fixed period.
            timer_.arm_after_ns(d - t);
            timer_armed = true;
        }
    }
    registry_->engine_waiting.store(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    const u64 durable = pipeline_ ? pipeline_->durable_seq() : last_seq_;
    bool work = any_died_.load() || registry_->change_counter.load() != last_change_ ||
                (!gate_.empty() && gate_.front().header.seq <= durable) ||
                (!md_gate_.empty() && md_gate_.front().seq <= durable);
    for (auto& r : rings_) {
        if (work) {
            break;
        }
        if (r) {
            // Unread input is only work while the admission window has room; otherwise we sleep
            // until the journal reports progress (its on_durable callback rings the doorbell).
            const bool window_open = opts_.window == 0 || last_seq_ - std::min(last_seq_, durable) < opts_.window;
            work = (r->in.unread() > 0 && window_open) || (!r->inflight.empty() && r->inflight.front().first <= durable) ||
                   !r->overflow.empty();
        }
    }
    if (!work) {
        const HANDLE hs[3] = {doorbell_.native(), kx::win::ShutdownSignal::instance().event(), timer_.native()};
        const auto which = kx::win::wait_any(std::span<const HANDLE>(hs, timer_armed ? 3 : 2), timeout_ms);
        ++parks_;
        if (which && *which == 0) {
            ++wakeups_;
        }
    }
    registry_->engine_waiting.store(0, std::memory_order_relaxed);
}

// ----------------------------------------------------------------------------- telemetry

void Engine::publish_status(bool force) {
    const u64 now = kx::win::wall_clock_ns();
    if (!force && now - last_status_ns_ < 100'000'000ULL) {
        return;
    }
    last_status_ns_ = now;
    registry_->heartbeat_ns.store(now, std::memory_order_release);
    if (now - last_rate_ns_ >= 1'000'000'000ULL) {
        rate_ = last_rate_ns_ == 0 ? 0 : (msgs_total_ - last_rate_msgs_) * 1'000'000'000ULL / (now - last_rate_ns_);
        last_rate_ns_ = now;
        last_rate_msgs_ = msgs_total_;
        fairness_ppm_ = sched_.fairness_ppm_and_roll();
        core_.sweep_ladders(3);  // physical memory housekeeping: give back idle ladder pages
    }
    static ipc::EngineStatus st;  // large: keep it off the stack
    st = ipc::EngineStatus{};
    st.pid = kx::win::current_pid();
    st.role = role_ == "primary" ? 1 : 2;
    st.epoch = epoch_;
    st.seq = last_seq_;
    st.logical_time_ns = last_t_;
    st.wall_time_ns = now;
    st.started_ns = started_ns_;
    st.msgs_total = msgs_total_;
    st.msgs_per_sec = rate_;
    const auto& cs = core_.stats();
    st.trades = cs.trades;
    st.orders = cs.orders_accepted;
    st.rejects = cs.orders_rejected;
    st.cancels = cs.cancels;
    st.auctions = cs.auctions;
    st.halts = cs.halts;
    st.parks = parks_;
    st.wakeups = wakeups_;
    st.doorbells_rung = doorbells_;
    st.ticks_injected = ticks_injected_;
    st.scheduler_policy = static_cast<u64>(sched_.policy());
    st.jain_fairness_ppm = fairness_ppm_;
    if (pipeline_) {
        const auto& js = pipeline_->stats();
        st.journal_records = js.records.load();
        st.journal_bytes = js.bytes.load();
        st.journal_commits = js.commits.load();
        st.journal_durable_seq = pipeline_->durable_seq();
        st.journal_group_avg_x100 = js.commits.load() == 0 ? 0 : js.group_total.load() * 100 / js.commits.load();
        st.journal_flush_p50_ns = js.flush_p50_ns.load();
        st.journal_flush_p99_ns = js.flush_p99_ns.load();
        st.journal_flush_max_ns = js.flush_max_ns.load();
    }
    st.gate_held = gate_.size();
    st.admission_window = opts_.window;
    st.window_stalls = window_stalls_;
    st.durability_mode = static_cast<u64>(opts_.durability);
    if (jring_) {
        st.replica_seq = jring_->header().reader_seq.load();
        st.checkpoint_seq = std::max(last_checkpoint_seq_, jring_->header().reader_checkpoint_seq.load());
        st.replica_state = st.replica_seq > 0 ? 1 : 0;
    }
    st.lat_p50_ns = percentile(lat_hist_, 0.50);
    st.lat_p99_ns = percentile(lat_hist_, 0.99);
    st.lat_p999_ns = percentile(lat_hist_, 0.999);
    st.lat_max_ns = lat_max_ns_;
    st.apply_p50_ns = percentile(apply_hist_, 0.50);
    st.apply_p99_ns = percentile(apply_hist_, 0.99);
    std::copy(lat_hist_.begin(), lat_hist_.end(), st.lat_hist);
    st.symbol_count = core_.symbol_count();
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (::GetProcessMemoryInfo(::GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        st.working_set_bytes = pmc.WorkingSetSize;
        st.commit_bytes = pmc.PrivateUsage;
        st.page_faults = pmc.PageFaultCount;
    }
    FILETIME c{};
    FILETIME e{};
    FILETIME k{};
    FILETIME u{};
    if (::GetProcessTimes(::GetCurrentProcess(), &c, &e, &k, &u)) {
        auto to_ns = [](FILETIME f) { return ((static_cast<u64>(f.dwHighDateTime) << 32) | f.dwLowDateTime) * 100; };
        st.cpu_user_ns = to_ns(u);
        st.cpu_kernel_ns = to_ns(k);
    }
    st.sequencer_cpu = ::GetCurrentProcessorNumber();
    u64 clients = 0;
    for (u32 i = 0; i < ipc::kMaxClients; ++i) {
        const Ring* r = rings_[i].get();
        if (r == nullptr) {
            continue;
        }
        ipc::ClientStatus& c2 = st.clients[clients++];
        const ClientSlot& slot = registry_->slots[i];
        c2.slot = i;
        c2.generation = r->gen;
        c2.pid = r->pid;
        c2.kind = slot.kind;
        std::memcpy(c2.name, slot.name, sizeof(c2.name));
        c2.in_depth = r->in.unread();
        c2.out_depth = r->out.size();
        c2.in_high_water = r->in.header().high_water.load();
        c2.out_full_events = r->out.header().full_events.load();
        c2.msgs_in = r->msgs_in;
        c2.msgs_out = r->msgs_out;
        c2.dropped = r->dropped;
        c2.tickets = sched_.entry(i).tickets;
        c2.pass = sched_.entry(i).pass;
        u32 sessions = 0;
        for (std::size_t sid = 1; sid < core_.session_count(); ++sid) {
            const core::Session* s = core_.session(static_cast<u32>(sid));
            sessions += (s != nullptr && s->alive && s->ring_slot == r->key) ? 1 : 0;
        }
        c2.sessions = sessions;
    }
    st.client_count = clients;
    for (std::size_t i = 0; i < core_.symbol_count() && i < ipc::kMaxSymbols; ++i) {
        const core::Book* b = core_.book_by_index(i);
        const auto bs = b->bids.stats();
        const auto as = b->asks.stats();
        ipc::LadderStatus& l = st.ladders[i];
        l.symbol_id = b->cfg.id;
        l.bits = b->cfg.ladder_bits;
        l.committed_pages = bs.committed_pages + as.committed_pages;
        l.total_pages = bs.total_pages + as.total_pages;
        l.live_levels = bs.live_levels + as.live_levels;
        l.commits = bs.commits + as.commits;
        l.decommits = bs.decommits + as.decommits;
        l.pool_used = b->pool.used();
        l.pool_high_water = b->pool.high_water();
        l.pool_committed_bytes = b->pool.committed_bytes();
    }
    status_->status.write(st);
}

void Engine::maybe_checkpoint(bool force) {
    if (!pipeline_) {
        return;
    }
    if (!force && (opts_.checkpoint_every == 0 || last_seq_ - last_checkpoint_seq_ < opts_.checkpoint_every)) {
        return;
    }
    if (last_seq_ == last_checkpoint_seq_) {
        return;
    }
    pipeline_->drain();
    journal::Checkpoint cp;
    cp.seq = last_seq_;
    cp.snapshot = core_.snapshot();
    cp.state_hash = core::fnv1a64(cp.snapshot.data(), cp.snapshot.size());
    cp.chain = pipeline_->chain();
    const auto path = journal::write_checkpoint(opts_.data_dir, cp);
    journal::prune_checkpoints(opts_.data_dir, 3);
    last_checkpoint_seq_ = last_seq_;
    log("checkpoint " + path.filename().string() + " (" + std::to_string(cp.snapshot.size() / 1024) + " KiB)");
}

}  // namespace kx::engine
