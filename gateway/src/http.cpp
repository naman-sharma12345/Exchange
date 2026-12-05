#include "http.hpp"

#include "kx/win/win.hpp"

#include <bcrypt.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <stdexcept>

namespace kx::gw {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

}  // namespace

std::string url_decode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && hex_value(s[i + 1]) >= 0 && hex_value(s[i + 2]) >= 0) {
            out += static_cast<char>(hex_value(s[i + 1]) * 16 + hex_value(s[i + 2]));
            i += 2;
        } else if (s[i] == '+') {
            out += ' ';
        } else {
            out += s[i];
        }
    }
    return out;
}

std::map<std::string, std::string> parse_query(std::string_view q) {
    std::map<std::string, std::string> out;
    while (!q.empty()) {
        const auto amp = q.find('&');
        const std::string_view part = q.substr(0, amp);
        if (!part.empty()) {
            const auto eq = part.find('=');
            if (eq == std::string_view::npos) {
                out[url_decode(part)] = "";
            } else {
                out[url_decode(part.substr(0, eq))] = url_decode(part.substr(eq + 1));
            }
        }
        if (amp == std::string_view::npos) {
            break;
        }
        q.remove_prefix(amp + 1);
    }
    return out;
}

ParseResult parse_request(std::string_view buf, HttpRequest& out, const HttpLimits& limits) {
    ParseResult r;
    const auto end = buf.find("\r\n\r\n");
    if (end == std::string_view::npos) {
        if (buf.size() > limits.max_header_bytes) {
            r.status = ParseStatus::Error;
            r.error_code = 431;
            r.error = "request header too large";
        }
        return r;
    }
    if (end > limits.max_header_bytes) {
        r.status = ParseStatus::Error;
        r.error_code = 431;
        r.error = "request header too large";
        return r;
    }
    out = HttpRequest{};
    std::string_view head = buf.substr(0, end);
    const auto line_end = head.find("\r\n");
    const std::string_view request_line = head.substr(0, line_end);
    const auto sp1 = request_line.find(' ');
    const auto sp2 = sp1 == std::string_view::npos ? sp1 : request_line.find(' ', sp1 + 1);
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos) {
        r.status = ParseStatus::Error;
        r.error = "malformed request line";
        return r;
    }
    out.method = std::string(request_line.substr(0, sp1));
    out.target = std::string(request_line.substr(sp1 + 1, sp2 - sp1 - 1));
    const std::string_view version = request_line.substr(sp2 + 1);
    if (version != "HTTP/1.1" && version != "HTTP/1.0") {
        r.status = ParseStatus::Error;
        r.error_code = 505;
        r.error = "unsupported HTTP version";
        return r;
    }
    if (out.target.empty() || out.target[0] != '/') {
        r.status = ParseStatus::Error;
        r.error = "bad request target";
        return r;
    }
    const auto qpos = out.target.find('?');
    out.path = url_decode(std::string_view(out.target).substr(0, qpos));
    if (qpos != std::string::npos) {
        out.query = parse_query(std::string_view(out.target).substr(qpos + 1));
    }
    std::string_view rest = line_end == std::string_view::npos ? std::string_view{} : head.substr(line_end + 2);
    while (!rest.empty()) {
        const auto le = rest.find("\r\n");
        const std::string_view line = rest.substr(0, le);
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0) {
            r.status = ParseStatus::Error;
            r.error = "malformed header";
            return r;
        }
        out.headers[lower(trim(line.substr(0, colon)))] = std::string(trim(line.substr(colon + 1)));
        if (le == std::string_view::npos) {
            break;
        }
        rest.remove_prefix(le + 2);
    }
    if (!out.header("transfer-encoding").empty()) {
        r.status = ParseStatus::Error;
        r.error_code = 501;
        r.error = "chunked request bodies are not supported";
        return r;
    }
    std::size_t length = 0;
    if (const std::string cl = out.header("content-length"); !cl.empty()) {
        try {
            length = std::stoul(cl);
        } catch (...) {
            r.status = ParseStatus::Error;
            r.error = "bad content-length";
            return r;
        }
    }
    if (length > limits.max_body_bytes) {
        r.status = ParseStatus::Error;
        r.error_code = 413;
        r.error = "request body too large";
        return r;
    }
    const std::size_t total = end + 4 + length;
    if (buf.size() < total) {
        return r;  // body incomplete
    }
    out.body = std::string(buf.substr(end + 4, length));
    const std::string conn = lower(out.header("connection"));
    out.keep_alive = version == "HTTP/1.1" ? conn != "close" : conn == "keep-alive";
    r.status = ParseStatus::Done;
    r.consumed = total;
    return r;
}

std::string_view status_text(int s) noexcept {
    switch (s) {
        case 101: return "Switching Protocols";
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        case 505: return "HTTP Version Not Supported";
        default: return "Unknown";
    }
}

std::string header_block(int status, std::string_view content_type, std::uint64_t content_length, bool keep_alive,
                         const std::vector<std::pair<std::string, std::string>>& extra) {
    std::string h;
    h.reserve(256);
    h += "HTTP/1.1 ";
    h += std::to_string(status);
    h += ' ';
    h += status_text(status);
    h += "\r\nServer: KernelX-gateway\r\nContent-Type: ";
    h += content_type;
    h += "\r\nContent-Length: ";
    h += std::to_string(content_length);
    h += keep_alive ? "\r\nConnection: keep-alive" : "\r\nConnection: close";
    h += "\r\nX-Content-Type-Options: nosniff";
    for (const auto& [k, v] : extra) {
        h += "\r\n";
        h += k;
        h += ": ";
        h += v;
    }
    h += "\r\n\r\n";
    return h;
}

std::string serialize(const HttpResponse& r, bool keep_alive) {
    std::string out = header_block(r.status, r.content_type, r.body.size(), keep_alive, r.extra_headers);
    out += r.body;
    return out;
}

std::string base64_encode(const std::uint8_t* d, std::size_t n) {
    static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((n + 2) / 3 * 4);
    for (std::size_t i = 0; i < n; i += 3) {
        const std::uint32_t b0 = d[i];
        const std::uint32_t b1 = i + 1 < n ? d[i + 1] : 0;
        const std::uint32_t b2 = i + 2 < n ? d[i + 2] : 0;
        const std::uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += i + 1 < n ? kAlphabet[(v >> 6) & 63] : '=';
        out += i + 2 < n ? kAlphabet[v & 63] : '=';
    }
    return out;
}

std::string websocket_accept_key(std::string_view client_key) {
    const std::string in = std::string(client_key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    std::uint8_t digest[20]{};
    const NTSTATUS st = ::BCryptHash(BCRYPT_SHA1_ALG_HANDLE, nullptr, 0,
                                     reinterpret_cast<PUCHAR>(const_cast<char*>(in.data())),
                                     static_cast<ULONG>(in.size()), digest, sizeof(digest));
    if (st != 0) {
        throw std::runtime_error("BCryptHash(SHA-1) failed");
    }
    return base64_encode(digest, sizeof(digest));
}

std::string random_token(std::size_t bytes) {
    std::vector<std::uint8_t> buf(bytes);
    if (::BCryptGenRandom(nullptr, buf.data(), static_cast<ULONG>(buf.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        throw std::runtime_error("BCryptGenRandom failed");
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (std::uint8_t b : buf) {
        out += kHex[b >> 4];
        out += kHex[b & 15];
    }
    return out;
}

WsParse parse_ws_frame(std::string_view buf, WsFrame& out, std::size_t max_payload) {
    WsParse r;
    if (buf.size() < 2) {
        return r;
    }
    const auto b0 = static_cast<std::uint8_t>(buf[0]);
    const auto b1 = static_cast<std::uint8_t>(buf[1]);
    if ((b0 & 0x70) != 0) {
        r.status = ParseStatus::Error;
        r.error = "reserved bits set";
        return r;
    }
    const bool masked = (b1 & 0x80) != 0;
    if (!masked) {
        r.status = ParseStatus::Error;
        r.error = "client frames must be masked";
        return r;
    }
    std::uint64_t len = b1 & 0x7F;
    std::size_t pos = 2;
    if (len == 126) {
        if (buf.size() < 4) {
            return r;
        }
        len = (static_cast<std::uint64_t>(static_cast<std::uint8_t>(buf[2])) << 8) | static_cast<std::uint8_t>(buf[3]);
        pos = 4;
    } else if (len == 127) {
        if (buf.size() < 10) {
            return r;
        }
        len = 0;
        for (int i = 0; i < 8; ++i) {
            len = (len << 8) | static_cast<std::uint8_t>(buf[2 + static_cast<std::size_t>(i)]);
        }
        pos = 10;
    }
    if (len > max_payload) {
        r.status = ParseStatus::Error;
        r.error = "frame too large";
        return r;
    }
    if (buf.size() < pos + 4 + len) {
        return r;
    }
    const std::uint8_t* mask = reinterpret_cast<const std::uint8_t*>(buf.data() + pos);
    pos += 4;
    out.fin = (b0 & 0x80) != 0;
    out.opcode = static_cast<WsOpcode>(b0 & 0x0F);
    out.payload.resize(static_cast<std::size_t>(len));
    for (std::size_t i = 0; i < len; ++i) {
        out.payload[i] = static_cast<char>(static_cast<std::uint8_t>(buf[pos + i]) ^ mask[i & 3]);
    }
    r.status = ParseStatus::Done;
    r.consumed = pos + static_cast<std::size_t>(len);
    return r;
}

std::string ws_frame(WsOpcode op, std::string_view payload) {
    std::string out;
    out.reserve(payload.size() + 10);
    out += static_cast<char>(0x80 | static_cast<std::uint8_t>(op));
    const std::size_t n = payload.size();
    if (n < 126) {
        out += static_cast<char>(n);
    } else if (n <= 0xFFFF) {
        out += static_cast<char>(126);
        out += static_cast<char>((n >> 8) & 0xFF);
        out += static_cast<char>(n & 0xFF);
    } else {
        out += static_cast<char>(127);
        for (int i = 7; i >= 0; --i) {
            out += static_cast<char>((static_cast<std::uint64_t>(n) >> (8 * i)) & 0xFF);
        }
    }
    out += payload;
    return out;
}

std::string_view mime_type(std::string_view ext) noexcept {
    if (ext == ".html") return "text/html; charset=utf-8";
    if (ext == ".js" || ext == ".mjs") return "text/javascript; charset=utf-8";
    if (ext == ".css") return "text/css; charset=utf-8";
    if (ext == ".json") return "application/json";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".ico") return "image/x-icon";
    if (ext == ".woff2") return "font/woff2";
    if (ext == ".woff") return "font/woff";
    if (ext == ".txt" || ext == ".md") return "text/plain; charset=utf-8";
    if (ext == ".map") return "application/json";
    return "application/octet-stream";
}

}  // namespace kx::gw
