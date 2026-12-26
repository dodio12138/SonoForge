#include "sonoforge/json.hpp"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace sonoforge {

Json::Json(double v) {
    value_ = Number{v, false, 0};
}

void Json::set_unsigned(uint64_t v) {
    if (v <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        value_ = Number{static_cast<double>(v), true, static_cast<int64_t>(v)};
    } else {
        value_ = Number{static_cast<double>(v), false, 0};
    }
}

Json::Type Json::type() const noexcept {
    return static_cast<Type>(value_.index());
}

bool Json::is_integer() const noexcept {
    const auto* n = std::get_if<Number>(&value_);
    return n != nullptr && n->integer;
}

bool Json::as_bool() const {
    if (const auto* b = std::get_if<bool>(&value_)) return *b;
    throw std::logic_error("json: not a bool");
}

double Json::as_double() const {
    if (const auto* n = std::get_if<Number>(&value_)) return n->integer ? static_cast<double>(n->int_value) : n->value;
    throw std::logic_error("json: not a number");
}

int64_t Json::as_int() const {
    if (const auto* n = std::get_if<Number>(&value_)) {
        if (n->integer) return n->int_value;
        return static_cast<int64_t>(n->value);
    }
    throw std::logic_error("json: not a number");
}

const std::string& Json::as_string() const {
    if (const auto* s = std::get_if<std::string>(&value_)) return *s;
    throw std::logic_error("json: not a string");
}

const JsonArray& Json::as_array() const {
    if (const auto* a = std::get_if<JsonArray>(&value_)) return *a;
    throw std::logic_error("json: not an array");
}

JsonArray& Json::as_array() {
    if (auto* a = std::get_if<JsonArray>(&value_)) return *a;
    throw std::logic_error("json: not an array");
}

const JsonObject& Json::as_object() const {
    if (const auto* o = std::get_if<JsonObject>(&value_)) return *o;
    throw std::logic_error("json: not an object");
}

JsonObject& Json::as_object() {
    if (auto* o = std::get_if<JsonObject>(&value_)) return *o;
    throw std::logic_error("json: not an object");
}

const Json* Json::find(std::string_view key) const {
    const auto* o = std::get_if<JsonObject>(&value_);
    if (o == nullptr) return nullptr;
    for (const auto& [k, v] : *o) {
        if (k == key) return &v;
    }
    return nullptr;
}

Json* Json::find(std::string_view key) {
    auto* o = std::get_if<JsonObject>(&value_);
    if (o == nullptr) return nullptr;
    for (auto& [k, v] : *o) {
        if (k == key) return &v;
    }
    return nullptr;
}

void Json::set(std::string key, Json value) {
    if (is_null()) value_ = JsonObject{};
    auto& o = as_object();
    for (auto& [k, v] : o) {
        if (k == key) {
            v = std::move(value);
            return;
        }
    }
    o.emplace_back(std::move(key), std::move(value));
}

void Json::push_back(Json value) {
    if (is_null()) value_ = JsonArray{};
    as_array().push_back(std::move(value));
}

size_t Json::size() const noexcept {
    if (const auto* a = std::get_if<JsonArray>(&value_)) return a->size();
    if (const auto* o = std::get_if<JsonObject>(&value_)) return o->size();
    return 0;
}

bool Json::operator==(const Json& other) const {
    if (type() != other.type()) return false;
    switch (type()) {
        case Type::Null: return true;
        case Type::Bool: return as_bool() == other.as_bool();
        case Type::Number: {
            // Compare numerically so that 1 and 1.0 are equal.
            return as_double() == other.as_double();
        }
        case Type::String: return as_string() == other.as_string();
        case Type::Array: return as_array() == other.as_array();
        case Type::Object: {
            // Key order is not semantically relevant for equality.
            const auto& a = as_object();
            const auto& b = other.as_object();
            if (a.size() != b.size()) return false;
            for (const auto& [k, v] : a) {
                const Json* ov = other.find(k);
                if (ov == nullptr || *ov != v) return false;
            }
            return true;
        }
    }
    return false;
}

const char* Json::type_name(Type t) noexcept {
    switch (t) {
        case Type::Null: return "null";
        case Type::Bool: return "bool";
        case Type::Number: return "number";
        case Type::String: return "string";
        case Type::Array: return "array";
        case Type::Object: return "object";
    }
    return "unknown";
}

// ---------------------------------------------------------------------------
// Serializer

namespace {

void escape_string(std::string& out, const std::string& s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
}

void format_double(std::string& out, double v) {
    // Shortest representation that round-trips exactly.
    char buf[40];
    for (int precision = 15; precision <= 17; ++precision) {
        std::snprintf(buf, sizeof(buf), "%.*g", precision, v);
        if (std::strtod(buf, nullptr) == v) break;
    }
    std::string s(buf);
    // Keep floats recognisable as floats ("1" -> "1.0").
    if (s.find_first_of(".eE") == std::string::npos) s += ".0";
    out += s;
}

void newline_indent(std::string& out, int indent, int depth) {
    if (indent < 0) return;
    out.push_back('\n');
    out.append(static_cast<size_t>(indent * depth), ' ');
}

}  // namespace

void Json::dump_impl(std::string& out, int indent, int depth) const {
    switch (type()) {
        case Type::Null: out += "null"; break;
        case Type::Bool: out += as_bool() ? "true" : "false"; break;
        case Type::Number: {
            const auto& n = std::get<Number>(value_);
            if (n.integer) {
                out += std::to_string(n.int_value);
            } else if (!std::isfinite(n.value)) {
                out += "null";  // JSON cannot represent non-finite numbers.
            } else {
                format_double(out, n.value);
            }
            break;
        }
        case Type::String: escape_string(out, as_string()); break;
        case Type::Array: {
            const auto& a = as_array();
            if (a.empty()) {
                out += "[]";
                break;
            }
            // Arrays of scalars are printed on one line for readability.
            bool scalars = true;
            for (const auto& v : a) {
                if (v.is_array() || v.is_object()) {
                    scalars = false;
                    break;
                }
            }
            out.push_back('[');
            for (size_t i = 0; i < a.size(); ++i) {
                if (i > 0) out += (scalars || indent < 0) ? (indent < 0 ? "," : ", ") : ",";
                if (!scalars) newline_indent(out, indent, depth + 1);
                a[i].dump_impl(out, indent, depth + 1);
            }
            if (!scalars) newline_indent(out, indent, depth);
            out.push_back(']');
            break;
        }
        case Type::Object: {
            const auto& o = as_object();
            if (o.empty()) {
                out += "{}";
                break;
            }
            out.push_back('{');
            for (size_t i = 0; i < o.size(); ++i) {
                if (i > 0) out.push_back(',');
                newline_indent(out, indent, depth + 1);
                escape_string(out, o[i].first);
                out += indent < 0 ? ":" : ": ";
                o[i].second.dump_impl(out, indent, depth + 1);
            }
            newline_indent(out, indent, depth);
            out.push_back('}');
            break;
        }
    }
}

std::string Json::dump(int indent) const {
    std::string out;
    dump_impl(out, indent, 0);
    return out;
}

// ---------------------------------------------------------------------------
// Parser

class JsonParser {
public:
    explicit JsonParser(std::string_view text) : text_(text) {}

    std::optional<Json> parse(JsonParseError* error) {
        try {
            skip_ws();
            Json v = parse_value(0);
            skip_ws();
            if (pos_ != text_.size()) fail("unexpected trailing characters");
            return v;
        } catch (const Failure& f) {
            if (error != nullptr) {
                error->message = f.message;
                compute_location(f.pos, error->line, error->column);
            }
            return std::nullopt;
        }
    }

private:
    struct Failure {
        std::string message;
        size_t pos;
    };
    static constexpr int kMaxDepth = 256;

    [[noreturn]] void fail(const std::string& message) const { throw Failure{message, pos_}; }

    void compute_location(size_t pos, size_t& line, size_t& column) const {
        line = 1;
        column = 1;
        for (size_t i = 0; i < pos && i < text_.size(); ++i) {
            if (text_[i] == '\n') {
                ++line;
                column = 1;
            } else {
                ++column;
            }
        }
    }

    void skip_ws() {
        while (pos_ < text_.size()) {
            char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    char peek() const { return pos_ < text_.size() ? text_[pos_] : '\0'; }

    void expect(char c) {
        if (peek() != c) fail(std::string("expected '") + c + "'");
        ++pos_;
    }

    void expect_literal(std::string_view lit) {
        if (text_.substr(pos_, lit.size()) != lit) fail("invalid literal");
        pos_ += lit.size();
    }

    Json parse_value(int depth) {
        if (depth > kMaxDepth) fail("nesting too deep");
        switch (peek()) {
            case '{': return parse_object(depth);
            case '[': return parse_array(depth);
            case '"': return Json(parse_string());
            case 't': expect_literal("true"); return Json(true);
            case 'f': expect_literal("false"); return Json(false);
            case 'n': expect_literal("null"); return Json(nullptr);
            case '\0': fail("unexpected end of input");
            default: return parse_number();
        }
    }

    Json parse_object(int depth) {
        expect('{');
        JsonObject obj;
        skip_ws();
        if (peek() == '}') {
            ++pos_;
            return Json(std::move(obj));
        }
        while (true) {
            skip_ws();
            if (peek() != '"') fail("expected object key string");
            size_t key_pos = pos_;
            std::string key = parse_string();
            for (const auto& [k, v] : obj) {
                if (k == key) {
                    pos_ = key_pos;
                    fail("duplicate object key '" + key + "'");
                }
            }
            skip_ws();
            expect(':');
            skip_ws();
            Json value = parse_value(depth + 1);
            obj.emplace_back(std::move(key), std::move(value));
            skip_ws();
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == '}') {
                ++pos_;
                break;
            }
            fail("expected ',' or '}'");
        }
        return Json(std::move(obj));
    }

    Json parse_array(int depth) {
        expect('[');
        JsonArray arr;
        skip_ws();
        if (peek() == ']') {
            ++pos_;
            return Json(std::move(arr));
        }
        while (true) {
            skip_ws();
            arr.push_back(parse_value(depth + 1));
            skip_ws();
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == ']') {
                ++pos_;
                break;
            }
            fail("expected ',' or ']'");
        }
        return Json(std::move(arr));
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    uint32_t parse_hex4() {
        if (pos_ + 4 > text_.size()) fail("truncated \\u escape");
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = text_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else fail("invalid hex digit in \\u escape");
        }
        return v;
    }

    std::string parse_string() {
        expect('"');
        std::string out;
        while (true) {
            if (pos_ >= text_.size()) fail("unterminated string");
            char c = text_[pos_++];
            if (c == '"') break;
            if (static_cast<unsigned char>(c) < 0x20) fail("control character in string");
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos_ >= text_.size()) fail("unterminated escape");
            char e = text_[pos_++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = parse_hex4();
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (text_.substr(pos_, 2) != "\\u") fail("unpaired surrogate");
                        pos_ += 2;
                        uint32_t lo = parse_hex4();
                        if (lo < 0xDC00 || lo > 0xDFFF) fail("invalid low surrogate");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        fail("unpaired surrogate");
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: fail("invalid escape sequence");
            }
        }
        return out;
    }

    Json parse_number() {
        size_t start = pos_;
        bool integer = true;
        if (peek() == '-') ++pos_;
        if (peek() == '0') {
            ++pos_;
        } else if (peek() >= '1' && peek() <= '9') {
            while (peek() >= '0' && peek() <= '9') ++pos_;
        } else {
            fail("invalid value");
        }
        if (peek() == '.') {
            integer = false;
            ++pos_;
            if (!(peek() >= '0' && peek() <= '9')) fail("expected digit after '.'");
            while (peek() >= '0' && peek() <= '9') ++pos_;
        }
        if (peek() == 'e' || peek() == 'E') {
            integer = false;
            ++pos_;
            if (peek() == '+' || peek() == '-') ++pos_;
            if (!(peek() >= '0' && peek() <= '9')) fail("expected digit in exponent");
            while (peek() >= '0' && peek() <= '9') ++pos_;
        }
        std::string literal(text_.substr(start, pos_ - start));
        Json result;
        if (integer) {
            errno = 0;
            char* end = nullptr;
            long long v = std::strtoll(literal.c_str(), &end, 10);
            if (errno != ERANGE) {
                result.value_ = Json::Number{static_cast<double>(v), true, static_cast<int64_t>(v)};
                return result;
            }
            // Fall through: integer literal too large for int64 -> treat as double.
        }
        double d = std::strtod(literal.c_str(), nullptr);
        if (!std::isfinite(d)) {
            pos_ = start;
            fail("number out of range (non-finite values are not allowed)");
        }
        result.value_ = Json::Number{d, false, 0};
        return result;
    }

    std::string_view text_;
    size_t pos_ = 0;
};

std::optional<Json> parse_json(std::string_view text, JsonParseError* error) {
    // Skip an optional UTF-8 BOM.
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
        text.remove_prefix(3);
    }
    return JsonParser(text).parse(error);
}

std::optional<Json> parse_json_file(const std::string& path, JsonParseError* error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        if (error != nullptr) {
            error->message = "cannot open file '" + path + "'";
            error->line = 0;
            error->column = 0;
        }
        return std::nullopt;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return parse_json(ss.str(), error);
}

}  // namespace sonoforge
