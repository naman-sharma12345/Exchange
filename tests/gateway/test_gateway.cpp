// Gateway protocol tests: HTTP parsing limits, URL decoding, JSON writer/parser, WebSocket
// handshake key (RFC 6455 example) and framing.

#include "http.hpp"
#include "json.hpp"
#include "kx_test.hpp"

#include <string>

using namespace kx::gw;

KX_TEST(http_parses_a_request) {
    HttpRequest r;
    const std::string raw =
        "POST /api/orders?symbol=KX%20OS&x=1+2 HTTP/1.1\r\nHost: a\r\nContent-Length: 4\r\nX-Thing: v\r\n\r\nbodyNEXT";
    const auto p = parse_request(raw, r, HttpLimits{});
    REQUIRE(p.status == ParseStatus::Done);
    CHECK_EQ(p.consumed, raw.size() - 4);
    CHECK_EQ(r.method, std::string("POST"));
    CHECK_EQ(r.path, std::string("/api/orders"));
    CHECK_EQ(r.q("symbol"), std::string("KX OS"));
    CHECK_EQ(r.q("x"), std::string("1 2"));
    CHECK_EQ(r.header("x-thing"), std::string("v"));
    CHECK_EQ(r.body, std::string("body"));
    CHECK(r.keep_alive);
}

KX_TEST(http_incomplete_and_limits) {
    HttpRequest r;
    CHECK(parse_request("GET / HTTP/1.1\r\nHost: a\r\n", r, HttpLimits{}).status == ParseStatus::Incomplete);
    CHECK(parse_request("POST / HTTP/1.1\r\nContent-Length: 10\r\n\r\nabc", r, HttpLimits{}).status ==
          ParseStatus::Incomplete);
    HttpLimits small;
    small.max_header_bytes = 64;
    small.max_body_bytes = 8;
    const auto big = parse_request("GET / HTTP/1.1\r\nX: " + std::string(200, 'a') + "\r\n\r\n", r, small);
    CHECK(big.status == ParseStatus::Error);
    CHECK_EQ(big.error_code, 431);
    const auto body = parse_request("POST / HTTP/1.1\r\nContent-Length: 100\r\n\r\n", r, small);
    CHECK(body.status == ParseStatus::Error);
    CHECK_EQ(body.error_code, 413);
    CHECK(parse_request("GET / HTTP/2.0\r\n\r\n", r, HttpLimits{}).status == ParseStatus::Error);
    CHECK(parse_request("garbage\r\n\r\n", r, HttpLimits{}).status == ParseStatus::Error);
}

KX_TEST(url_decoding) {
    CHECK_EQ(url_decode("a%2Fb+c%zz"), std::string("a/b c%zz"));
    const auto q = parse_query("a=1&b=&c&d=x%3Dy");
    CHECK_EQ(q.at("a"), std::string("1"));
    CHECK_EQ(q.at("b"), std::string(""));
    CHECK_EQ(q.at("d"), std::string("x=y"));
}

KX_TEST(json_writer_escapes_and_nests) {
    JsonWriter w;
    w.begin_object().kv("s", "a\"b\\c\n").kv("n", std::int64_t{-3}).kv("u", std::uint64_t{7}).kv("b", true);
    w.key("arr").begin_array().value(1.5).null().end_array().end_object();
    CHECK_EQ(w.str(), std::string(R"({"s":"a\"b\\c\n","n":-3,"u":7,"b":true,"arr":[1.5,null]})"));
}

KX_TEST(json_parser_accepts_and_rejects) {
    const auto v = parse_json(R"( {"symbol":"KXOS","qty":10,"px":101.25,"post":true,"l":[1,"x",{"k":null}],"e":"A\n"} )");
    CHECK(v.is_object());
    CHECK_EQ(v.str("symbol"), std::string("KXOS"));
    CHECK(v.num("qty") == 10.0);
    CHECK(v.num("px") == 101.25);
    CHECK(v.flag("post"));
    CHECK_EQ(v.str("e"), std::string("A\n"));
    REQUIRE(v.get("l") != nullptr);
    CHECK_EQ(v.get("l")->array().size(), std::size_t{3});
    CHECK_EQ(v.str("missing", "def"), std::string("def"));
    CHECK_THROWS_AS(parse_json("{\"a\":1,}"), std::runtime_error);
    CHECK_THROWS_AS(parse_json("{\"a\" 1}"), std::runtime_error);
    CHECK_THROWS_AS(parse_json("[1,2"), std::runtime_error);
    CHECK_THROWS_AS(parse_json("{} x"), std::runtime_error);
    CHECK_THROWS_AS(parse_json("\"unterminated"), std::runtime_error);
    CHECK_THROWS_AS(parse_json(std::string(100, '[') + std::string(100, ']')), std::runtime_error);  // depth
}

KX_TEST(websocket_accept_key_rfc6455) {
    // The example from RFC 6455 section 1.3.
    CHECK_EQ(websocket_accept_key("dGhlIHNhbXBsZSBub25jZQ=="), std::string("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));
    const std::uint8_t b[] = {'M', 'a'};
    CHECK_EQ(base64_encode(b, 2), std::string("TWE="));
    const auto t1 = random_token(16);
    const auto t2 = random_token(16);
    CHECK_EQ(t1.size(), std::size_t{32});
    CHECK(t1 != t2);
}

KX_TEST(websocket_frames) {
    // A masked client text frame "Hello" (RFC 6455 5.7).
    const std::string masked("\x81\x85\x37\xfa\x21\x3d\x7f\x9f\x4d\x51\x58", 11);
    WsFrame f;
    auto p = parse_ws_frame(masked, f, 1024);
    REQUIRE(p.status == ParseStatus::Done);
    CHECK_EQ(p.consumed, std::size_t{11});
    CHECK(f.fin);
    CHECK(f.opcode == WsOpcode::Text);
    CHECK_EQ(f.payload, std::string("Hello"));
    // Partial frame.
    CHECK(parse_ws_frame(masked.substr(0, 6), f, 1024).status == ParseStatus::Incomplete);
    // Unmasked client frames are a protocol error.
    const std::string unmasked("\x81\x05Hello", 7);
    CHECK(parse_ws_frame(unmasked, f, 1024).status == ParseStatus::Error);
    // Oversized.
    CHECK(parse_ws_frame(masked, f, 3).status == ParseStatus::Error);
    // Server frames are unmasked; 126-length encoding for > 125 bytes.
    const std::string small = ws_frame(WsOpcode::Text, "hi");
    CHECK_EQ(small, std::string("\x81\x02hi", 4));
    const std::string big = ws_frame(WsOpcode::Binary, std::string(300, 'x'));
    CHECK_EQ(big.size(), std::size_t{304});
    CHECK_EQ(static_cast<unsigned char>(big[1]), 126u);
}

KX_TEST(http_serialize_and_mime) {
    HttpResponse r;
    r.status = 404;
    r.body = "{}";
    const auto s = serialize(r, false);
    CHECK(s.starts_with("HTTP/1.1 404 Not Found\r\n"));
    CHECK(s.find("Content-Length: 2\r\n") != std::string::npos);
    CHECK(s.find("Connection: close\r\n") != std::string::npos);
    CHECK(s.ends_with("\r\n\r\n{}"));
    CHECK(mime_type(".js").starts_with("text/javascript"));
    CHECK(mime_type(".css").starts_with("text/css"));
}
