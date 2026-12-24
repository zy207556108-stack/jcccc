// Minimal dependency-free JSON parser/serializer (C++20, pure STL, no OS calls).
// Integer tokens keep their exact text so 64-bit values round-trip without double rounding.
#pragma once

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace jcc::json {

class Value {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Value() = default;
    static Value object() { Value v; v.type_ = Type::Object; return v; }
    static Value array() { Value v; v.type_ = Type::Array; return v; }
    static Value str(std::string s) { Value v; v.type_ = Type::String; v.s_ = std::move(s); return v; }
    static Value boolean(bool b) { Value v; v.type_ = Type::Bool; v.b_ = b; return v; }
    static Value num(int64_t n) { return numRaw(std::to_string(n), static_cast<double>(n)); }
    static Value numU(uint64_t n) { return numRaw(std::to_string(n), static_cast<double>(n)); }
    static Value numD(double d) {
        if (!std::isfinite(d)) return Value();
        std::ostringstream oss;
        oss.precision(17);
        oss << d;
        return numRaw(oss.str(), d);
    }

    Type type() const noexcept { return type_; }
    bool isNull() const noexcept { return type_ == Type::Null; }
    bool isBool() const noexcept { return type_ == Type::Bool; }
    bool isNumber() const noexcept { return type_ == Type::Number; }
    bool isString() const noexcept { return type_ == Type::String; }
    bool isArray() const noexcept { return type_ == Type::Array; }
    bool isObject() const noexcept { return type_ == Type::Object; }

    bool asBool(bool def = false) const noexcept { return isBool() ? b_ : def; }
    double asDouble(double def = 0.0) const noexcept {
        if (!isNumber()) return def;
        return num_;
    }
    int64_t asInt64(int64_t def = 0) const noexcept {
        if (!isNumber()) return def;
        int64_t out = 0;
        const auto r = std::from_chars(numRaw_.data(), numRaw_.data() + numRaw_.size(), out);
        if (r.ec == std::errc() && r.ptr == numRaw_.data() + numRaw_.size()) return out;
        if (std::isfinite(num_) && num_ >= -9.22e18 && num_ <= 9.22e18) return static_cast<int64_t>(num_);
        return def;
    }
    uint64_t asUint64(uint64_t def = 0) const noexcept {
        if (!isNumber()) return def;
        if (!numRaw_.empty() && numRaw_[0] == '-') return def;
        uint64_t out = 0;
        const auto r = std::from_chars(numRaw_.data(), numRaw_.data() + numRaw_.size(), out);
        if (r.ec == std::errc() && r.ptr == numRaw_.data() + numRaw_.size()) return out;
        if (std::isfinite(num_) && num_ >= 0.0 && num_ < 1.84e19) return static_cast<uint64_t>(num_);
        return def;
    }
    int asInt(int def = 0) const noexcept {
        const int64_t v = asInt64(def);
        if (v < -2147483648LL || v > 2147483647LL) return def;
        return static_cast<int>(v);
    }
    const std::string& asString() const noexcept {
        static const std::string kEmpty;
        return isString() ? s_ : kEmpty;
    }
    std::string stringOr(const std::string& def = "") const { return isString() ? s_ : def; }

    const std::vector<Value>& items() const noexcept {
        static const std::vector<Value> kEmpty;
        return isArray() ? arr_ : kEmpty;
    }
    const std::map<std::string, Value>& members() const noexcept {
        static const std::map<std::string, Value> kEmpty;
        return isObject() ? obj_ : kEmpty;
    }
    std::vector<Value>& items() { return arr_; }
    std::map<std::string, Value>& members() { return obj_; }

    const Value& operator[](const std::string& key) const noexcept {
        if (isObject()) {
            const auto it = obj_.find(key);
            if (it != obj_.end()) return it->second;
        }
        static const Value kNull;
        return kNull;
    }
    const Value& operator[](size_t idx) const noexcept {
        static const Value kNull;
        return (isArray() && idx < arr_.size()) ? arr_[idx] : kNull;
    }
    bool contains(const std::string& key) const noexcept {
        return isObject() && obj_.find(key) != obj_.end();
    }

    void set(const std::string& key, Value v) {
        if (!isObject()) { type_ = Type::Object; obj_.clear(); arr_.clear(); }
        obj_[key] = std::move(v);
    }
    void push(Value v) {
        if (!isArray()) { type_ = Type::Array; arr_.clear(); obj_.clear(); }
        arr_.push_back(std::move(v));
    }

    // If this value is a string containing JSON (cache "d" field wrapper), parse and return it;
    // otherwise return a copy of this value. Returns nullopt only when string parse fails.
    std::optional<Value> unwrapEncodedString() const {
        if (!isString()) return *this;
        return parse(s_);
    }

    std::string dump(int indent = -1) const {
        std::string out;
        writeTo(out, indent, 0);
        return out;
    }

    static std::optional<Value> parse(const std::string& text, std::string* error = nullptr) {
        Parser p(text);
        auto v = p.parseValue();
        p.skipWs();
        if (!v.has_value() || !p.atEnd()) {
            if (error) *error = p.error().empty() ? "trailing characters or invalid JSON" : p.error();
            return std::nullopt;
        }
        return v;
    }

    static std::optional<Value> parseFile(const std::string& path, std::string* error = nullptr) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            if (error) *error = "cannot open JSON file: " + path;
            return std::nullopt;
        }
        std::ostringstream ss;
        ss << in.rdbuf();
        std::string text = ss.str();
        // Strip UTF-8 BOM if present.
        if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
            static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
            text.erase(0, 3);
        }
        auto v = parse(text, error);
        if (!v.has_value() && error && !error->empty()) *error = path + ": " + *error;
        return v;
    }

private:
    Type type_ = Type::Null;
    bool b_ = false;
    double num_ = 0.0;
    std::string numRaw_;
    std::string s_;
    std::vector<Value> arr_;
    std::map<std::string, Value> obj_;

    static Value numRaw(std::string raw, double d) {
        Value v; v.type_ = Type::Number; v.numRaw_ = std::move(raw); v.num_ = d; return v;
    }

    static void appendEscaped(std::string& out, const std::string& s) {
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
                        static const char* hex = "0123456789abcdef";
                        out += "\\u00";
                        out.push_back(hex[(c >> 4) & 0xF]);
                        out.push_back(hex[c & 0xF]);
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
            }
        }
        out.push_back('"');
    }

    void writeTo(std::string& out, int indent, int depth) const {
        switch (type_) {
            case Type::Null: out += "null"; return;
            case Type::Bool: out += b_ ? "true" : "false"; return;
            case Type::Number: out += numRaw_; return;
            case Type::String: appendEscaped(out, s_); return;
            case Type::Array: {
                out.push_back('[');
                for (size_t i = 0; i < arr_.size(); ++i) {
                    if (i) out.push_back(',');
                    if (indent >= 0) { out.push_back('\n'); out.append(static_cast<size_t>((depth + 1) * indent), ' '); }
                    arr_[i].writeTo(out, indent, depth + 1);
                }
                if (indent >= 0 && !arr_.empty()) {
                    out.push_back('\n'); out.append(static_cast<size_t>(depth * indent), ' ');
                }
                out.push_back(']');
                return;
            }
            case Type::Object: {
                out.push_back('{');
                bool first = true;
                for (const auto& [k, v] : obj_) {
                    if (!first) out.push_back(',');
                    first = false;
                    if (indent >= 0) { out.push_back('\n'); out.append(static_cast<size_t>((depth + 1) * indent), ' '); }
                    appendEscaped(out, k);
                    out.push_back(':');
                    if (indent >= 0) out.push_back(' ');
                    v.writeTo(out, indent, depth + 1);
                }
                if (indent >= 0 && !obj_.empty()) {
                    out.push_back('\n'); out.append(static_cast<size_t>(depth * indent), ' ');
                }
                out.push_back('}');
                return;
            }
        }
    }

    class Parser {
    public:
        explicit Parser(const std::string& s) : s_(s) {}

        void skipWs() {
            while (pos_ < s_.size()) {
                const char c = s_[pos_];
                if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++pos_;
                else break;
            }
        }
        bool atEnd() const noexcept { return pos_ >= s_.size(); }
        const std::string& error() const noexcept { return err_; }

        std::optional<Value> parseValue() {
            skipWs();
            if (pos_ >= s_.size()) return fail("unexpected end of input");
            const char c = s_[pos_];
            if (c == '{') return parseObject();
            if (c == '[') return parseArray();
            if (c == '"') {
                auto s = parseString();
                if (!s.has_value()) return std::nullopt;
                return Value::str(std::move(*s));
            }
            if (c == 't' && s_.compare(pos_, 4, "true") == 0) { pos_ += 4; return Value::boolean(true); }
            if (c == 'f' && s_.compare(pos_, 5, "false") == 0) { pos_ += 5; return Value::boolean(false); }
            if (c == 'n' && s_.compare(pos_, 4, "null") == 0) { pos_ += 4; return Value(); }
            if (c == '-' || (c >= '0' && c <= '9')) return parseNumber();
            return fail("unexpected character");
        }

    private:
        const std::string& s_;
        size_t pos_ = 0;
        std::string err_;

        std::optional<Value> fail(const std::string& msg) {
            if (err_.empty()) err_ = msg + " at offset " + std::to_string(pos_);
            return std::nullopt;
        }

        std::optional<Value> parseObject() {
            ++pos_; // '{'
            Value obj = Value::object();
            skipWs();
            if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; return obj; }
            while (true) {
                skipWs();
                if (pos_ >= s_.size() || s_[pos_] != '"') return fail("expected object key string");
                auto key = parseString();
                if (!key.has_value()) return std::nullopt;
                skipWs();
                if (pos_ >= s_.size() || s_[pos_] != ':') return fail("expected ':'");
                ++pos_;
                auto val = parseValue();
                if (!val.has_value()) return std::nullopt;
                obj.set(*key, std::move(*val));
                skipWs();
                if (pos_ >= s_.size()) return fail("unterminated object");
                if (s_[pos_] == '}') { ++pos_; return obj; }
                if (s_[pos_] != ',') return fail("expected ',' or '}'");
                ++pos_;
            }
        }

        std::optional<Value> parseArray() {
            ++pos_; // '['
            Value arr = Value::array();
            skipWs();
            if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; return arr; }
            while (true) {
                auto val = parseValue();
                if (!val.has_value()) return std::nullopt;
                arr.push(std::move(*val));
                skipWs();
                if (pos_ >= s_.size()) return fail("unterminated array");
                if (s_[pos_] == ']') { ++pos_; return arr; }
                if (s_[pos_] != ',') return fail("expected ',' or ']'");
                ++pos_;
            }
        }

        bool parseHex4(uint32_t& out) {
            if (pos_ + 4 > s_.size()) return false;
            out = 0;
            for (int i = 0; i < 4; ++i) {
                const char c = s_[pos_++];
                out <<= 4;
                if (c >= '0' && c <= '9') out |= static_cast<uint32_t>(c - '0');
                else if (c >= 'a' && c <= 'f') out |= static_cast<uint32_t>(c - 'a' + 10);
                else if (c >= 'A' && c <= 'F') out |= static_cast<uint32_t>(c - 'A' + 10);
                else return false;
            }
            return true;
        }

        static void appendUtf8(std::string& out, uint32_t cp) {
            if (cp <= 0x7F) out.push_back(static_cast<char>(cp));
            else if (cp <= 0x7FF) {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else if (cp <= 0xFFFF) {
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

        std::optional<std::string> parseString() {
            ++pos_; // '"'
            std::string out;
            while (pos_ < s_.size()) {
                const unsigned char c = static_cast<unsigned char>(s_[pos_++]);
                if (c == '"') return out;
                if (c < 0x20) { fail("raw control char in string"); return std::nullopt; }
                if (c != '\\') { out.push_back(static_cast<char>(c)); continue; }
                if (pos_ >= s_.size()) { fail("bad escape at end"); return std::nullopt; }
                const char esc = s_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t u = 0;
                        if (!parseHex4(u)) { fail("bad \\u hex"); return std::nullopt; }
                        if (u >= 0xD800 && u <= 0xDBFF) {
                            if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') {
                                fail("missing low surrogate"); return std::nullopt;
                            }
                            pos_ += 2;
                            uint32_t lo = 0;
                            if (!parseHex4(lo) || lo < 0xDC00 || lo > 0xDFFF) {
                                fail("bad low surrogate"); return std::nullopt;
                            }
                            const uint32_t cp = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                            appendUtf8(out, cp);
                        } else if (u >= 0xDC00 && u <= 0xDFFF) {
                            fail("unpaired low surrogate"); return std::nullopt;
                        } else {
                            appendUtf8(out, u);
                        }
                        break;
                    }
                    default: fail("unknown escape"); return std::nullopt;
                }
            }
            fail("unterminated string");
            return std::nullopt;
        }

        std::optional<Value> parseNumber() {
            const size_t start = pos_;
            if (s_[pos_] == '-') ++pos_;
            if (pos_ >= s_.size()) return fail("bad number");
            if (s_[pos_] == '0') {
                ++pos_;
            } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
                while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
            } else {
                return fail("bad number int part");
            }
            if (pos_ < s_.size() && s_[pos_] == '.') {
                ++pos_;
                if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return fail("bad number fraction");
                while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
            }
            if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
                ++pos_;
                if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
                if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return fail("bad number exponent");
                while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
            }
            const std::string raw = s_.substr(start, pos_ - start);
            const double d = std::strtod(raw.c_str(), nullptr);
            if (!std::isfinite(d)) return fail("non-finite number");
            return numRaw(raw, d);
        }
    };
};

} // namespace jcc::json
