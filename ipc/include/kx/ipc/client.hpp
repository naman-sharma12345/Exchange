#pragma once
// Client side of the KernelX IPC protocol: claim a registry slot, build the two rings, and
// talk to the engine through them. Used by agents, the gateway, feeds, replay tools and tests.

#include "kx/ipc/layout.hpp"
#include "kx/ipc/spsc_ring.hpp"
#include "kx/win/shared_section.hpp"
#include "kx/win/sync.hpp"

#include <optional>
#include <span>
#include <string>
#include <vector>

namespace kx::ipc {

struct ConnectOptions {
    std::string instance{"main"};
    std::string name{"client"};
    schema::ClientKind kind{schema::ClientKind::Agent};
    u32 in_capacity{1u << 12};    // client -> engine slots
    u32 out_capacity{1u << 14};   // engine -> client slots
    u32 tickets{100};
    u32 wait_for_engine_ms{5'000};
};

class Client {
public:
    static Client connect(const ConnectOptions& opts);

    Client() = default;
    ~Client();
    Client(Client&&) noexcept;
    Client& operator=(Client&&) noexcept;
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    explicit operator bool() const noexcept { return registry_ != nullptr; }
    u32 slot() const noexcept { return slot_; }
    u32 generation() const noexcept { return gen_; }
    const std::string& instance() const noexcept { return inst_; }

    // Publishes one message (header.session_id = the sending session). Waits up to timeout_ms
    // for space if the ring is full; returns false if it stayed full.
    bool send(const schema::Slot& s, u32 timeout_ms = 1'000);
    template <class M>
    bool send(const M& msg, u32 session, u32 timeout_ms = 1'000) {
        return send(schema::make_slot(msg, session), timeout_ms);
    }
    // Batch publish: one doorbell for the whole batch.
    std::size_t send_batch(std::span<const schema::Slot> slots);

    // Non-blocking receive of engine -> client messages.
    std::size_t receive(std::span<schema::Slot> out) noexcept;
    // Parks until something arrives (true) or the timeout passes (false).
    bool wait(u32 timeout_ms);

    // Convenience: Logon and wait for the reply. Returns {session id, account id}.
    struct LogonResult {
        u32 session_id{0};
        u32 account_id{0};
    };
    std::optional<LogonResult> logon(std::string_view username, u32 privileges, u32 timeout_ms = 5'000,
                                     bool cancel_on_disconnect = true);
    // Messages received while waiting inside logon() are kept here for the caller.
    std::vector<schema::Slot>& backlog() noexcept { return backlog_; }

    RegistryHeader& registry() const noexcept { return *registry_; }
    SpscRing& inbound() noexcept { return in_; }
    SpscRing& outbound() noexcept { return out_; }
    bool engine_alive() const noexcept;
    // False once the engine has taken this connection away (slot freed, closed or reused),
    // e.g. after it disconnected a client that stopped reading its reports.
    bool connected() const noexcept;

    // Leaves gracefully (the engine cancels this client's cancel-on-disconnect orders).
    void close();

private:
    void ring_engine();

    std::string inst_;
    kx::win::SharedSection registry_section_;
    RegistryHeader* registry_{nullptr};
    kx::win::SharedSection in_section_;
    kx::win::SharedSection out_section_;
    SpscRing in_;
    SpscRing out_;
    kx::win::Event my_event_;     // engine -> me: data available
    kx::win::Event space_event_;  // engine -> me: inbound ring has space again
    kx::win::Event doorbell_;     // me -> engine
    u32 slot_{0};
    u32 gen_{0};
    u64 next_request_{1};
    std::vector<schema::Slot> backlog_;
};

}  // namespace kx::ipc
