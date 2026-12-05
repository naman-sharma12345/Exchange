#pragma once
// Minimal JSON: a streaming writer for responses and a strict, depth-limited parser for the
// small request bodies the gateway accepts (orders, subscriptions).

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace kx::gw {

class JsonWriter {
public:
    JsonWriter& begin_object();
    JsonWriter& end_object();
    JsonWriter& begin_array();
    JsonWriter& end_array();
    JsonWriter& key(std::string_view k);
    JsonWriter& value(std::string_view s);
    JsonWriter& value(const char* s) { return value(std::string_view(s)); }
    JsonWriter& value(const std::string& s) { return value(std::string_view(s)); }
    JsonWriter& value(double v);
    JsonWriter& value(std::int64_t v);
    JsonWriter& value(std::uint64_t v);
    JsonWriter& value(std::int32_t v) { return value(static_cast<std::int64_t>(v)); }
    JsonWriter& value(std::uint32_t v) { return value(static_cast<std::uint64_t>(v)); }
    JsonWriter& value(bool v);
    JsonWriter& null();
    JsonWriter& raw(std::string_view json);  // pre-serialized value
    template <class T>
    JsonWriter& kv(std::string_view k, const T& v) {
        key(k);
        return value(v);
    }
    const std::string& str() const noexcept { return out_; }
    std::string take() { return std::move(out_); }

private:
    void sep();
    std::string out_;
    std::vector<bool> first_{true};
    bool after_key_{false};
};

std::string json_escape(std::string_view s);

struct JsonValue;
using JsonObject = std::map<std::string, JsonValue>;
using JsonArray = std::vector<JsonValue>;

struct JsonValue {
    std::variant<std::nullptr_t, bool, double, std::string, std::shared_ptr<JsonArray>, std::shared_ptr<JsonObject>> v;

    bool is_object() const { return std::holds_alternative<std::shared_ptr<JsonObject>>(v); }
    bool is_array() const { return std::holds_alternative<std::shared_ptr<JsonArray>>(v); }
    bool is_string() const { return std::holds_alternative<std::string>(v); }
    bool is_number() const { return std::holds_alternative<double>(v); }
    const JsonObject& object() const { return *std::get<std::shared_ptr<JsonObject>>(v); }
    const JsonArray& array() const { return *std::get<std::shared_ptr<JsonArray>>(v); }

    const JsonValue* get(const std::string& k) const;
    std::string str(const std::string& k, const std::string& def = "") const;
    double num(const std::string& k, double def = 0) const;
    bool flag(const std::string& k, bool def = false) const;
};

// Throws std::runtime_error on malformed input.
JsonValue parse_json(std::string_view text, int max_depth = 16);

}  // namespace kx::gw
