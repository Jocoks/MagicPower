#include "json.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "strutil.hpp"

namespace {

using json::Value;

void appendUnicodeEscape(std::string& out, uint32_t codePoint) {
    char buffer[8];
    std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(codePoint));
    out += buffer;
}

// ---------- 解析器 ----------

class Parser {
  public:
    explicit Parser(const std::string& input) : input_(input) {}

    bool parseDocument(Value& out, std::string& error) {
        skipSpace();
        if (!parseValue(out, 0)) {
            error = error_.empty() ? "invalid JSON" : error_;
            return false;
        }
        skipSpace();
        if (pos_ != input_.size()) {
            error = "trailing characters";
            return false;
        }
        return true;
    }

  private:
    static constexpr int kMaxDepth = 32;

    bool fail(const char* message) {
        if (error_.empty()) error_ = message;
        return false;
    }

    void skipSpace() {
        while (pos_ < input_.size()) {
            char c = input_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool consume(char expected) {
        if (pos_ >= input_.size() || input_[pos_] != expected) return false;
        ++pos_;
        return true;
    }

    bool parseValue(Value& out, int depth) {
        if (depth > kMaxDepth) return fail("nesting too deep");
        skipSpace();
        if (pos_ >= input_.size()) return fail("unexpected end of input");

        switch (input_[pos_]) {
            case '{':
                return parseObject(out, depth);
            case '[':
                return parseArray(out, depth);
            case '"':
                out.type = Value::Type::String;
                return parseString(out.text);
            case 't':
                if (input_.compare(pos_, 4, "true") != 0) return fail("invalid literal");
                pos_ += 4;
                out.type = Value::Type::Bool;
                out.boolean = true;
                return true;
            case 'f':
                if (input_.compare(pos_, 5, "false") != 0) return fail("invalid literal");
                pos_ += 5;
                out.type = Value::Type::Bool;
                out.boolean = false;
                return true;
            case 'n':
                if (input_.compare(pos_, 4, "null") != 0) return fail("invalid literal");
                pos_ += 4;
                out.type = Value::Type::Null;
                return true;
            default:
                return parseNumber(out);
        }
    }

    bool parseObject(Value& out, int depth) {
        out.type = Value::Type::Object;
        ++pos_;  // '{'
        skipSpace();
        if (consume('}')) return true;

        for (;;) {
            skipSpace();
            if (pos_ >= input_.size() || input_[pos_] != '"') return fail("expected object key");
            std::string key;
            if (!parseString(key)) return false;

            skipSpace();
            if (!consume(':')) return fail("expected ':'");

            Value value;
            if (!parseValue(value, depth + 1)) return false;
            out.members.emplace_back(std::move(key), std::move(value));

            skipSpace();
            if (consume(',')) continue;
            if (consume('}')) return true;
            return fail("expected ',' or '}'");
        }
    }

    bool parseArray(Value& out, int depth) {
        out.type = Value::Type::Array;
        ++pos_;  // '['
        skipSpace();
        if (consume(']')) return true;

        for (;;) {
            Value value;
            if (!parseValue(value, depth + 1)) return false;
            out.items.push_back(std::move(value));

            skipSpace();
            if (consume(',')) continue;
            if (consume(']')) return true;
            return fail("expected ',' or ']'");
        }
    }

    bool parseString(std::string& out) {
        ++pos_;  // '"'
        while (pos_ < input_.size()) {
            unsigned char c = static_cast<unsigned char>(input_[pos_]);
            if (c == '"') {
                ++pos_;
                return true;
            }
            if (c == '\\') {
                ++pos_;
                if (pos_ >= input_.size()) return fail("unexpected end of escape");
                char escape = input_[pos_++];
                switch (escape) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t codePoint = 0;
                        if (!parseHex4(codePoint)) return false;
                        if (codePoint >= 0xD800 && codePoint <= 0xDBFF) {
                            // 高位代理：必须紧跟一个低位代理，否则替换成 U+FFFD。
                            if (pos_ + 1 < input_.size() && input_[pos_] == '\\' &&
                                input_[pos_ + 1] == 'u') {
                                size_t saved = pos_;
                                pos_ += 2;
                                uint32_t low = 0;
                                if (!parseHex4(low)) return false;
                                if (low >= 0xDC00 && low <= 0xDFFF) {
                                    codePoint = 0x10000 + ((codePoint - 0xD800) << 10) +
                                                (low - 0xDC00);
                                } else {
                                    pos_ = saved;
                                    codePoint = 0xFFFD;
                                }
                            } else {
                                codePoint = 0xFFFD;
                            }
                        } else if (codePoint >= 0xDC00 && codePoint <= 0xDFFF) {
                            codePoint = 0xFFFD;
                        }
                        strutil::appendUtf8(out, codePoint);
                        break;
                    }
                    default:
                        return fail("invalid escape");
                }
                continue;
            }
            if (c < 0x20) return fail("control character in string");
            out.push_back(static_cast<char>(c));
            ++pos_;
        }
        return fail("unterminated string");
    }

    bool parseHex4(uint32_t& out) {
        if (pos_ + 4 > input_.size()) return fail("bad \\u escape");
        uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            char c = input_[pos_++];
            value <<= 4;
            if (c >= '0' && c <= '9') {
                value |= static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                value |= static_cast<uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                value |= static_cast<uint32_t>(c - 'A' + 10);
            } else {
                return fail("bad \\u escape");
            }
        }
        out = value;
        return true;
    }

    bool parseNumber(Value& out) {
        size_t start = pos_;
        bool integerLiteral = true;

        if (pos_ < input_.size() && input_[pos_] == '-') ++pos_;
        if (pos_ >= input_.size()) return fail("invalid number");
        if (input_[pos_] == '0') {
            ++pos_;
        } else if (input_[pos_] >= '1' && input_[pos_] <= '9') {
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
        } else {
            return fail("invalid number");
        }

        if (pos_ < input_.size() && input_[pos_] == '.') {
            integerLiteral = false;
            ++pos_;
            if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
                return fail("invalid number");
            }
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
        }
        if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
            integerLiteral = false;
            ++pos_;
            if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) ++pos_;
            if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
                return fail("invalid number");
            }
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') ++pos_;
        }

        std::string literal = input_.substr(start, pos_ - start);
        out.type = Value::Type::Number;
        out.integerLiteral = integerLiteral;
        out.number = std::strtod(literal.c_str(), nullptr);
        return true;
    }

    const std::string& input_;
    size_t pos_ = 0;
    std::string error_;
};

}  // namespace

namespace json {

void writeString(std::string& out, const std::string& s) {
    out.push_back('"');
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                case '<': out += "\\u003c"; break;
                case '>': out += "\\u003e"; break;
                case '&': out += "\\u0026"; break;
                default:
                    if (c < 0x20) {
                        appendUnicodeEscape(out, c);
                    } else {
                        out.push_back(static_cast<char>(c));
                    }
            }
            ++i;
            continue;
        }

        uint32_t codePoint = 0;
        size_t length = strutil::utf8Decode(s, i, codePoint);
        if (length == 0) {
            // 每个非法字节替换成一个 U+FFFD，与 Go 的 json 编码一致。
            out += "\\ufffd";
            ++i;
            continue;
        }
        if (codePoint == 0x2028 || codePoint == 0x2029) {
            appendUnicodeEscape(out, codePoint);
        } else {
            out.append(s, i, length);
        }
        i += length;
    }
    out.push_back('"');
}

void writeNumber(std::string& out, double value) {
    if (!std::isfinite(value)) {
        out += "null";
        return;
    }

    // Go 的 encoding/json：|x| < 1e-6 或 >= 1e21 用科学计数法，其余用普通小数；
    // 两种格式都取"最短可往返"的位数。
    double absolute = value < 0 ? -value : value;
    bool scientific = absolute != 0 && (absolute < 1e-6 || absolute >= 1e21);

    char buffer[64];
    auto result = scientific
                      ? std::to_chars(buffer, buffer + sizeof buffer, value,
                                      std::chars_format::scientific)
                      : std::to_chars(buffer, buffer + sizeof buffer, value,
                                      std::chars_format::fixed);
    if (result.ec != std::errc()) {
        std::snprintf(buffer, sizeof buffer, "%.17g", value);
        out += buffer;
        return;
    }
    out.append(buffer, static_cast<size_t>(result.ptr - buffer));
}

void writeInt(std::string& out, int64_t value) {
    char buffer[32];
    auto result = std::to_chars(buffer, buffer + sizeof buffer, value);
    out.append(buffer, static_cast<size_t>(result.ptr - buffer));
}

void writeBool(std::string& out, bool value) { out += value ? "true" : "false"; }

const Value* Value::find(const std::string& key) const {
    for (auto it = members.rbegin(); it != members.rend(); ++it) {
        if (it->first == key) return &it->second;
    }
    return nullptr;
}

bool Value::asInt(int& out) const {
    if (type != Type::Number || !integerLiteral) return false;
    if (!(number >= -2147483648.0 && number <= 2147483647.0)) return false;
    out = static_cast<int>(number);
    return true;
}

bool Value::asString(std::string& out) const {
    if (type != Type::String) return false;
    out = text;
    return true;
}

bool Value::asBool(bool& out) const {
    if (type != Type::Bool) return false;
    out = boolean;
    return true;
}

bool parse(const std::string& input, Value& out, std::string& error) {
    out = Value();
    Parser parser(input);
    return parser.parseDocument(out, error);
}

}  // namespace json
