#pragma once
// Minimal, dependency-free JSON value + parser + serializer used by SonoForge.
//
// Design goals (see docs/soundgraph-schema.md):
//  * Strict RFC 8259 parsing: no comments, no trailing commas, no NaN/Infinity.
//  * Object key order is preserved so that load -> save round trips are stable.
//  * Duplicate object keys are rejected (they make project files ambiguous).
//  * Integers are tracked separately from floating point numbers so that
//    `int` / `seed` parameters can be validated precisely.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace sonoforge {

class Json;

using JsonArray = std::vector<Json>;
using JsonObject = std::vector<std::pair<std::string, Json>>;

class Json {
public:
    enum class Type : uint8_t { Null, Bool, Number, String, Array, Object };

    Json() = default;
    Json(std::nullptr_t) {}
    Json(bool v) : value_(v) {}
    template <typename T,
              std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool>, int> = 0>
    Json(T v) {
        if constexpr (std::is_unsigned_v<T>) {
            set_unsigned(static_cast<uint64_t>(v));
        } else {
            value_ = Number{static_cast<double>(v), true, static_cast<int64_t>(v)};
        }
    }
    Json(double v);
    Json(float v) : Json(static_cast<double>(v)) {}
    Json(const char* v) : value_(std::string(v)) {}
    Json(std::string v) : value_(std::move(v)) {}
    Json(std::string_view v) : value_(std::string(v)) {}
    Json(JsonArray v) : value_(std::move(v)) {}
    Json(JsonObject v) : value_(std::move(v)) {}

    static Json array() { return Json(JsonArray{}); }
    static Json object() { return Json(JsonObject{}); }

    Type type() const noexcept;
    bool is_null() const noexcept { return type() == Type::Null; }
    bool is_bool() const noexcept { return type() == Type::Bool; }
    bool is_number() const noexcept { return type() == Type::Number; }
    // True when the literal had no fraction/exponent and fits in int64.
    bool is_integer() const noexcept;
    bool is_string() const noexcept { return type() == Type::String; }
    bool is_array() const noexcept { return type() == Type::Array; }
    bool is_object() const noexcept { return type() == Type::Object; }

    bool as_bool() const;
    double as_double() const;
    int64_t as_int() const;
    const std::string& as_string() const;
    const JsonArray& as_array() const;
    JsonArray& as_array();
    const JsonObject& as_object() const;
    JsonObject& as_object();

    // Object helpers. `find` returns nullptr when missing or not an object.
    const Json* find(std::string_view key) const;
    Json* find(std::string_view key);
    bool contains(std::string_view key) const { return find(key) != nullptr; }
    // Inserts or replaces a key (keeps original position when replacing).
    void set(std::string key, Json value);
    void push_back(Json value);
    size_t size() const noexcept;

    bool operator==(const Json& other) const;
    bool operator!=(const Json& other) const { return !(*this == other); }

    // indent < 0 -> compact single line.
    std::string dump(int indent = 2) const;

    static const char* type_name(Type t) noexcept;

private:
    struct Number {
        double value = 0.0;
        bool integer = false;
        int64_t int_value = 0;
        bool operator==(const Number& o) const {
            return integer == o.integer && (integer ? int_value == o.int_value : value == o.value);
        }
    };
    friend class JsonParser;
    void set_unsigned(uint64_t v);
    void dump_impl(std::string& out, int indent, int depth) const;

    std::variant<std::nullptr_t, bool, Number, std::string, JsonArray, JsonObject> value_{nullptr};
};

struct JsonParseError {
    std::string message;
    size_t line = 1;
    size_t column = 1;
};

// Returns std::nullopt and fills `error` on failure.
std::optional<Json> parse_json(std::string_view text, JsonParseError* error = nullptr);

// Reads a UTF-8 file and parses it. I/O failures are reported through `error`.
std::optional<Json> parse_json_file(const std::string& path, JsonParseError* error = nullptr);

}  // namespace sonoforge
