#pragma once
// HTTP/1.1 request parsing, response building and WebSocket (RFC 6455) framing.
// Pure functions over byte buffers: no sockets here, so all of it is unit-testable.

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kx::gw {

struct HttpRequest {
    std::string method;
    std::string target;  // raw, e.g. /api/book?symbol=KXOS
    std::string path;    // decoded path without the query
    std::map<std::string, std::string> query;
    std::map<std::string, std::string> headers;  // lower-case names
    std::string body;
    bool keep_alive{true};
    std::string header(const std::string& name) const {
        auto it = headers.find(name);
        return it == headers.end() ? std::string() : it->second;
    }
    std::string q(const std::string& name, const std::string& def = "") const {
        auto it = query.find(name);
        return it == query.end() ? def : it->second;
    }
};

enum class ParseStatus { Incomplete, Done, Error };

struct ParseResult {
    ParseStatus status{ParseStatus::Incomplete};
    std::size_t consumed{0};
    int error_code{400};
    std::string error;
};

struct HttpLimits {
    std::size_t max_header_bytes{16 * 1024};
    std::size_t max_body_bytes{64 * 1024};
};

// Parses one request from the front of 'buf'.
ParseResult parse_request(std::string_view buf, HttpRequest& out, const HttpLimits& limits);

std::string url_decode(std::string_view s);
std::map<std::string, std::string> parse_query(std::string_view q);

struct HttpResponse {
    int status{200};
    std::string content_type{"application/json"};
    std::string body;
    std::vector<std::pair<std::string, std::string>> extra_headers;
};

std::string_view status_text(int status) noexcept;
std::string serialize(const HttpResponse& r, bool keep_alive);
std::string header_block(int status, std::string_view content_type, std::uint64_t content_length, bool keep_alive,
                         const std::vector<std::pair<std::string, std::string>>& extra = {});

// ---- WebSocket
std::string base64_encode(const std::uint8_t* data, std::size_t n);
std::string websocket_accept_key(std::string_view client_key);  // SHA-1 via Windows CNG (BCrypt)
std::string random_token(std::size_t bytes);                    // hex, from the system RNG

enum class WsOpcode : std::uint8_t { Continuation = 0, Text = 1, Binary = 2, Close = 8, Ping = 9, Pong = 10 };

struct WsFrame {
    bool fin{true};
    WsOpcode opcode{WsOpcode::Text};
    std::string payload;
};

struct WsParse {
    ParseStatus status{ParseStatus::Incomplete};
    std::size_t consumed{0};
    std::string error;
};

// Client-to-server frames must be masked (RFC 6455 5.1); oversized frames are an error.
WsParse parse_ws_frame(std::string_view buf, WsFrame& out, std::size_t max_payload);
std::string ws_frame(WsOpcode op, std::string_view payload);

std::string_view mime_type(std::string_view extension) noexcept;

}  // namespace kx::gw
