#pragma once

#include <cmath>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace uecap {

// Self-contained Recursive-Descent JSON Value Parser (zero external deps, strict data-only decode).
struct JsonVal {
    enum class Type : uint8_t { Null, Bool, Number, String, Array, Object };
    Type                           type    = Type::Null;
    bool                           boolVal = false;
    double                         numVal  = 0.0;
    std::string                    strVal;
    std::vector<JsonVal>           arrVal;
    std::map<std::string, JsonVal> objVal;

    const JsonVal* Get(const char* key) const {
        if (type != Type::Object || !key) return nullptr;
        auto it = objVal.find(key);
        return (it != objVal.end()) ? &it->second : nullptr;
    }

    bool AsNumber(double& out) const {
        if (type == Type::Number && std::isfinite(numVal)) {
            out = numVal;
            return true;
        }
        if (type == Type::String && !strVal.empty()) {
            char* endp = nullptr;
            double v   = std::strtod(strVal.c_str(), &endp);
            if (endp && *endp == '\0' && std::isfinite(v)) {
                out = v;
                return true;
            }
        }
        return false;
    }

    int AsTriInt() const {
        if (type == Type::Bool) return boolVal ? 1 : 0;
        if (type == Type::Number) {
            if (numVal < 0.0) return -1;
            return (numVal != 0.0) ? 1 : 0;
        }
        return -1;
    }
};

class MiniJsonParser {
public:
    explicit MiniJsonParser(std::string src) : m_src(std::move(src)) {}

    bool Parse(JsonVal& out) {
        SkipWs();
        if (!ParseValue(out, 0)) return false;
        SkipWs();
        return m_pos == m_src.size();
    }

private:
    void SkipWs() {
        while (m_pos < m_src.size()) {
            char c = m_src[m_pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++m_pos;
            else break;
        }
    }

    static void AppendCodepointUtf8(std::string& out, unsigned cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool ParseHex4(unsigned& outCp) {
        if (m_pos + 4 > m_src.size()) return false;
        unsigned cp = 0;
        for (int i = 0; i < 4; ++i) {
            char h = m_src[m_pos++];
            cp <<= 4;
            if (h >= '0' && h <= '9') cp |= static_cast<unsigned>(h - '0');
            else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned>(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned>(h - 'A' + 10);
            else return false;
        }
        outCp = cp;
        return true;
    }

    bool ParseString(std::string& out) {
        if (m_pos >= m_src.size() || m_src[m_pos] != '"') return false;
        ++m_pos;
        out.clear();
        while (m_pos < m_src.size()) {
            char c = m_src[m_pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (m_pos >= m_src.size()) return false;
                char e = m_src[m_pos++];
                switch (e) {
                    case '"':  out.push_back('"');  break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/');  break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        unsigned cp = 0;
                        if (!ParseHex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (m_pos + 2 > m_src.size() || m_src[m_pos] != '\\' || m_src[m_pos + 1] != 'u') {
                                return false;
                            }
                            m_pos += 2;
                            unsigned lo = 0;
                            if (!ParseHex4(lo) || lo < 0xDC00 || lo > 0xDFFF) {
                                return false;
                            }
                            cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            return false;
                        }
                        AppendCodepointUtf8(out, cp);
                        break;
                    }
                    default: return false;
                }
            } else {
                if (static_cast<unsigned char>(c) < 0x20) return false;
                out.push_back(c);
            }
        }
        return false;
    }

    bool ParseValue(JsonVal& out, int depth) {
        if (depth > 16) return false;
        SkipWs();
        if (m_pos >= m_src.size()) return false;
        char c = m_src[m_pos];
        if (c == '"') {
            out.type = JsonVal::Type::String;
            return ParseString(out.strVal);
        }
        if (c == '{') {
            ++m_pos;
            out.type = JsonVal::Type::Object;
            SkipWs();
            if (m_pos < m_src.size() && m_src[m_pos] == '}') { ++m_pos; return true; }
            for (;;) {
                SkipWs();
                std::string k;
                if (!ParseString(k)) return false;
                SkipWs();
                if (m_pos >= m_src.size() || m_src[m_pos] != ':') return false;
                ++m_pos;
                JsonVal v;
                if (!ParseValue(v, depth + 1)) return false;
                out.objVal[std::move(k)] = std::move(v);
                SkipWs();
                if (m_pos >= m_src.size()) return false;
                if (m_src[m_pos] == ',') { ++m_pos; continue; }
                if (m_src[m_pos] == '}') { ++m_pos; return true; }
                return false;
            }
        }
        if (c == '[') {
            ++m_pos;
            out.type = JsonVal::Type::Array;
            SkipWs();
            if (m_pos < m_src.size() && m_src[m_pos] == ']') { ++m_pos; return true; }
            for (;;) {
                JsonVal elem;
                if (!ParseValue(elem, depth + 1)) return false;
                out.arrVal.push_back(std::move(elem));
                SkipWs();
                if (m_pos >= m_src.size()) return false;
                if (m_src[m_pos] == ',') { ++m_pos; continue; }
                if (m_src[m_pos] == ']') { ++m_pos; return true; }
                return false;
            }
        }
        if (m_src.compare(m_pos, 4, "true") == 0) {
            m_pos += 4;
            out.type    = JsonVal::Type::Bool;
            out.boolVal = true;
            return true;
        }
        if (m_src.compare(m_pos, 5, "false") == 0) {
            m_pos += 5;
            out.type    = JsonVal::Type::Bool;
            out.boolVal = false;
            return true;
        }
        if (m_src.compare(m_pos, 4, "null") == 0) {
            m_pos += 4;
            out.type = JsonVal::Type::Null;
            return true;
        }
        char*  endp = nullptr;
        double d    = std::strtod(m_src.c_str() + m_pos, &endp);
        if (endp == m_src.c_str() + m_pos || !std::isfinite(d)) return false;
        m_pos      = static_cast<size_t>(endp - m_src.c_str());
        out.type   = JsonVal::Type::Number;
        out.numVal = d;
        return true;
    }

    std::string m_src;
    size_t      m_pos = 0;
};

inline std::string MiniJsonEscape(const std::string& s) {
    std::ostringstream oss;
    for (unsigned char c : s) {
        switch (c) {
            case '"':  oss << "\\\""; break;
            case '\\': oss << "\\\\"; break;
            case '\b': oss << "\\b";  break;
            case '\f': oss << "\\f";  break;
            case '\n': oss << "\\n";  break;
            case '\r': oss << "\\r";  break;
            case '\t': oss << "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8]{};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    oss << buf;
                } else {
                    oss << static_cast<char>(c);
                }
                break;
        }
    }
    return oss.str();
}

} // namespace uecap
