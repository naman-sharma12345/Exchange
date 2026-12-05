#include "json.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace kx::gw {

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += ch;
                }
        }
    }
    return out;
}

void JsonWriter::sep() {
    if (after_key_) {
        after_key_ = false;
        return;
    }
    if (!first_.back()) {
        out_ += ',';
    }
    first_.back() = false;
}

JsonWriter& JsonWriter::begin_object() {
    sep();
    out_ += '{';
    first_.push_back(true);
    return *this;
}
JsonWriter& JsonWriter::end_object() {
    out_ += '}';
    first_.pop_back();
    return *this;
}
JsonWriter& JsonWriter::begin_array() {
    sep();
    out_ += '[';
    first_.push_back(true);
    return *this;
}
JsonWriter& JsonWriter::end_array() {
    out_ += ']';
    first_.pop_back();
    return *this;
}
JsonWriter& JsonWriter::key(std::string_view k) {
    sep();
    out_ += '"';
    out_ += json_escape(k);
    out_ += "\":";
    after_key_ = true;
    return *this;
}
JsonWriter& JsonWriter::value(std::string_view s) {
    sep();
    out_ += '"';
    out_ += json_escape(s);
    out_ += '"';
    return *this;
}
JsonWriter& JsonWriter::value(double v) {
    sep();
    if (!std::isfinite(v)) {
        out_ += "null";
        return *this;
    }
    char buf[40];
    const auto r = std::to_chars(buf, buf + sizeof(buf), v);
    out_.append(buf, r.ptr);
    return *this;
}
JsonWriter& JsonWriter::value(std::int64_t v) {
    sep();
    out_ += std::to_string(v);
    return *this;
}
JsonWriter& JsonWriter::value(std::uint64_t v) {
    sep();
    out_ += std::to_string(v);
    return *this;
}
JsonWriter& JsonWriter::value(bool v) {
    sep();
    out_ += v ? "true" : "false";
    return *this;
}
JsonWriter& JsonWriter::null() {
    sep();
    out_ += "null";
    return *this;
}
JsonWriter& JsonWriter::raw(std::string_view json) {
    sep();
    out_ += json;
    return *this;
}

// ----------------------------------------------------------------------------- parser

namespace {

class Parser {
public:
    Parser(std::string_view s, int max_depth) : s_(s), max_depth_(max_depth) {}

    JsonValue parse() {
        JsonValue v = value(0);
        ws();
        if (i_ != s_.size()) {
            fail("trailing characters");
        }
        return v;
    }

private:
    [[noreturn]] void fail(const char* what) const {
        throw std::runtime_error(std::string("json: ") + what + " at offset " + std::to_string(i_));
    }
    void ws() {
        while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\n' || s_[i_] == '\r' || s_[i_] == '\t')) {
            ++i_;
        }
    }
    bool eat(char c) {
        ws();
        if (i_ < s_.size() && s_[i_] == c) {
            ++i_;
            return true;
        }
        return false;
    }
    JsonValue value(int depth) {
        if (depth > max_depth_) {
            fail("nesting too deep");
        }
        ws();
        if (i_ >= s_.size()) {
            fail("unexpected end");
        }
        const char c = s_[i_];
        if (c == '{') {
            ++i_;
            auto obj = std::make_shared<JsonObject>();
            if (eat('}')) {
                return JsonValue{obj};
            }
            do {
                ws();
                if (i_ >= s_.size() || s_[i_] != '"') {
                    fail("expected key");
                }
                std::string k = string();
                if (!eat(':')) {
                    fail("expected ':'");
                }
                (*obj)[k] = value(depth + 1);
            } while (eat(','));
            if (!eat('}')) {
                fail("expected '}'");
            }
            return JsonValue{obj};
        }
        if (c == '[') {
            ++i_;
            auto arr = std::make_shared<JsonArray>();
            if (eat(']')) {
                return JsonValue{arr};
            }
            do {
                arr->push_back(value(depth + 1));
                if (arr->size() > 10'000) {
                    fail("array too long");
                }
            } while (eat(','));
            if (!eat(']')) {
                fail("expected ']'");
            }
            return JsonValue{arr};
        }
        if (c == '"') {
            return JsonValue{string()};
        }
        if (s_.substr(i_, 4) == "true") {
            i_ += 4;
            return JsonValue{true};
        }
        if (s_.substr(i_, 5) == "false") {
            i_ += 5;
            return JsonValue{false};
        }
        if (s_.substr(i_, 4) == "null") {
            i_ += 4;
            return JsonValue{nullptr};
        }
        // number
        const std::size_t start = i_;
        while (i_ < s_.size() && (std::isdigit(static_cast<unsigned char>(s_[i_])) || s_[i_] == '-' ||
                                  s_[i_] == '+' || s_[i_] == '.' || s_[i_] == 'e' || s_[i_] == 'E')) {
            ++i_;
        }
        if (start == i_) {
            fail("unexpected character");
        }
        double d = 0;
        const auto r = std::from_chars(s_.data() + start, s_.data() + i_, d);
        if (r.ec != std::errc{} || r.ptr != s_.data() + i_) {
            fail("bad number");
        }
        return JsonValue{d};
    }
    std::string string() {
        ++i_;  // opening quote
        std::string out;
        while (i_ < s_.size() && s_[i_] != '"') {
            char c = s_[i_++];
            if (c == '\\') {
                if (i_ >= s_.size()) {
                    fail("bad escape");
                }
                const char e = s_[i_++];
                switch (e) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u': {
                        if (i_ + 4 > s_.size()) {
                            fail("bad unicode escape");
                        }
                        unsigned cp = 0;
                        for (int k = 0; k < 4; ++k) {
                            const char h = s_[i_++];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') {
                                cp |= static_cast<unsigned>(h - '0');
                            } else if (h >= 'a' && h <= 'f') {
                                cp |= static_cast<unsigned>(h - 'a' + 10);
                            } else if (h >= 'A' && h <= 'F') {
                                cp |= static_cast<unsigned>(h - 'A' + 10);
                            } else {
                                fail("bad unicode escape");
                            }
                        }
                        // UTF-8 encode (BMP only; surrogate pairs are passed through as-is).
                        if (cp < 0x80) {
                            out += static_cast<char>(cp);
                        } else if (cp < 0x800) {
                            out += static_cast<char>(0xC0 | (cp >> 6));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        } else {
                            out += static_cast<char>(0xE0 | (cp >> 12));
                            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                            out += static_cast<char>(0x80 | (cp & 0x3F));
                        }
                        break;
                    }
                    default:
                        fail("bad escape");
                }
            } else {
                out += c;
            }
        }
        if (i_ >= s_.size()) {
            fail("unterminated string");
        }
        ++i_;
        return out;
    }

    std::string_view s_;
    std::size_t i_{0};
    int max_depth_;
};

}  // namespace

JsonValue parse_json(std::string_view text, int max_depth) { return Parser(text, max_depth).parse(); }

const JsonValue* JsonValue::get(const std::string& k) const {
    if (!is_object()) {
        return nullptr;
    }
    const auto& o = object();
    auto it = o.find(k);
    return it == o.end() ? nullptr : &it->second;
}

std::string JsonValue::str(const std::string& k, const std::string& def) const {
    const JsonValue* jv = get(k);
    if (jv == nullptr) {
        return def;
    }
    if (jv->is_string()) {
        return std::get<std::string>(jv->v);
    }
    if (jv->is_number()) {
        char buf[40];
        const auto r = std::to_chars(buf, buf + sizeof(buf), std::get<double>(jv->v));
        return std::string(buf, r.ptr);
    }
    return def;
}

double JsonValue::num(const std::string& k, double def) const {
    const JsonValue* jv = get(k);
    if (jv == nullptr) {
        return def;
    }
    if (jv->is_number()) {
        return std::get<double>(jv->v);
    }
    if (jv->is_string()) {
        const std::string& s = std::get<std::string>(jv->v);
        double d = 0;
        const auto r = std::from_chars(s.data(), s.data() + s.size(), d);
        return r.ec == std::errc{} ? d : def;
    }
    return def;
}

bool JsonValue::flag(const std::string& k, bool def) const {
    const JsonValue* jv = get(k);
    if (jv == nullptr) {
        return def;
    }
    if (std::holds_alternative<bool>(jv->v)) {
        return std::get<bool>(jv->v);
    }
    return def;
}

}  // namespace kx::gw
