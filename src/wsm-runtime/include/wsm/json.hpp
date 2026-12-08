#pragma once
// A small JSON value: parse, build and serialize. Used by the MCP server (wsm mcp), whose
// messages carry nested arguments the ad-hoc readers in terminal.hpp can't handle.
// Objects keep insertion order. Strings are UTF-8; dump() writes valid UTF-8 only.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace wsm::json {

// Replaces bytes that aren't valid UTF-8 with U+FFFD (command output may be anything).
inline std::string sanitize_utf8(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    const size_t n = s.size();
    for (size_t i = 0; i < n;) {
        const unsigned char c = p[i];
        size_t len = 0;
        uint32_t cp = 0;
        if (c < 0x80) { o += static_cast<char>(c); ++i; continue; }
        if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
        bool ok = len != 0 && i + len <= n;
        for (size_t k = 1; ok && k < len; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) ok = false;
            else cp = (cp << 6) | (p[i + k] & 0x3F);
        }
        if (ok) {
            if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) ||
                cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) ok = false;
        }
        if (ok) { o.append(s, i, len); i += len; }
        else { o += "\xEF\xBF\xBD"; ++i; }
    }
    return o;
}

class Value {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Value() = default;
    Value(std::nullptr_t) {}
    Value(bool b) : type_(Type::Bool), b_(b) {}
    template <typename T, typename = std::enable_if_t<std::is_arithmetic_v<T> && !std::is_same_v<T, bool>>>
    Value(T n) : type_(Type::Number), n_(static_cast<double>(n)) {}
    Value(const char* s) : type_(Type::String), s_(s ? s : "") {}
    Value(std::string s) : type_(Type::String), s_(std::move(s)) {}

    static Value array() { Value v; v.type_ = Type::Array; return v; }
    static Value object() { Value v; v.type_ = Type::Object; return v; }

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::Null; }
    bool is_bool() const { return type_ == Type::Bool; }
    bool is_number() const { return type_ == Type::Number; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array() const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }

    bool as_bool(bool fallback = false) const {
        if (type_ == Type::Bool) return b_;
        if (type_ == Type::String) {
            if (s_ == "true" || s_ == "1" || s_ == "yes") return true;
            if (s_ == "false" || s_ == "0" || s_ == "no") return false;
        }
        if (type_ == Type::Number) return n_ != 0;
        return fallback;
    }
    double as_number(double fallback = 0) const {
        if (type_ == Type::Number) return n_;
        if (type_ == Type::String && !s_.empty()) {
            char* end = nullptr;
            const double d = std::strtod(s_.c_str(), &end);
            if (end && *end == '\0') return d;
        }
        return fallback;
    }
    long long as_int(long long fallback = 0) const {
        const double d = as_number(std::nan(""));
        return std::isnan(d) ? fallback : static_cast<long long>(d);
    }
    std::string as_string(const std::string& fallback = {}) const {
        if (type_ == Type::String) return s_;
        if (type_ == Type::Number || type_ == Type::Bool) return dump();
        return fallback;
    }
    const std::string& str() const { return s_; }

    // Arrays
    size_t size() const { return type_ == Type::Array ? items_.size() : type_ == Type::Object ? keys_.size() : 0; }
    const Value& at(size_t i) const { return i < items_.size() ? items_[i] : null_value(); }
    Value& push(Value v) {
        if (type_ != Type::Array) { *this = array(); }
        items_.push_back(std::move(v));
        return items_.back();
    }
    const std::vector<Value>& items() const { return items_; }

    // Objects
    bool contains(const std::string& key) const {
        if (type_ != Type::Object) return false;
        for (const auto& k : keys_) if (k == key) return true;
        return false;
    }
    const Value& operator[](const std::string& key) const {
        if (type_ == Type::Object)
            for (size_t i = 0; i < keys_.size(); ++i) if (keys_[i] == key) return items_[i];
        return null_value();
    }
    Value& set(const std::string& key, Value v) {
        if (type_ != Type::Object) *this = object();
        for (size_t i = 0; i < keys_.size(); ++i)
            if (keys_[i] == key) { items_[i] = std::move(v); return items_[i]; }
        keys_.push_back(key);
        items_.push_back(std::move(v));
        return items_.back();
    }
    const std::vector<std::string>& keys() const { return keys_; }
    const Value& value_at(size_t i) const { return at(i); }

    // A string or number, or a missing key: convenient readers for tool arguments.
    std::string get_string(const std::string& key, const std::string& fallback = {}) const {
        const Value& v = (*this)[key];
        return v.is_null() ? fallback : v.as_string(fallback);
    }
    long long get_int(const std::string& key, long long fallback = 0) const { return (*this)[key].as_int(fallback); }
    double get_number(const std::string& key, double fallback = 0) const { return (*this)[key].as_number(fallback); }
    bool get_bool(const std::string& key, bool fallback = false) const { return (*this)[key].as_bool(fallback); }
    // An array of strings, or a single string as a one-element list.
    std::vector<std::string> get_strings(const std::string& key) const {
        std::vector<std::string> out;
        const Value& v = (*this)[key];
        if (v.is_array()) { for (const auto& e : v.items()) if (!e.is_null()) out.push_back(e.as_string()); }
        else if (!v.is_null()) out.push_back(v.as_string());
        return out;
    }

    std::string dump() const {
        std::string out;
        dump_to(out);
        return out;
    }

    static bool parse(const std::string& text, Value& out, std::string* error = nullptr) {
        Parser p{text, 0};
        Value v;
        if (!p.value(v, 0) || (p.ws(), p.i != text.size())) {
            if (error) *error = "invalid JSON at offset " + std::to_string(p.i);
            return false;
        }
        out = std::move(v);
        return true;
    }

private:
    static const Value& null_value() { static const Value v; return v; }

    static void escape(const std::string& raw, std::string& out) {
        const std::string s = sanitize_utf8(raw);
        out += '"';
        for (char ch : s) {
            const auto c = static_cast<unsigned char>(ch);
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                default:
                    if (c < 0x20 || c == 0x7F) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    } else {
                        out += ch;
                    }
            }
        }
        out += '"';
    }

    void dump_to(std::string& out) const {
        switch (type_) {
            case Type::Null: out += "null"; break;
            case Type::Bool: out += b_ ? "true" : "false"; break;
            case Type::Number: {
                if (!std::isfinite(n_)) { out += "null"; break; }
                char buf[40];
                if (n_ == std::floor(n_) && std::fabs(n_) < 9.007199254740992e15)
                    std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(n_));
                else
                    std::snprintf(buf, sizeof(buf), "%.17g", n_);
                out += buf;
                break;
            }
            case Type::String: escape(s_, out); break;
            case Type::Array:
                out += '[';
                for (size_t i = 0; i < items_.size(); ++i) { if (i) out += ','; items_[i].dump_to(out); }
                out += ']';
                break;
            case Type::Object:
                out += '{';
                for (size_t i = 0; i < keys_.size(); ++i) {
                    if (i) out += ',';
                    escape(keys_[i], out);
                    out += ':';
                    items_[i].dump_to(out);
                }
                out += '}';
                break;
        }
    }

    struct Parser {
        const std::string& t;
        size_t i;
        void ws() { while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r')) ++i; }
        bool lit(const char* w) {
            size_t k = 0;
            while (w[k]) { if (i + k >= t.size() || t[i + k] != w[k]) return false; ++k; }
            i += k;
            return true;
        }
        static void utf8(uint32_t cp, std::string& o) {
            if (cp < 0x80) o += static_cast<char>(cp);
            else if (cp < 0x800) { o += static_cast<char>(0xC0 | (cp >> 6)); o += static_cast<char>(0x80 | (cp & 0x3F)); }
            else if (cp < 0x10000) {
                o += static_cast<char>(0xE0 | (cp >> 12)); o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                o += static_cast<char>(0x80 | (cp & 0x3F));
            } else {
                o += static_cast<char>(0xF0 | (cp >> 18)); o += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
                o += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); o += static_cast<char>(0x80 | (cp & 0x3F));
            }
        }
        bool hex4(uint32_t& v) {
            if (i + 4 > t.size()) return false;
            v = 0;
            for (int k = 0; k < 4; ++k) {
                const char c = t[i++];
                v <<= 4;
                if (c >= '0' && c <= '9') v |= c - '0';
                else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
                else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
                else return false;
            }
            return true;
        }
        bool string(std::string& o) {
            if (i >= t.size() || t[i] != '"') return false;
            ++i;
            while (i < t.size()) {
                const char c = t[i++];
                if (c == '"') return true;
                if (static_cast<unsigned char>(c) < 0x20) return false;
                if (c != '\\') { o += c; continue; }
                if (i >= t.size()) return false;
                const char e = t[i++];
                switch (e) {
                    case '"': o += '"'; break;
                    case '\\': o += '\\'; break;
                    case '/': o += '/'; break;
                    case 'b': o += '\b'; break;
                    case 'f': o += '\f'; break;
                    case 'n': o += '\n'; break;
                    case 'r': o += '\r'; break;
                    case 't': o += '\t'; break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!hex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= t.size() && t[i] == '\\' && t[i + 1] == 'u') {
                            const size_t save = i;
                            i += 2;
                            uint32_t lo = 0;
                            if (hex4(lo) && lo >= 0xDC00 && lo <= 0xDFFF) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            else { i = save; cp = 0xFFFD; }
                        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
                            cp = 0xFFFD;
                        }
                        utf8(cp, o);
                        break;
                    }
                    default: return false;
                }
            }
            return false;
        }
        bool value(Value& v, int depth) {
            if (depth > 256) return false;
            ws();
            if (i >= t.size()) return false;
            const char c = t[i];
            if (c == 'n') { if (!lit("null")) return false; v = Value(); return true; }
            if (c == 't') { if (!lit("true")) return false; v = Value(true); return true; }
            if (c == 'f') { if (!lit("false")) return false; v = Value(false); return true; }
            if (c == '"') { std::string s; if (!string(s)) return false; v = Value(std::move(s)); return true; }
            if (c == '[') {
                ++i;
                v = Value::array();
                ws();
                if (i < t.size() && t[i] == ']') { ++i; return true; }
                for (;;) {
                    Value e;
                    if (!value(e, depth + 1)) return false;
                    v.items_.push_back(std::move(e));
                    ws();
                    if (i < t.size() && t[i] == ',') { ++i; continue; }
                    if (i < t.size() && t[i] == ']') { ++i; return true; }
                    return false;
                }
            }
            if (c == '{') {
                ++i;
                v = Value::object();
                ws();
                if (i < t.size() && t[i] == '}') { ++i; return true; }
                for (;;) {
                    ws();
                    std::string k;
                    if (!string(k)) return false;
                    ws();
                    if (i >= t.size() || t[i] != ':') return false;
                    ++i;
                    Value e;
                    if (!value(e, depth + 1)) return false;
                    v.set(k, std::move(e));
                    ws();
                    if (i < t.size() && t[i] == ',') { ++i; continue; }
                    if (i < t.size() && t[i] == '}') { ++i; return true; }
                    return false;
                }
            }
            if (c == '-' || (c >= '0' && c <= '9')) {
                const size_t start = i;
                if (t[i] == '-') ++i;
                while (i < t.size() && ((t[i] >= '0' && t[i] <= '9') || t[i] == '.' || t[i] == 'e' || t[i] == 'E' ||
                                        t[i] == '+' || t[i] == '-')) ++i;
                const std::string num = t.substr(start, i - start);
                char* end = nullptr;
                const double d = std::strtod(num.c_str(), &end);
                if (!end || *end != '\0') return false;
                v = Value(d);
                return true;
            }
            return false;
        }
    };

    Type type_ = Type::Null;
    bool b_ = false;
    double n_ = 0;
    std::string s_;
    std::vector<Value> items_;        // array elements, or object values
    std::vector<std::string> keys_;   // object keys, parallel to items_
};

// Builds an object from key/value pairs: obj({{"a", 1}, {"b", "x"}}).
inline Value obj(std::initializer_list<std::pair<const char*, Value>> kv) {
    Value v = Value::object();
    for (const auto& p : kv) v.set(p.first, p.second);
    return v;
}
inline Value arr(std::initializer_list<Value> items) {
    Value v = Value::array();
    for (const auto& e : items) v.push(e);
    return v;
}

} // namespace wsm::json
