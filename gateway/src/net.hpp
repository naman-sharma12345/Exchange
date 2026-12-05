#pragma once
// One-thread IOCP server: AcceptEx, WSARecv/WSASend and TransmitFile, all completing on one
// I/O completion port that the gateway's event loop drains with GetQueuedCompletionStatusEx.
// No thread per connection, no select(): the kernel queues finished I/O and we pick it up in
// batches. Slowloris and idle connections are cut by deadlines, slow WebSocket readers by a
// per-connection send-queue cap.

#include "http.hpp"

#include "kx/win/iocp.hpp"
#include "kx/win/win.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kx::gw {

using ConnId = std::uint64_t;

struct ServerOptions {
    std::string bind{"127.0.0.1"};
    std::uint16_t port{8080};
    std::uint32_t max_connections{2048};
    std::uint32_t header_timeout_ms{10'000};  // a request header must arrive within this (slowloris)
    std::uint32_t idle_timeout_ms{120'000};   // keep-alive HTTP connections
    std::size_t max_ws_payload{64 * 1024};
    std::size_t max_send_queue{8u << 20};     // a WebSocket reader this far behind is disconnected
    std::uint32_t accepts{16};                // AcceptEx operations kept posted
    HttpLimits limits;
};

class Handler {
public:
    virtual ~Handler() = default;
    // Answer with Server::respond / send_file / upgrade_websocket, now or later (deferred).
    virtual void on_request(ConnId id, const HttpRequest& req) = 0;
    virtual void on_ws_open(ConnId) {}
    virtual void on_ws_message(ConnId id, std::string_view text) = 0;
    virtual void on_ws_close(ConnId id) = 0;
    // Completions posted to the port by other threads (key >= kUserKeyBase).
    virtual void on_user_completion(ULONG_PTR /*key*/, std::uint32_t /*bytes*/, OVERLAPPED* /*ov*/) {}
};

inline constexpr ULONG_PTR kUserKeyBase = 1ULL << 48;

struct ServerStats {
    std::uint64_t accepted{0};
    std::uint64_t rejected{0};
    std::uint64_t requests{0};
    std::uint64_t ws_upgrades{0};
    std::uint64_t ws_messages_in{0};
    std::uint64_t ws_messages_out{0};
    std::uint64_t bytes_in{0};
    std::uint64_t bytes_out{0};
    std::uint64_t files_transmitted{0};
    std::uint64_t timeouts{0};
    std::uint64_t slow_consumers{0};
    std::uint64_t completions{0};
    std::uint64_t batches{0};
};

class Server {
public:
    Server(ServerOptions opts, Handler& handler);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Waits up to timeout_ms for completions, dispatches them, then enforces deadlines.
    void poll(std::uint32_t timeout_ms);

    void respond(ConnId id, const HttpResponse& r);
    // Static file via TransmitFile (headers + file in one kernel call).
    void send_file(ConnId id, const std::filesystem::path& path, std::string_view content_type,
                   const std::vector<std::pair<std::string, std::string>>& extra = {});
    bool upgrade_websocket(ConnId id, const HttpRequest& req);
    bool ws_send(ConnId id, std::string_view text);
    void close(ConnId id);

    bool alive(ConnId id) const { return conns_.contains(id); }
    std::string peer(ConnId id) const;
    std::size_t connection_count() const noexcept { return conns_.size(); }
    std::size_t websocket_count() const noexcept { return ws_count_; }
    std::size_t queued_bytes(ConnId id) const;
    const ServerStats& stats() const noexcept { return stats_; }
    kx::win::CompletionPort& port() noexcept { return port_; }
    std::uint16_t port_number() const noexcept { return opts_.port; }

private:
    struct Conn;
    struct IoOp {
        OVERLAPPED ov{};
        enum class Kind : std::uint8_t { Accept, Recv, Send, File } kind{Kind::Recv};
        Conn* conn{nullptr};
        SOCKET accept_socket{INVALID_SOCKET};
        char accept_buf[2 * (sizeof(sockaddr_in6) + 16)]{};
    };
    struct Conn {
        ConnId id{0};
        SOCKET s{INVALID_SOCKET};
        std::string ip;
        IoOp recv_op;
        IoOp send_op;
        char rbuf[16 * 1024]{};
        std::string in;
        std::deque<std::string> outq;
        std::size_t outq_bytes{0};
        std::string sending;
        std::size_t sent_offset{0};
        HANDLE file{INVALID_HANDLE_VALUE};
        std::string file_head;
        bool send_pending{false};
        bool recv_pending{false};
        bool closing{false};
        bool ws{false};
        bool awaiting{false};
        bool close_after_send{false};
        bool keep_alive{true};
        std::string ws_partial;
        std::uint64_t last_activity_ns{0};
        std::uint64_t header_start_ns{0};
        int pending{0};
    };

    void post_accept(IoOp* op);
    void on_accept(IoOp* op, bool ok);
    void on_recv(Conn& c, bool ok, std::uint32_t bytes);
    void on_send(Conn& c, bool ok, std::uint32_t bytes);
    void post_recv(Conn& c);
    void enqueue(Conn& c, std::string data);
    void pump_send(Conn& c);
    void process_input(Conn& c);
    void begin_close(Conn& c);
    void maybe_free(Conn& c);
    void enforce_deadlines();
    Conn* find(ConnId id) const;

    ServerOptions opts_;
    Handler& handler_;
    kx::win::CompletionPort port_;
    SOCKET listen_{INVALID_SOCKET};
    void* accept_ex_{nullptr};
    void* get_addrs_{nullptr};
    void* transmit_file_{nullptr};
    std::vector<std::unique_ptr<IoOp>> accepts_;
    std::unordered_map<ConnId, std::unique_ptr<Conn>> conns_;
    std::vector<std::unique_ptr<Conn>> graveyard_;
    ConnId next_id_{1};
    std::size_t ws_count_{0};
    std::uint64_t last_deadline_check_{0};
    bool in_process_{false};
    ServerStats stats_;
};

}  // namespace kx::gw
