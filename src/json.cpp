#include "mole/json.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <sstream>

namespace mole {

namespace {

constexpr int kMaxParseDepth = 256;

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

class Parser {
public:
    Parser(const std::string& input, std::string& err)
        : input_(input), pos_(0), err_(err) {}

    bool parse_root(JsonValue& out) {
        skip_ws();
        if (!parse_value(out, 0)) return false;
        skip_ws();
        if (pos_ != input_.size()) {
            set_err("unexpected trailing characters");
            return false;
        }
        return true;
    }

private:
    void set_err(const std::string& msg) {
        if (err_.empty()) {
            err_ = "JSON parse error at offset " + std::to_string(pos_) + ": " + msg;
        }
    }

    void skip_ws() {
        while (pos_ < input_.size()) {
            char c = input_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool parse_value(JsonValue& out, int depth) {
        if (depth > kMaxParseDepth) {
            set_err("maximum nesting depth exceeded");
            return false;
        }
        skip_ws();
        if (pos_ >= input_.size()) {
            set_err("unexpected end of input");
            return false;
        }
        char c = input_[pos_];
        switch (c) {
            case '{': return parse_object(out, depth + 1);
            case '[': return parse_array(out, depth + 1);
            case '"': {
                std::string s;
                if (!parse_string(s)) return false;
                out = JsonValue(std::move(s));
                return true;
            }
            case 't': return parse_literal("true", JsonValue(true), out);
            case 'f': return parse_literal("false", JsonValue(false), out);
            case 'n': return parse_literal("null", JsonValue(nullptr), out);
            default:
                if (c == '-' || (c >= '0' && c <= '9')) {
                    return parse_number(out);
                }
                set_err(std::string("unexpected character '") + c + "'");
                return false;
        }
    }

    bool parse_literal(const char* lit, JsonValue val, JsonValue& out) {
        size_t i = 0;
        while (lit[i] != '\0') {
            if (pos_ >= input_.size() || input_[pos_] != lit[i]) {
                set_err(std::string("expected '") + lit + "'");
                return false;
            }
            ++pos_;
            ++i;
        }
        out = std::move(val);
        return true;
    }

    bool parse_hex4(uint32_t& out) {
        if (pos_ + 4 > input_.size()) {
            set_err("truncated \\uXXXX escape");
            return false;
        }
        uint32_t val = 0;
        for (int i = 0; i < 4; ++i) {
            char c = input_[pos_++];
            val <<= 4;
            if (c >= '0' && c <= '9') {
                val |= static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                val |= static_cast<uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                val |= static_cast<uint32_t>(c - 'A' + 10);
            } else {
                set_err("invalid hex digit in \\uXXXX escape");
                return false;
            }
        }
        out = val;
        return true;
    }

    bool parse_string(std::string& out) {
        if (pos_ >= input_.size() || input_[pos_] != '"') {
            set_err("expected '\"'");
            return false;
        }
        ++pos_;
        out.clear();
        while (pos_ < input_.size()) {
            unsigned char uc = static_cast<unsigned char>(input_[pos_++]);
            if (uc == '"') {
                return true;
            }
            if (uc < 0x20) {
                set_err("unescaped control character in string");
                return false;
            }
            if (uc == '\\') {
                if (pos_ >= input_.size()) {
                    set_err("unterminated escape sequence");
                    return false;
                }
                char esc = input_[pos_++];
                switch (esc) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parse_hex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            // High surrogate must be followed by low surrogate
                            if (pos_ + 2 <= input_.size() && input_[pos_] == '\\' && input_[pos_ + 1] == 'u') {
                                pos_ += 2;
                                uint32_t low = 0;
                                if (!parse_hex4(low)) return false;
                                if (low < 0xDC00 || low > 0xDFFF) {
                                    set_err("invalid low surrogate in \\uXXXX escape");
                                    return false;
                                }
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                            } else {
                                set_err("unpaired high surrogate in \\uXXXX escape");
                                return false;
                            }
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            set_err("unexpected low surrogate in \\uXXXX escape");
                            return false;
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default:
                        set_err(std::string("invalid escape character '\\") + esc + "'");
                        return false;
                }
            } else {
                out.push_back(static_cast<char>(uc));
            }
        }
        set_err("unterminated string");
        return false;
    }

    bool parse_number(JsonValue& out) {
        size_t start = pos_;
        if (input_[pos_] == '-') {
            ++pos_;
            if (pos_ >= input_.size()) {
                set_err("expected digit after '-'");
                return false;
            }
        }
        if (input_[pos_] == '0') {
            ++pos_;
            if (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                set_err("leading zeros not allowed in JSON numbers");
                return false;
            }
        } else if (input_[pos_] >= '1' && input_[pos_] <= '9') {
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                ++pos_;
            }
        } else {
            set_err("invalid number");
            return false;
        }

        bool is_float = false;
        if (pos_ < input_.size() && input_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
                set_err("expected digit after decimal point");
                return false;
            }
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                ++pos_;
            }
        }

        if (pos_ < input_.size() && (input_[pos_] == 'e' || input_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < input_.size() && (input_[pos_] == '+' || input_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= input_.size() || input_[pos_] < '0' || input_[pos_] > '9') {
                set_err("expected digit in exponent");
                return false;
            }
            while (pos_ < input_.size() && input_[pos_] >= '0' && input_[pos_] <= '9') {
                ++pos_;
            }
        }

        const char* begin_ptr = input_.data() + start;
        const char* end_ptr = input_.data() + pos_;

        if (!is_float) {
            int64_t ival = 0;
            auto res = std::from_chars(begin_ptr, end_ptr, ival);
            if (res.ec == std::errc() && res.ptr == end_ptr) {
                out = JsonValue(ival);
                return true;
            }
            // Fall through to double if out of int64_t range
        }

        std::string num_str(begin_ptr, end_ptr);
        char* parse_end = nullptr;
        double dval = std::strtod(num_str.c_str(), &parse_end);
        if (parse_end != num_str.c_str() + num_str.size() || !std::isfinite(dval)) {
            set_err("number out of range");
            return false;
        }
        out = JsonValue(dval);
        return true;
    }

    bool parse_array(JsonValue& out, int depth) {
        ++pos_; // consume '['
        JsonValue arr = JsonValue::array();
        skip_ws();
        if (pos_ < input_.size() && input_[pos_] == ']') {
            ++pos_;
            out = std::move(arr);
            return true;
        }
        while (true) {
            JsonValue elem;
            if (!parse_value(elem, depth)) return false;
            arr.push(std::move(elem));
            skip_ws();
            if (pos_ >= input_.size()) {
                set_err("unterminated array");
                return false;
            }
            if (input_[pos_] == ']') {
                ++pos_;
                out = std::move(arr);
                return true;
            }
            if (input_[pos_] != ',') {
                set_err("expected ',' or ']' in array");
                return false;
            }
            ++pos_;
        }
    }

    bool parse_object(JsonValue& out, int depth) {
        ++pos_; // consume '{'
        JsonValue obj = JsonValue::object();
        skip_ws();
        if (pos_ < input_.size() && input_[pos_] == '}') {
            ++pos_;
            out = std::move(obj);
            return true;
        }
        while (true) {
            skip_ws();
            if (pos_ >= input_.size() || input_[pos_] != '"') {
                set_err("expected string key in object");
                return false;
            }
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (pos_ >= input_.size() || input_[pos_] != ':') {
                set_err("expected ':' after object key");
                return false;
            }
            ++pos_;
            JsonValue val;
            if (!parse_value(val, depth)) return false;
            obj.set(key, std::move(val));
            skip_ws();
            if (pos_ >= input_.size()) {
                set_err("unterminated object");
                return false;
            }
            if (input_[pos_] == '}') {
                ++pos_;
                out = std::move(obj);
                return true;
            }
            if (input_[pos_] != ',') {
                set_err("expected ',' or '}' in object");
                return false;
            }
            ++pos_;
        }
    }

    const std::string& input_;
    size_t pos_;
    std::string& err_;
};

} // namespace

std::string JsonValue::escape_string(const std::string& s) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out.push_back(kHex[(c >> 4) & 0x0F]);
                    out.push_back(kHex[c & 0x0F]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string JsonValue::serialize(bool pretty, int indent) const {
    switch (type_) {
        case Type::Null:
            return "null";
        case Type::Bool:
            return bool_val_ ? "true" : "false";
        case Type::Int:
            return std::to_string(int_val_);
        case Type::Double: {
            if (!std::isfinite(double_val_)) {
                return "null";
            }
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.15g", double_val_);
            std::string s(buf);
            if (s.find('.') == std::string::npos &&
                s.find('e') == std::string::npos &&
                s.find('E') == std::string::npos) {
                s += ".0";
            }
            return s;
        }
        case Type::String:
            return "\"" + escape_string(str_val_) + "\"";
        case Type::Array: {
            if (arr_val_.empty()) return "[]";
            std::string out = "[";
            std::string child_pad = pretty ? std::string(static_cast<size_t>(indent + 2), ' ') : "";
            std::string close_pad = pretty ? std::string(static_cast<size_t>(indent), ' ') : "";
            for (size_t i = 0; i < arr_val_.size(); ++i) {
                if (i > 0) out += ",";
                if (pretty) {
                    out += "\n" + child_pad;
                }
                out += arr_val_[i].serialize(pretty, indent + 2);
            }
            if (pretty) {
                out += "\n" + close_pad;
            }
            out += "]";
            return out;
        }
        case Type::Object: {
            if (obj_val_.empty()) return "{}";
            std::string out = "{";
            std::string child_pad = pretty ? std::string(static_cast<size_t>(indent + 2), ' ') : "";
            std::string close_pad = pretty ? std::string(static_cast<size_t>(indent), ' ') : "";
            for (size_t i = 0; i < obj_val_.size(); ++i) {
                if (i > 0) out += ",";
                if (pretty) {
                    out += "\n" + child_pad;
                }
                out += "\"" + escape_string(obj_val_[i].first) + "\"";
                out += pretty ? ": " : ":";
                out += obj_val_[i].second.serialize(pretty, indent + 2);
            }
            if (pretty) {
                out += "\n" + close_pad;
            }
            out += "}";
            return out;
        }
    }
    return "null";
}

bool JsonValue::parse(const std::string& input, JsonValue& out, std::string& err) {
    err.clear();
    Parser parser(input, err);
    return parser.parse_root(out);
}

} // namespace mole
