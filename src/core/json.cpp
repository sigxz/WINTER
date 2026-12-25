#include "core/json.h"

#include <cmath>
#include <cstdlib>

namespace winter::json {
namespace {

struct Parser {
    const std::string& s;
    size_t i = 0;
    int depth = 0;

    explicit Parser(const std::string& text) : s(text) {}

    void SkipSpace() {
        while (i < s.size()) {
            const char c = s[i];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++i;
            } else {
                break;
            }
        }
    }

    bool Literal(const char* text) {
        size_t n = 0;
        while (text[n]) ++n;
        if (s.compare(i, n, text) != 0) return false;
        i += n;
        return true;
    }

    static void AppendUtf8(unsigned int cp, std::string& out) {
        if (cp < 0x80) {
            out.push_back((char)cp);
        } else if (cp < 0x800) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }

    bool Hex4(unsigned int& value) {
        if (i + 4 > s.size()) return false;
        value = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = s[i + k];
            value <<= 4;
            if (c >= '0' && c <= '9') value |= (unsigned)(c - '0');
            else if (c >= 'a' && c <= 'f') value |= (unsigned)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') value |= (unsigned)(c - 'A' + 10);
            else return false;
        }
        i += 4;
        return true;
    }

    bool ParseString(std::string& out) {
        if (i >= s.size() || s[i] != '"') return false;
        ++i;
        out.clear();
        while (i < s.size()) {
            const char c = s[i++];
            if (c == '"') return true;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (i >= s.size()) return false;
            const char esc = s[i++];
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
                    unsigned int cp = 0;
                    if (!Hex4(cp)) return false;
                    // Surrogate pair: combine when the second half follows.
                    if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() && s[i] == '\\' &&
                        s[i + 1] == 'u') {
                        const size_t save = i;
                        i += 2;
                        unsigned int low = 0;
                        if (Hex4(low) && low >= 0xDC00 && low <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                        } else {
                            i = save;
                        }
                    }
                    AppendUtf8(cp, out);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }

    bool ParseNumber(double& out) {
        const size_t start = i;
        if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
        while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.' || s[i] == 'e' ||
                                s[i] == 'E' || s[i] == '-' || s[i] == '+')) {
            ++i;
        }
        if (i == start) return false;
        out = std::strtod(s.substr(start, i - start).c_str(), nullptr);
        return true;
    }

    bool ParseValue(Value& out) {
        if (++depth > 64) return false;
        SkipSpace();
        if (i >= s.size()) return false;

        const char c = s[i];
        bool ok = true;
        if (c == '{') {
            ++i;
            out.kind = Value::Kind::Object;
            SkipSpace();
            if (i < s.size() && s[i] == '}') {
                ++i;
                --depth;
                return true;
            }
            for (;;) {
                SkipSpace();
                std::string key;
                if (!ParseString(key)) { ok = false; break; }
                SkipSpace();
                if (i >= s.size() || s[i] != ':') { ok = false; break; }
                ++i;
                Value child;
                if (!ParseValue(child)) { ok = false; break; }
                out.object.emplace_back(std::move(key), std::move(child));
                SkipSpace();
                if (i < s.size() && s[i] == ',') { ++i; continue; }
                if (i < s.size() && s[i] == '}') { ++i; break; }
                ok = false;
                break;
            }
        } else if (c == '[') {
            ++i;
            out.kind = Value::Kind::Array;
            SkipSpace();
            if (i < s.size() && s[i] == ']') {
                ++i;
                --depth;
                return true;
            }
            for (;;) {
                Value child;
                if (!ParseValue(child)) { ok = false; break; }
                out.array.push_back(std::move(child));
                SkipSpace();
                if (i < s.size() && s[i] == ',') { ++i; continue; }
                if (i < s.size() && s[i] == ']') { ++i; break; }
                ok = false;
                break;
            }
        } else if (c == '"') {
            out.kind = Value::Kind::String;
            ok = ParseString(out.str);
        } else if (c == 't') {
            out.kind = Value::Kind::Bool;
            out.boolean = true;
            ok = Literal("true");
        } else if (c == 'f') {
            out.kind = Value::Kind::Bool;
            out.boolean = false;
            ok = Literal("false");
        } else if (c == 'n') {
            out.kind = Value::Kind::Null;
            ok = Literal("null");
        } else {
            out.kind = Value::Kind::Number;
            ok = ParseNumber(out.number);
        }

        --depth;
        return ok;
    }
};

}  // namespace

const Value* Value::Get(const char* key) const {
    if (kind != Kind::Object || !key) return nullptr;
    for (const auto& kv : object) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

std::string Value::Str(const char* key) const {
    const Value* v = Get(key);
    return (v && v->kind == Kind::String) ? v->str : std::string();
}

long long Value::Num(const char* key) const {
    const Value* v = Get(key);
    if (!v) return 0;
    if (v->kind == Kind::Number) return (long long)v->number;
    if (v->kind == Kind::String) return _strtoi64(v->str.c_str(), nullptr, 10);
    return 0;
}

bool Parse(const std::string& text, Value& out) {
    Parser p(text);
    Value parsed;
    if (!p.ParseValue(parsed)) return false;
    out = std::move(parsed);
    return true;
}

}  // namespace winter::json
