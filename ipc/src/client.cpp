#include "kx/ipc/client.hpp"

#include "kx/win/clock.hpp"
#include "kx/win/error.hpp"
#include "kx/win/process.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace kx::ipc {

using namespace kx::schema;

Client Client::connect(const ConnectOptions& opts) {
    Client c;
    c.inst_ = opts.instance;
    // 1. The engine creates the registry; wait for it (the engine may still be starting).
    const u64 deadline = kx::win::now_ns() + static_cast<u64>(opts.wait_for_engine_ms) * 1'000'000ULL;
    while (true) {
        try {
            c.registry_section_ = kx::win::SharedSection::open(section_name(opts.instance, "registry"));
            c.registry_ = c.registry_section_.as<RegistryHeader>();
            if (c.registry_->magic == kRegistryMagic) {
                break;
            }
        } catch (const kx::win::Win32Error&) {
        }
        if (kx::win::now_ns() > deadline) {
            throw std::runtime_error("no KernelX engine is running for instance '" + opts.instance + "'");
        }
        ::Sleep(20);
    }
    c.doorbell_ = kx::win::Event::open(doorbell_name(opts.instance));

    // 2. Claim a free slot with a CAS: the registry is a lock-free allocator.
    RegistryHeader& reg = *c.registry_;
    std::optional<u32> claimed;
    for (u32 i = 0; i < reg.max_clients && !claimed; ++i) {
        u32 expected = static_cast<u32>(SlotState::Free);
        if (reg.slots[i].state.compare_exchange_strong(expected, static_cast<u32>(SlotState::Claimed),
                                                       std::memory_order_acq_rel)) {
            claimed = i;
        }
    }
    if (!claimed) {
        c.registry_ = nullptr;
        throw std::runtime_error("all 64 client slots are in use");
    }
    ClientSlot& slot = reg.slots[*claimed];
    c.slot_ = *claimed;
    c.gen_ = slot.generation + 1;
    slot.generation = c.gen_;
    slot.pid = kx::win::current_pid();
    slot.kind = static_cast<u32>(opts.kind);
    std::memset(slot.name, 0, sizeof(slot.name));
    std::memcpy(slot.name, opts.name.data(), std::min(opts.name.size(), sizeof(slot.name) - 1));
    slot.in_capacity = opts.in_capacity;
    slot.out_capacity = opts.out_capacity;
    slot.tickets = opts.tickets;
    slot.last_delivered_seq.store(0, std::memory_order_relaxed);
    slot.attached_epoch.store(0, std::memory_order_relaxed);  // a new connection: no engine has seen it
    slot.claimed_at_ns.store(kx::win::wall_clock_ns(), std::memory_order_relaxed);

    // 3. Build both rings and the wake-up events. Names carry the generation, so a stale
    //    engine can never attach to a previous owner's rings.
    try {
        c.in_section_ = kx::win::SharedSection::create(ring_name(opts.instance, c.slot_, c.gen_, true),
                                                      SpscRing::bytes_for(opts.in_capacity));
        c.out_section_ = kx::win::SharedSection::create(ring_name(opts.instance, c.slot_, c.gen_, false),
                                                       SpscRing::bytes_for(opts.out_capacity));
        c.in_ = SpscRing(c.in_section_.data(), opts.in_capacity, true);
        c.out_ = SpscRing(c.out_section_.data(), opts.out_capacity, true);
        c.my_event_ = kx::win::Event::create(kx::win::ResetMode::Auto, false,
                                             client_event_name(opts.instance, c.slot_, c.gen_));
        c.space_event_ = kx::win::Event::create(kx::win::ResetMode::Auto, false,
                                                client_space_event_name(opts.instance, c.slot_, c.gen_));
    } catch (...) {
        slot.state.store(static_cast<u32>(SlotState::Free), std::memory_order_release);
        c.registry_ = nullptr;
        throw;
    }
    // 4. Publish: the engine attaches on its next pass.
    slot.state.store(static_cast<u32>(SlotState::Active), std::memory_order_release);
    reg.change_counter.fetch_add(1, std::memory_order_acq_rel);
    c.ring_engine();
    return c;
}

Client::~Client() { close(); }

Client::Client(Client&& o) noexcept { *this = std::move(o); }

Client& Client::operator=(Client&& o) noexcept {
    if (this != &o) {
        close();
        inst_ = std::move(o.inst_);
        registry_section_ = std::move(o.registry_section_);
        registry_ = std::exchange(o.registry_, nullptr);
        in_section_ = std::move(o.in_section_);
        out_section_ = std::move(o.out_section_);
        in_ = o.in_;
        out_ = o.out_;
        my_event_ = std::move(o.my_event_);
        space_event_ = std::move(o.space_event_);
        doorbell_ = std::move(o.doorbell_);
        slot_ = o.slot_;
        gen_ = o.gen_;
        next_request_ = o.next_request_;
        backlog_ = std::move(o.backlog_);
    }
    return *this;
}

void Client::close() {
    if (registry_ == nullptr) {
        return;
    }
    ClientSlot& slot = registry_->slots[slot_];
    if (slot.generation == gen_ && slot.state.load(std::memory_order_acquire) == static_cast<u32>(SlotState::Active)) {
        slot.state.store(static_cast<u32>(SlotState::Closing), std::memory_order_release);
        registry_->change_counter.fetch_add(1, std::memory_order_acq_rel);
        ring_engine();
    }
    registry_ = nullptr;
}

void Client::ring_engine() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (registry_->engine_waiting.load(std::memory_order_relaxed) != 0) {
        doorbell_.set();
    }
}

bool Client::engine_alive() const noexcept {
    if (registry_ == nullptr || registry_->engine_state.load(std::memory_order_acquire) != 2) {
        return false;
    }
    const u64 hb = registry_->heartbeat_ns.load(std::memory_order_acquire);
    return kx::win::wall_clock_ns() - hb < 3'000'000'000ULL;
}

bool Client::connected() const noexcept {
    if (registry_ == nullptr) {
        return false;
    }
    const ClientSlot& slot = registry_->slots[slot_];
    const auto st = static_cast<SlotState>(slot.state.load(std::memory_order_acquire));
    return slot.generation == gen_ && (st == SlotState::Claimed || st == SlotState::Active);
}

bool Client::send(const Slot& original, u32 timeout_ms) {
    Slot s = original;
    stamp_ingress(s, static_cast<u64>(kx::win::qpc_now()));
    if (in_.try_push(s)) {
        ring_engine();
        return true;
    }
    // Full: the engine is behind (or our scheduler share is used up). Back off on our event.
    const u64 deadline = kx::win::now_ns() + static_cast<u64>(timeout_ms) * 1'000'000ULL;
    while (kx::win::now_ns() < deadline) {
        ring_engine();
        auto has_space = [&] { return in_.size() < in_.capacity(); };
        park(in_.header().producer_waiting, space_event_, 5, has_space);
        if (in_.try_push(s)) {
            ring_engine();
            return true;
        }
    }
    return false;
}

std::size_t Client::send_batch(std::span<const Slot> slots) {
    const u64 q = static_cast<u64>(kx::win::qpc_now());
    Slot buf[64];
    std::size_t n = 0;
    while (n < slots.size()) {
        const std::size_t k = std::min<std::size_t>(64, slots.size() - n);
        for (std::size_t i = 0; i < k; ++i) {
            buf[i] = slots[n + i];
            stamp_ingress(buf[i], q);
        }
        const std::size_t pushed = in_.try_push(std::span<const Slot>(buf, k));
        n += pushed;
        if (pushed < k) {
            break;
        }
    }
    if (n > 0) {
        ring_engine();
    }
    return n;
}

std::size_t Client::receive(std::span<Slot> out) noexcept {
    std::size_t n = 0;
    while (n < out.size() && !backlog_.empty()) {
        out[n++] = backlog_.front();
        backlog_.erase(backlog_.begin());
    }
    return n + out_.try_pop(out.subspan(n));
}

bool Client::wait(u32 timeout_ms) {
    if (!backlog_.empty()) {
        return true;
    }
    return park(out_.header().consumer_waiting, my_event_, timeout_ms, [&] { return !out_.empty(); });
}

std::optional<Client::LogonResult> Client::logon(std::string_view username, u32 privileges, u32 timeout_ms,
                                                 bool cancel_on_disconnect) {
    Logon l{};
    l.request_id = next_request_++;
    set_str(l.username, username);
    l.ring_slot = ring_key(slot_, gen_);
    l.privileges = privileges;
    l.scheduler_tickets = registry_->slots[slot_].tickets;
    l.cancel_on_disconnect = cancel_on_disconnect ? 1 : 0;
    if (!send(l, 0, timeout_ms)) {
        return std::nullopt;
    }
    const u64 deadline = kx::win::now_ns() + static_cast<u64>(timeout_ms) * 1'000'000ULL;
    Slot buf[64];
    while (kx::win::now_ns() < deadline) {
        const std::size_t n = out_.try_pop(buf);
        for (std::size_t i = 0; i < n; ++i) {
            if (buf[i].type() == MsgType::LogonReply && buf[i].get<LogonReply>().request_id == l.request_id) {
                const auto& r = buf[i].get<LogonReply>();
                // Anything after the reply stays queued for the caller, in order.
                backlog_.insert(backlog_.end(), buf + i + 1, buf + n);
                if (r.reject_reason != RejectReason::None) {
                    return std::nullopt;
                }
                return LogonResult{r.session_id, r.account_id};
            }
            backlog_.push_back(buf[i]);
        }
        if (n == 0) {
            wait(20);
        }
    }
    return std::nullopt;
}

}  // namespace kx::ipc
