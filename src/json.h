// A small JSON reader: enough for Spotify's answers. Malformed input gives a Null value, never a crash.
#pragma once
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace json {

struct Value {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool boolean = false;
    double num = 0;
    std::string str;  // UTF-8
    std::vector<Value> arr;
    std::vector<std::pair<std::string, Value>> obj;

    // Member by name; a Null value when absent, so lookups can be chained.
    const Value& operator[](const char* key) const {
        static const Value none;
        for (const auto& m : obj)
            if (m.first == key) return m.second;
        return none;
    }
};

class Reader {
public:
    explicit Reader(const std::string& s) : s_(s) {}
    bool Document(Value& v) {
        if (!Read(v, 0)) return false;
        Space();
        return p_ == s_.size();
    }

private:
    const std::string& s_;
    size_t p_ = 0;

    char Peek() const { return p_ < s_.size() ? s_[p_] : '\0'; }
    void Space() {
        while (p_ < s_.size() && strchr(" \t\r\n", s_[p_]) && s_[p_]) p_++;
    }
    bool Take(char c) {
        Space();
        if (Peek() != c) return false;
        p_++;
        return true;
    }
    bool Word(const char* w) {
        size_t n = strlen(w);
        if (s_.compare(p_, n, w) != 0) return false;
        p_ += n;
        return true;
    }
    bool Hex4(unsigned& u) {
        u = 0;
        for (int i = 0; i < 4; i++, p_++) {
            char c = Peek();
            unsigned d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else return false;
            u = u * 16 + d;
        }
        return true;
    }
    static void Utf8(std::string& o, unsigned c) {
        if (c < 0x80) o += (char)c;
        else if (c < 0x800) {
            o += (char)(0xC0 | c >> 6);
            o += (char)(0x80 | (c & 63));
        } else if (c < 0x10000) {
            o += (char)(0xE0 | c >> 12);
            o += (char)(0x80 | (c >> 6 & 63));
            o += (char)(0x80 | (c & 63));
        } else {
            o += (char)(0xF0 | c >> 18);
            o += (char)(0x80 | (c >> 12 & 63));
            o += (char)(0x80 | (c >> 6 & 63));
            o += (char)(0x80 | (c & 63));
        }
    }
    bool Text(std::string& o) {
        if (!Take('"')) return false;
        while (p_ < s_.size()) {
            char c = s_[p_++];
            if (c == '"') return true;
            if (c != '\\') {
                o += c;
                continue;
            }
            char e = Peek();
            p_++;
            switch (e) {
            case 'n': o += '\n'; break;
            case 't': o += '\t'; break;
            case 'r': o += '\r'; break;
            case 'b': o += '\b'; break;
            case 'f': o += '\f'; break;
            case '"': case '\\': case '/': o += e; break;
            case 'u': {
                unsigned u, low;
                if (!Hex4(u)) return false;
                if (u >= 0xD800 && u < 0xDC00) {
                    if (!Word("\\u") || !Hex4(low) || low < 0xDC00 || low > 0xDFFF) return false;
                    u = 0x10000 + ((u - 0xD800) << 10) + (low - 0xDC00);
                }
                Utf8(o, u);
                break;
            }
            default: return false;
            }
        }
        return false;
    }
    bool Read(Value& v, int depth) {
        if (depth > 64) return false;
        Space();
        char c = Peek();
        if (c == '{') {
            v.type = Value::Object;
            p_++;
            if (Take('}')) return true;
            do {
                std::pair<std::string, Value> m;
                if (!Text(m.first) || !Take(':') || !Read(m.second, depth + 1)) return false;
                v.obj.push_back(std::move(m));
            } while (Take(','));
            return Take('}');
        }
        if (c == '[') {
            v.type = Value::Array;
            p_++;
            if (Take(']')) return true;
            do {
                v.arr.emplace_back();
                if (!Read(v.arr.back(), depth + 1)) return false;
            } while (Take(','));
            return Take(']');
        }
        if (c == '"') {
            v.type = Value::String;
            return Text(v.str);
        }
        if (c == 't' || c == 'f') {
            v.type = Value::Bool;
            v.boolean = c == 't';
            return Word(v.boolean ? "true" : "false");
        }
        if (c == 'n') return Word("null");
        if (c == '-' || (c >= '0' && c <= '9')) {
            char* end = nullptr;
            v.type = Value::Number;
            v.num = strtod(s_.c_str() + p_, &end);
            p_ = end - s_.c_str();
            return true;
        }
        return false;
    }
};

inline Value Parse(const std::string& s) {
    Value v;
    return Reader(s).Document(v) ? v : Value{};
}

}  // namespace json
