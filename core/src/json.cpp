#include "json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace marble {
namespace json {

const Value *Value::get(const char *key) const {
    if (type != Type::Object) return nullptr;
    for (const auto &kv : obj)
        if (kv.first == key) return &kv.second;
    return nullptr;
}

const char *Value::type_name() const {
    switch (type) {
    case Type::Null: return "null";
    case Type::Bool: return "boolean";
    case Type::Number: return "number";
    case Type::String: return "string";
    case Type::Array: return "array";
    case Type::Object: return "object";
    }
    return "?";
}

namespace {

constexpr int kMaxDepth = 64;

struct Parser {
    const char *s = nullptr;
    size_t n = 0;
    size_t i = 0;
    std::string err;

    bool fail(const std::string &msg) {
        if (!err.empty()) return false;
        size_t line = 1, col = 1;
        for (size_t k = 0; k < i && k < n; ++k) {
            if (s[k] == '\n') { ++line; col = 1; } else { ++col; }
        }
        err = "line " + std::to_string(line) + ", column " + std::to_string(col) + ": " + msg;
        return false;
    }
    void ws() {
        while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
    }
    bool lit(const char *w) {
        size_t L = std::strlen(w);
        if (n - i >= L && std::memcmp(s + i, w, L) == 0) { i += L; return true; }
        return false;
    }
    static void utf8(std::string &o, unsigned cp) {
        if (cp < 0x80) o += char(cp);
        else if (cp < 0x800) { o += char(0xC0 | (cp >> 6)); o += char(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            o += char(0xE0 | (cp >> 12)); o += char(0x80 | ((cp >> 6) & 0x3F)); o += char(0x80 | (cp & 0x3F));
        } else {
            o += char(0xF0 | (cp >> 18)); o += char(0x80 | ((cp >> 12) & 0x3F));
            o += char(0x80 | ((cp >> 6) & 0x3F)); o += char(0x80 | (cp & 0x3F));
        }
    }
    bool hex4(unsigned &cp) {
        if (n - i < 4) return fail("truncated \\u escape");
        cp = 0;
        for (int k = 0; k < 4; ++k) {
            char c = s[i++];
            cp <<= 4;
            if (c >= '0' && c <= '9') cp |= unsigned(c - '0');
            else if (c >= 'a' && c <= 'f') cp |= unsigned(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') cp |= unsigned(c - 'A' + 10);
            else { --i; return fail("bad hex digit in \\u escape"); }
        }
        return true;
    }
    bool string(std::string &o) {
        // at opening quote
        ++i;
        while (true) {
            if (i >= n) return fail("unterminated string");
            char c = s[i];
            if (c == '"') { ++i; return true; }
            if ((unsigned char)c < 0x20) return fail("control character in string");
            if (c == '\\') {
                ++i;
                if (i >= n) return fail("unterminated escape");
                char e = s[i++];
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
                    unsigned cp;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800 && cp < 0xDC00 && n - i >= 6 && s[i] == '\\' && s[i + 1] == 'u') {
                        i += 2;
                        unsigned lo;
                        if (!hex4(lo)) return false;
                        if (lo >= 0xDC00 && lo < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        else { utf8(o, cp); cp = lo; }
                    }
                    utf8(o, cp);
                    break;
                }
                default: --i; return fail(std::string("invalid escape '\\") + e + "'");
                }
            } else {
                o += c;
                ++i;
            }
        }
    }
    bool number(double &out) {
        size_t st = i;
        if (i < n && s[i] == '-') ++i;
        if (i >= n) return fail("truncated number");
        if (s[i] == '0') ++i;
        else if (s[i] >= '1' && s[i] <= '9') { while (i < n && s[i] >= '0' && s[i] <= '9') ++i; }
        else return fail("invalid number");
        if (i < n && s[i] == '.') {
            ++i;
            if (i >= n || s[i] < '0' || s[i] > '9') return fail("digit expected after '.'");
            while (i < n && s[i] >= '0' && s[i] <= '9') ++i;
        }
        if (i < n && (s[i] == 'e' || s[i] == 'E')) {
            ++i;
            if (i < n && (s[i] == '+' || s[i] == '-')) ++i;
            if (i >= n || s[i] < '0' || s[i] > '9') return fail("digit expected in exponent");
            while (i < n && s[i] >= '0' && s[i] <= '9') ++i;
        }
        std::string tok(s + st, i - st);
        char *end = nullptr;
        out = std::strtod(tok.c_str(), &end);   // note: locale "C" decimal point assumed
        if (!std::isfinite(out)) return fail("number out of range");
        return true;
    }
    bool value(Value &v, int depth) {
        if (depth > kMaxDepth) return fail("nesting too deep");
        ws();
        if (i >= n) return fail("unexpected end of input");
        char c = s[i];
        if (c == '{') {
            v.type = Type::Object;
            ++i;
            ws();
            if (i < n && s[i] == '}') { ++i; return true; }
            while (true) {
                ws();
                if (i >= n || s[i] != '"') return fail("object key (string) expected");
                std::string key;
                if (!string(key)) return false;
                ws();
                if (i >= n || s[i] != ':') return fail("':' expected after object key");
                ++i;
                v.obj.emplace_back(std::move(key), Value());
                if (!value(v.obj.back().second, depth + 1)) return false;
                ws();
                if (i < n && s[i] == ',') { ++i; continue; }
                if (i < n && s[i] == '}') { ++i; return true; }
                return fail("',' or '}' expected in object");
            }
        }
        if (c == '[') {
            v.type = Type::Array;
            ++i;
            ws();
            if (i < n && s[i] == ']') { ++i; return true; }
            while (true) {
                v.arr.emplace_back();
                if (!value(v.arr.back(), depth + 1)) return false;
                ws();
                if (i < n && s[i] == ',') { ++i; continue; }
                if (i < n && s[i] == ']') { ++i; return true; }
                return fail("',' or ']' expected in array");
            }
        }
        if (c == '"') { v.type = Type::String; return string(v.str); }
        if (c == '-' || (c >= '0' && c <= '9')) { v.type = Type::Number; return number(v.num); }
        if (lit("true")) { v.type = Type::Bool; v.b = true; return true; }
        if (lit("false")) { v.type = Type::Bool; v.b = false; return true; }
        if (lit("null")) { v.type = Type::Null; return true; }
        return fail(std::string("unexpected character '") + c + "'");
    }
};

}  // namespace

bool parse(const char *text, size_t len, Value &out, std::string &err) {
    if (!text) { err = "no input"; return false; }
    Parser p;
    p.s = text;
    p.n = len;
    // skip UTF-8 BOM
    if (len >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) p.i = 3;
    Value v;
    if (!p.value(v, 0)) { err = p.err; return false; }
    p.ws();
    if (p.i != p.n) { p.fail("trailing characters after JSON value"); err = p.err; return false; }
    out = std::move(v);
    return true;
}

std::string number_to_string(double v) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.9g", v);
    return buf;
}

std::string quote(const std::string &s) {
    std::string o = "\"";
    for (char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if ((unsigned char)c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
            else o += c;
        }
    }
    return o + "\"";
}

}  // namespace json
}  // namespace marble
