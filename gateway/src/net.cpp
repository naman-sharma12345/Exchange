#include "net.hpp"

#include "kx/win/clock.hpp"
#include "kx/win/error.hpp"

#include <mswsock.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace kx::gw {

namespace {

constexpr ULONG_PTR kListenKey = 1;

[[noreturn]] void throw_wsa(const char* what) {
    throw std::runtime_error(std::string(what) + " failed: WSA error " + std::to_string(::WSAGetLastError()));
}

void* extension(SOCKET s, GUID guid) {
    void* fn = nullptr;
    DWORD bytes = 0;
    if (::WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof(guid), &fn, sizeof(fn), &bytes, nullptr,
                   nullptr) != 0) {
        throw_wsa("WSAIoctl(extension)");
    }
    return fn;
}

struct WinsockInit {
    WinsockInit() {
        WSADATA d{};
        if (::WSAStartup(MAKEWORD(2, 2), &d) != 0) {
            throw std::runtime_error("WSAStartup failed");
        }
    }
};

}  // namespace

Server::Server(ServerOptions opts, Handler& handler) : opts_(std::move(opts)), handler_(handler) {
    static WinsockInit init;
    port_ = kx::win::CompletionPort::create(1);
    listen_ = ::WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED);
    if (listen_ == INVALID_SOCKET) {
        throw_wsa("WSASocket");
    }
    BOOL excl = TRUE;  // no other process may steal the port (SO_REUSEADDR hijacking)
    ::setsockopt(listen_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(opts_.port);
    if (::inet_pton(AF_INET, opts_.bind.c_str(), &addr.sin_addr) != 1) {
        throw std::runtime_error("bad bind address " + opts_.bind);
    }
    if (::bind(listen_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        throw_wsa(("bind " + opts_.bind + ":" + std::to_string(opts_.port)).c_str());
    }
    if (::listen(listen_, SOMAXCONN) != 0) {
        throw_wsa("listen");
    }
    accept_ex_ = extension(listen_, WSAID_ACCEPTEX);
    get_addrs_ = extension(listen_, WSAID_GETACCEPTEXSOCKADDRS);
    transmit_file_ = extension(listen_, WSAID_TRANSMITFILE);
    port_.associate(reinterpret_cast<HANDLE>(listen_), kListenKey);
    for (std::uint32_t i = 0; i < opts_.accepts; ++i) {
        auto op = std::make_unique<IoOp>();
        op->kind = IoOp::Kind::Accept;
        post_accept(op.get());
        accepts_.push_back(std::move(op));
    }
}

Server::~Server() {
    for (auto& [id, c] : conns_) {
        if (c->s != INVALID_SOCKET) {
            ::closesocket(c->s);
            c->s = INVALID_SOCKET;
        }
        if (c->file != INVALID_HANDLE_VALUE) {
            ::CloseHandle(c->file);
        }
    }
    if (listen_ != INVALID_SOCKET) {
        ::closesocket(listen_);
    }
    for (auto& a : accepts_) {
        if (a->accept_socket != INVALID_SOCKET) {
            ::closesocket(a->accept_socket);
        }
    }
    // Let cancelled operations drain so no OVERLAPPED outlives its owner.
    OVERLAPPED_ENTRY e[64];
    for (int i = 0; i < 20; ++i) {
        if (port_.get_many(e, 10) == 0) {
            break;
        }
    }
}

void Server::post_accept(IoOp* op) {
    op->accept_socket = ::WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED);
    if (op->accept_socket == INVALID_SOCKET) {
        throw_wsa("WSASocket(accept)");
    }
    op->ov = OVERLAPPED{};
    DWORD bytes = 0;
    auto fn = reinterpret_cast<LPFN_ACCEPTEX>(accept_ex_);
    if (!fn(listen_, op->accept_socket, op->accept_buf, 0, sizeof(sockaddr_in6) + 16, sizeof(sockaddr_in6) + 16,
            &bytes, &op->ov) &&
        ::WSAGetLastError() != ERROR_IO_PENDING) {
        ::closesocket(op->accept_socket);
        op->accept_socket = INVALID_SOCKET;
        throw_wsa("AcceptEx");
    }
}

void Server::poll(std::uint32_t timeout_ms) {
    OVERLAPPED_ENTRY entries[128];
    const std::size_t n = port_.get_many(entries, timeout_ms);
    if (n > 0) {
        ++stats_.batches;
        stats_.completions += n;
    }
    for (std::size_t i = 0; i < n; ++i) {
        const OVERLAPPED_ENTRY& e = entries[i];
        if (e.lpCompletionKey >= kUserKeyBase) {
            handler_.on_user_completion(e.lpCompletionKey, e.dwNumberOfBytesTransferred, e.lpOverlapped);
            continue;
        }
        if (e.lpOverlapped == nullptr) {
            continue;
        }
        auto* op = CONTAINING_RECORD(e.lpOverlapped, IoOp, ov);
        const bool ok = e.Internal == 0;  // NTSTATUS of the operation
        const auto bytes = e.dwNumberOfBytesTransferred;
        switch (op->kind) {
            case IoOp::Kind::Accept:
                on_accept(op, ok);
                break;
            case IoOp::Kind::Recv:
                --op->conn->pending;
                op->conn->recv_pending = false;
                on_recv(*op->conn, ok, bytes);
                break;
            case IoOp::Kind::Send:
            case IoOp::Kind::File:
                --op->conn->pending;
                op->conn->send_pending = false;
                if (op->kind == IoOp::Kind::File) {
                    if (op->conn->file != INVALID_HANDLE_VALUE) {
                        ::CloseHandle(op->conn->file);
                        op->conn->file = INVALID_HANDLE_VALUE;
                    }
                    ++stats_.files_transmitted;
                    op->conn->sending.clear();
                    op->conn->sent_offset = 0;
                    stats_.bytes_out += bytes;
                    op->kind = IoOp::Kind::Send;
                    if (!ok) {
                        begin_close(*op->conn);
                    } else {
                        pump_send(*op->conn);
                    }
                } else {
                    on_send(*op->conn, ok, bytes);
                }
                break;
        }
    }
    graveyard_.clear();
    const std::uint64_t now = kx::win::now_ns();
    if (now - last_deadline_check_ > 250'000'000ULL) {
        last_deadline_check_ = now;
        enforce_deadlines();
    }
}

void Server::on_accept(IoOp* op, bool ok) {
    const SOCKET s = op->accept_socket;
    op->accept_socket = INVALID_SOCKET;
    if (ok && conns_.size() < opts_.max_connections) {
        ::setsockopt(s, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, reinterpret_cast<const char*>(&listen_), sizeof(listen_));
        BOOL nodelay = TRUE;
        ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        sockaddr* local = nullptr;
        sockaddr* remote = nullptr;
        int ll = 0;
        int rl = 0;
        reinterpret_cast<LPFN_GETACCEPTEXSOCKADDRS>(get_addrs_)(op->accept_buf, 0, sizeof(sockaddr_in6) + 16,
                                                                sizeof(sockaddr_in6) + 16, &local, &ll, &remote, &rl);
        auto c = std::make_unique<Conn>();
        c->id = next_id_++;
        c->s = s;
        if (remote != nullptr && remote->sa_family == AF_INET) {
            char ip[INET_ADDRSTRLEN]{};
            ::inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(remote)->sin_addr, ip, sizeof(ip));
            c->ip = ip;
        }
        c->recv_op.kind = IoOp::Kind::Recv;
        c->recv_op.conn = c.get();
        c->send_op.kind = IoOp::Kind::Send;
        c->send_op.conn = c.get();
        c->last_activity_ns = kx::win::now_ns();
        try {
            port_.associate(reinterpret_cast<HANDLE>(s), static_cast<ULONG_PTR>(c->id + 16));
        } catch (...) {
            ::closesocket(s);
            post_accept(op);
            return;
        }
        Conn& ref = *c;
        conns_.emplace(c->id, std::move(c));
        ++stats_.accepted;
        post_recv(ref);
    } else {
        if (ok) {
            ++stats_.rejected;
        }
        ::closesocket(s);
    }
    post_accept(op);
}

void Server::post_recv(Conn& c) {
    if (c.closing || c.recv_pending) {
        return;
    }
    c.recv_op.ov = OVERLAPPED{};
    WSABUF b{static_cast<ULONG>(sizeof(c.rbuf)), c.rbuf};
    DWORD flags = 0;
    ++c.pending;
    c.recv_pending = true;
    if (::WSARecv(c.s, &b, 1, nullptr, &flags, &c.recv_op.ov, nullptr) != 0 && ::WSAGetLastError() != WSA_IO_PENDING) {
        --c.pending;
        c.recv_pending = false;
        begin_close(c);
    }
}

void Server::on_recv(Conn& c, bool ok, std::uint32_t bytes) {
    if (!ok || bytes == 0 || c.closing) {
        begin_close(c);
        return;
    }
    stats_.bytes_in += bytes;
    c.last_activity_ns = kx::win::now_ns();
    if (c.in.empty() && !c.ws) {
        c.header_start_ns = c.last_activity_ns;
    }
    c.in.append(c.rbuf, bytes);
    process_input(c);
    if (!c.closing) {
        post_recv(c);
    }
}

void Server::process_input(Conn& c) {
    if (in_process_) {
        return;
    }
    in_process_ = true;
    while (!c.closing) {
        if (c.ws) {
            WsFrame f;
            const WsParse p = parse_ws_frame(c.in, f, opts_.max_ws_payload);
            if (p.status == ParseStatus::Incomplete) {
                break;
            }
            if (p.status == ParseStatus::Error) {
                enqueue(c, ws_frame(WsOpcode::Close, std::string("\x03\xEA", 2) + p.error));  // 1002
                c.close_after_send = true;
                pump_send(c);
                break;
            }
            c.in.erase(0, p.consumed);
            switch (f.opcode) {
                case WsOpcode::Ping:
                    enqueue(c, ws_frame(WsOpcode::Pong, f.payload));
                    pump_send(c);
                    break;
                case WsOpcode::Pong:
                    break;
                case WsOpcode::Close:
                    enqueue(c, ws_frame(WsOpcode::Close, f.payload.substr(0, 2)));
                    c.close_after_send = true;
                    pump_send(c);
                    break;
                case WsOpcode::Text:
                case WsOpcode::Binary:
                case WsOpcode::Continuation:
                    c.ws_partial += f.payload;
                    if (c.ws_partial.size() > opts_.max_ws_payload) {
                        begin_close(c);
                        break;
                    }
                    if (f.fin) {
                        ++stats_.ws_messages_in;
                        const std::string msg = std::move(c.ws_partial);
                        c.ws_partial.clear();
                        const ConnId id = c.id;
                        handler_.on_ws_message(id, msg);
                        if (!conns_.contains(id)) {
                            in_process_ = false;
                            return;
                        }
                    }
                    break;
            }
            continue;
        }
        if (c.awaiting) {
            break;  // one request at a time per connection; the next waits for this response
        }
        HttpRequest req;
        const ParseResult p = parse_request(c.in, req, opts_.limits);
        if (p.status == ParseStatus::Incomplete) {
            break;
        }
        if (p.status == ParseStatus::Error) {
            HttpResponse r;
            r.status = p.error_code;
            r.body = "{\"error\":\"" + p.error + "\"}";
            enqueue(c, serialize(r, false));
            c.close_after_send = true;
            pump_send(c);
            break;
        }
        c.in.erase(0, p.consumed);
        c.header_start_ns = kx::win::now_ns();
        c.awaiting = true;
        c.keep_alive = req.keep_alive;
        ++stats_.requests;
        const ConnId id = c.id;
        handler_.on_request(id, req);
        if (!conns_.contains(id)) {
            break;
        }
    }
    in_process_ = false;
}

void Server::respond(ConnId id, const HttpResponse& r) {
    Conn* c = find(id);
    if (c == nullptr || c->closing) {
        return;
    }
    enqueue(*c, serialize(r, c->keep_alive));
    c->awaiting = false;
    if (!c->keep_alive) {
        c->close_after_send = true;
    }
    pump_send(*c);
    if (!c->in.empty()) {
        process_input(*c);
    }
}

void Server::send_file(ConnId id, const std::filesystem::path& path, std::string_view content_type,
                       const std::vector<std::pair<std::string, std::string>>& extra) {
    Conn* c = find(id);
    if (c == nullptr || c->closing) {
        return;
    }
    HANDLE f = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                             FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        HttpResponse r;
        r.status = 404;
        r.body = "{\"error\":\"not found\"}";
        respond(id, r);
        return;
    }
    LARGE_INTEGER size{};
    ::GetFileSizeEx(f, &size);
    std::string head = header_block(200, content_type, static_cast<std::uint64_t>(size.QuadPart), c->keep_alive, extra);
    c->awaiting = false;
    if (!c->keep_alive) {
        c->close_after_send = true;
    }
    if (c->send_pending || !c->outq.empty() || size.QuadPart > (1LL << 30)) {
        // Something is already in flight: fall back to a buffered copy.
        std::string body(static_cast<std::size_t>(std::min<LONGLONG>(size.QuadPart, 1LL << 30)), '\0');
        DWORD got = 0;
        ::ReadFile(f, body.data(), static_cast<DWORD>(body.size()), &got, nullptr);
        ::CloseHandle(f);
        body.resize(got);
        enqueue(*c, head + body);
        pump_send(*c);
        return;
    }
    c->file = f;
    c->file_head = std::move(head);
    c->send_op.kind = IoOp::Kind::File;
    c->send_op.ov = OVERLAPPED{};
    TRANSMIT_FILE_BUFFERS tb{};
    tb.Head = c->file_head.data();
    tb.HeadLength = static_cast<DWORD>(c->file_head.size());
    ++c->pending;
    c->send_pending = true;
    auto fn = reinterpret_cast<LPFN_TRANSMITFILE>(transmit_file_);
    if (!fn(c->s, f, 0, 0, &c->send_op.ov, &tb, 0) && ::WSAGetLastError() != ERROR_IO_PENDING) {
        --c->pending;
        c->send_pending = false;
        c->send_op.kind = IoOp::Kind::Send;
        ::CloseHandle(f);
        c->file = INVALID_HANDLE_VALUE;
        begin_close(*c);
    }
}

bool Server::upgrade_websocket(ConnId id, const HttpRequest& req) {
    Conn* c = find(id);
    if (c == nullptr) {
        return false;
    }
    const std::string key = req.header("sec-websocket-key");
    std::string upgrade = req.header("upgrade");
    std::transform(upgrade.begin(), upgrade.end(), upgrade.begin(), [](char ch) { return static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); });
    if (key.empty() || upgrade != "websocket" || req.header("sec-websocket-version") != "13") {
        HttpResponse r;
        r.status = 400;
        r.body = "{\"error\":\"not a websocket handshake\"}";
        respond(id, r);
        return false;
    }
    std::string h = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                    "Sec-WebSocket-Accept: " + websocket_accept_key(key) + "\r\n\r\n";
    enqueue(*c, std::move(h));
    c->ws = true;
    c->awaiting = false;
    ++ws_count_;
    ++stats_.ws_upgrades;
    pump_send(*c);
    handler_.on_ws_open(id);
    return true;
}

bool Server::ws_send(ConnId id, std::string_view text) {
    Conn* c = find(id);
    if (c == nullptr || !c->ws || c->closing) {
        return false;
    }
    if (c->outq_bytes > opts_.max_send_queue) {
        // The browser stopped reading: dropping it protects everyone else's memory.
        ++stats_.slow_consumers;
        begin_close(*c);
        return false;
    }
    ++stats_.ws_messages_out;
    enqueue(*c, ws_frame(WsOpcode::Text, text));
    pump_send(*c);
    return true;
}

void Server::enqueue(Conn& c, std::string data) {
    c.outq_bytes += data.size();
    c.outq.push_back(std::move(data));
}

void Server::pump_send(Conn& c) {
    if (c.send_pending || c.closing) {
        return;
    }
    if (c.sending.size() == c.sent_offset) {
        c.sending.clear();
        c.sent_offset = 0;
        // Coalesce queued messages into one send (fewer syscalls, fewer packets).
        while (!c.outq.empty() && c.sending.size() < 256 * 1024) {
            c.outq_bytes -= c.outq.front().size();
            c.sending += c.outq.front();
            c.outq.pop_front();
        }
    }
    if (c.sending.empty()) {
        if (c.close_after_send) {
            begin_close(c);
        }
        return;
    }
    c.send_op.ov = OVERLAPPED{};
    WSABUF b{static_cast<ULONG>(c.sending.size() - c.sent_offset), c.sending.data() + c.sent_offset};
    ++c.pending;
    c.send_pending = true;
    if (::WSASend(c.s, &b, 1, nullptr, 0, &c.send_op.ov, nullptr) != 0 && ::WSAGetLastError() != WSA_IO_PENDING) {
        --c.pending;
        c.send_pending = false;
        begin_close(c);
    }
}

void Server::on_send(Conn& c, bool ok, std::uint32_t bytes) {
    if (!ok) {
        begin_close(c);
        return;
    }
    stats_.bytes_out += bytes;
    c.sent_offset += bytes;
    pump_send(c);
    maybe_free(c);
}

void Server::begin_close(Conn& c) {
    if (!c.closing) {
        c.closing = true;
        if (c.ws) {
            --ws_count_;
            handler_.on_ws_close(c.id);
        }
        if (c.s != INVALID_SOCKET) {
            ::shutdown(c.s, SD_BOTH);
            ::closesocket(c.s);  // cancels outstanding I/O: their completions arrive with errors
            c.s = INVALID_SOCKET;
        }
    }
    maybe_free(c);
}

void Server::maybe_free(Conn& c) {
    if (c.closing && c.pending == 0) {
        if (c.file != INVALID_HANDLE_VALUE) {
            ::CloseHandle(c.file);
            c.file = INVALID_HANDLE_VALUE;
        }
        auto it = conns_.find(c.id);
        if (it != conns_.end()) {
            graveyard_.push_back(std::move(it->second));  // freed after this completion batch
            conns_.erase(it);
        }
    }
}

void Server::close(ConnId id) {
    if (Conn* c = find(id)) {
        begin_close(*c);
    }
}

void Server::enforce_deadlines() {
    const std::uint64_t now = kx::win::now_ns();
    std::vector<Conn*> doomed;
    for (auto& [id, c] : conns_) {
        if (c->closing || c->ws || c->awaiting) {
            continue;
        }
        const bool partial = !c->in.empty();
        if (partial && now - c->header_start_ns > std::uint64_t{opts_.header_timeout_ms} * 1'000'000ULL) {
            doomed.push_back(c.get());  // slowloris: header trickling in forever
        } else if (!partial && now - c->last_activity_ns > std::uint64_t{opts_.idle_timeout_ms} * 1'000'000ULL) {
            doomed.push_back(c.get());
        }
    }
    for (Conn* c : doomed) {
        ++stats_.timeouts;
        if (!c->in.empty() && !c->send_pending) {
            HttpResponse r;
            r.status = 408;
            r.body = "{\"error\":\"request timeout\"}";
            enqueue(*c, serialize(r, false));
            c->close_after_send = true;
            pump_send(*c);
        } else {
            begin_close(*c);
        }
    }
}

Server::Conn* Server::find(ConnId id) const {
    auto it = conns_.find(id);
    return it == conns_.end() ? nullptr : it->second.get();
}

std::string Server::peer(ConnId id) const {
    const Conn* c = find(id);
    return c ? c->ip : std::string();
}

std::size_t Server::queued_bytes(ConnId id) const {
    const Conn* c = find(id);
    return c ? c->outq_bytes + (c->sending.size() - c->sent_offset) : 0;
}

}  // namespace kx::gw
