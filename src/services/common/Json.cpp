// Wallpaper project — services/common/Json.cpp
#include "common/Json.h"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <system_error>

namespace wp::json {
namespace {

constexpr int kMaxDepth = 200;

bool IsIntegral(double value) {
    return std::isfinite(value) && std::floor(value) == value && value >= -9.2233720368547758e18 &&
           value <= 9.2233720368547758e18;
}

void AppendUtf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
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

void WriteEscaped(std::string& out, std::string_view text) {
    out.push_back('"');
    for (unsigned char c : text) {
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
                    static const char kHex[] = "0123456789abcdef";
                    out += "\\u00";
                    out.push_back(kHex[(c >> 4) & 0xF]);
                    out.push_back(kHex[c & 0xF]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
}

// ---------------------------------------------------------------------------
// Recursive descent parser
// ---------------------------------------------------------------------------
class Parser {
public:
    Parser(std::string_view text, std::string* error, bool reject_duplicate_keys)
        : text_(text), error_(error), reject_duplicate_keys_(reject_duplicate_keys) {}

    std::optional<Value> Run() {
        if (text_.size() >= 3 && static_cast<unsigned char>(text_[0]) == 0xEF &&
            static_cast<unsigned char>(text_[1]) == 0xBB &&
            static_cast<unsigned char>(text_[2]) == 0xBF) {
            pos_ = 3;
        }
        SkipWhitespace();
        Value value;
        if (!ParseValue(value, 0)) return std::nullopt;
        SkipWhitespace();
        if (pos_ != text_.size()) {
            Fail("unexpected trailing characters");
            return std::nullopt;
        }
        return value;
    }

private:
    bool Fail(std::string_view reason) {
        if (error_) {
            size_t line = 1;
            size_t column = 1;
            for (size_t i = 0; i < pos_ && i < text_.size(); ++i) {
                if (text_[i] == '\n') {
                    ++line;
                    column = 1;
                } else {
                    ++column;
                }
            }
            *error_ = "line " + std::to_string(line) + ", column " + std::to_string(column) + ": " +
                      std::string(reason);
        }
        return false;
    }

    bool AtEnd() const { return pos_ >= text_.size(); }
    char Peek() const { return AtEnd() ? '\0' : text_[pos_]; }

    void SkipWhitespace() {
        while (!AtEnd()) {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool ParseValue(Value& out, int depth) {
        if (depth > kMaxDepth) return Fail("maximum nesting depth exceeded");
        if (AtEnd()) return Fail("unexpected end of input");
        switch (Peek()) {
            case '{': return ParseObject(out, depth);
            case '[': return ParseArray(out, depth);
            case '"': {
                std::string s;
                if (!ParseString(s)) return false;
                out = Value(std::move(s));
                return true;
            }
            case 't':
                if (text_.substr(pos_, 4) == "true") {
                    pos_ += 4;
                    out = Value(true);
                    return true;
                }
                return Fail("invalid literal (expected 'true')");
            case 'f':
                if (text_.substr(pos_, 5) == "false") {
                    pos_ += 5;
                    out = Value(false);
                    return true;
                }
                return Fail("invalid literal (expected 'false')");
            case 'n':
                if (text_.substr(pos_, 4) == "null") {
                    pos_ += 4;
                    out = Value(nullptr);
                    return true;
                }
                return Fail("invalid literal (expected 'null')");
            default:
                return ParseNumber(out);
        }
    }

    bool ParseObject(Value& out, int depth) {
        ++pos_;  // '{'
        out = Value::MakeObject();
        SkipWhitespace();
        if (Peek() == '}') {
            ++pos_;
            return true;
        }
        while (true) {
            SkipWhitespace();
            if (Peek() != '"') return Fail("expected object key string");
            std::string key;
            if (!ParseString(key)) return false;
            SkipWhitespace();
            if (Peek() != ':') return Fail("expected ':' after object key");
            ++pos_;
            SkipWhitespace();
            Value value;
            if (!ParseValue(value, depth + 1)) return false;
            if (reject_duplicate_keys_ && out.contains(key)) return Fail("duplicate object key");
            out.set(std::move(key), std::move(value));
            SkipWhitespace();
            if (Peek() == ',') {
                ++pos_;
                continue;
            }
            if (Peek() == '}') {
                ++pos_;
                return true;
            }
            return Fail("expected ',' or '}' in object");
        }
    }

    bool ParseArray(Value& out, int depth) {
        ++pos_;  // '['
        out = Value::MakeArray();
        SkipWhitespace();
        if (Peek() == ']') {
            ++pos_;
            return true;
        }
        while (true) {
            SkipWhitespace();
            Value value;
            if (!ParseValue(value, depth + 1)) return false;
            out.push_back(std::move(value));
            SkipWhitespace();
            if (Peek() == ',') {
                ++pos_;
                continue;
            }
            if (Peek() == ']') {
                ++pos_;
                return true;
            }
            return Fail("expected ',' or ']' in array");
        }
    }

    bool ParseHex4(uint32_t& out) {
        if (pos_ + 4 > text_.size()) return Fail("truncated \\u escape");
        uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = text_[pos_ + static_cast<size_t>(i)];
            uint32_t digit;
            if (c >= '0' && c <= '9') {
                digit = static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                digit = static_cast<uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                digit = static_cast<uint32_t>(c - 'A' + 10);
            } else {
                return Fail("invalid hex digit in \\u escape");
            }
            value = (value << 4) | digit;
        }
        pos_ += 4;
        out = value;
        return true;
    }

    bool ParseString(std::string& out) {
        ++pos_;  // opening quote
        out.clear();
        while (!AtEnd()) {
            const char c = text_[pos_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return Fail("unescaped control character in string");
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (AtEnd()) return Fail("truncated escape sequence");
            const char esc = text_[pos_++];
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
                    uint32_t cp = 0;
                    if (!ParseHex4(cp)) return false;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        // High surrogate: a low surrogate escape must follow.
                        if (pos_ + 6 > text_.size() || text_[pos_] != '\\' || text_[pos_ + 1] != 'u') {
                            return Fail("high surrogate without low surrogate");
                        }
                        pos_ += 2;
                        uint32_t low = 0;
                        if (!ParseHex4(low)) return false;
                        if (low < 0xDC00 || low > 0xDFFF) return Fail("invalid low surrogate");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return Fail("unexpected low surrogate");
                    }
                    AppendUtf8(out, cp);
                    break;
                }
                default:
                    return Fail("invalid escape sequence");
            }
        }
        return Fail("unterminated string");
    }

    bool ParseNumber(Value& out) {
        const size_t start = pos_;
        if (Peek() == '-') ++pos_;
        if (AtEnd()) return Fail("truncated number");
        if (Peek() == '0') {
            ++pos_;
            if (!AtEnd() && Peek() >= '0' && Peek() <= '9') return Fail("leading zeros are not allowed");
        } else if (Peek() >= '1' && Peek() <= '9') {
            while (!AtEnd() && Peek() >= '0' && Peek() <= '9') ++pos_;
        } else {
            return Fail("invalid value");
        }
        bool isDouble = false;
        if (!AtEnd() && Peek() == '.') {
            isDouble = true;
            ++pos_;
            if (AtEnd() || Peek() < '0' || Peek() > '9') return Fail("expected digit after decimal point");
            while (!AtEnd() && Peek() >= '0' && Peek() <= '9') ++pos_;
        }
        if (!AtEnd() && (Peek() == 'e' || Peek() == 'E')) {
            isDouble = true;
            ++pos_;
            if (!AtEnd() && (Peek() == '+' || Peek() == '-')) ++pos_;
            if (AtEnd() || Peek() < '0' || Peek() > '9') return Fail("expected digit in exponent");
            while (!AtEnd() && Peek() >= '0' && Peek() <= '9') ++pos_;
        }
        const std::string_view token = text_.substr(start, pos_ - start);
        if (!isDouble) {
            int64_t integer = 0;
            const auto result = std::from_chars(token.data(), token.data() + token.size(), integer);
            if (result.ec == std::errc() && result.ptr == token.data() + token.size()) {
                out = Value(integer);
                return true;
            }
            // Out-of-range integers fall through to double representation.
        }
        double number = 0.0;
        const auto result = std::from_chars(token.data(), token.data() + token.size(), number);
        if (result.ec != std::errc() || result.ptr != token.data() + token.size() || !std::isfinite(number)) {
            return Fail("invalid number");
        }
        out = Value(number);
        return true;
    }

    std::string_view text_;
    std::string* error_ = nullptr;
    bool reject_duplicate_keys_ = false;
    size_t pos_ = 0;
};

}  // namespace

// ---------------------------------------------------------------------------
// Value
// ---------------------------------------------------------------------------
Value::Value() noexcept = default;
Value::Value(std::nullptr_t) noexcept {}
Value::Value(bool value) noexcept : type_(Type::Bool), bool_(value) {}
Value::Value(int value) noexcept : type_(Type::Int), int_(value) {}
Value::Value(int64_t value) noexcept : type_(Type::Int), int_(value) {}
Value::Value(double value) noexcept : type_(Type::Double), double_(value) {}
Value::Value(const char* value) : type_(Type::String), string_(value ? value : "") {}
Value::Value(std::string value) : type_(Type::String), string_(std::move(value)) {}
Value::Value(std::string_view value) : type_(Type::String), string_(value) {}

Value Value::MakeArray() {
    Value value;
    value.type_ = Type::Array;
    return value;
}
Value Value::MakeArray(Array values) {
    Value value;
    value.type_ = Type::Array;
    value.array_ = std::move(values);
    return value;
}
Value Value::MakeObject() {
    Value value;
    value.type_ = Type::Object;
    return value;
}

bool Value::as_bool(bool fallback) const noexcept {
    return type_ == Type::Bool ? bool_ : fallback;
}

int64_t Value::as_int(int64_t fallback) const noexcept {
    if (type_ == Type::Int) return int_;
    if (type_ == Type::Double && IsIntegral(double_)) return static_cast<int64_t>(double_);
    return fallback;
}

double Value::as_double(double fallback) const noexcept {
    if (type_ == Type::Double) return double_;
    if (type_ == Type::Int) return static_cast<double>(int_);
    return fallback;
}

std::string Value::as_string(std::string_view fallback) const {
    return type_ == Type::String ? string_ : std::string(fallback);
}

const std::string& Value::string_ref() const noexcept { return string_; }

size_t Value::size() const noexcept {
    if (type_ == Type::Array) return array_.size();
    if (type_ == Type::Object) return object_.size();
    return 0;
}

const Value& Value::at(size_t index) const {
    if (type_ != Type::Array || index >= array_.size()) throw std::out_of_range("json::Value::at");
    return array_[index];
}

Value& Value::at(size_t index) {
    if (type_ != Type::Array || index >= array_.size()) throw std::out_of_range("json::Value::at");
    return array_[index];
}

void Value::push_back(Value value) {
    if (type_ != Type::Array) {
        type_ = Type::Array;
        array_.clear();
    }
    array_.push_back(std::move(value));
}

const Array* Value::array() const noexcept { return type_ == Type::Array ? &array_ : nullptr; }
Array* Value::array() noexcept { return type_ == Type::Array ? &array_ : nullptr; }

const Value* Value::find(std::string_view key) const noexcept {
    if (type_ != Type::Object) return nullptr;
    for (auto it = object_.rbegin(); it != object_.rend(); ++it) {
        if (it->first == key) return &it->second;
    }
    return nullptr;
}

Value* Value::find(std::string_view key) noexcept {
    if (type_ != Type::Object) return nullptr;
    for (auto it = object_.rbegin(); it != object_.rend(); ++it) {
        if (it->first == key) return &it->second;
    }
    return nullptr;
}

Value& Value::operator[](std::string_view key) {
    if (type_ != Type::Object) {
        type_ = Type::Object;
        object_.clear();
    }
    if (Value* existing = find(key)) return *existing;
    object_.emplace_back(std::string(key), Value());
    return object_.back().second;
}

void Value::set(std::string key, Value value) {
    if (type_ != Type::Object) {
        type_ = Type::Object;
        object_.clear();
    }
    for (auto& member : object_) {
        if (member.first == key) {
            member.second = std::move(value);
            return;
        }
    }
    object_.emplace_back(std::move(key), std::move(value));
}

const Object* Value::object() const noexcept { return type_ == Type::Object ? &object_ : nullptr; }
Object* Value::object() noexcept { return type_ == Type::Object ? &object_ : nullptr; }

std::string Value::dump(int indent) const {
    std::string out;
    dump_to(out, indent);
    return out;
}

void Value::dump_to(std::string& out, int indent) const { write(out, indent, 0); }

void Value::write(std::string& out, int indent, int depth) const {
    const bool pretty = indent >= 0;
    auto newline = [&](int d) {
        if (!pretty) return;
        out.push_back('\n');
        out.append(static_cast<size_t>(indent * d), ' ');
    };
    switch (type_) {
        case Type::Null: out += "null"; break;
        case Type::Bool: out += bool_ ? "true" : "false"; break;
        case Type::Int: out += std::to_string(int_); break;
        case Type::Double: {
            char buffer[64];
            const auto result = std::to_chars(buffer, buffer + sizeof(buffer), double_);
            if (result.ec == std::errc()) {
                out.append(buffer, result.ptr);
            } else {
                out += "0";
            }
            break;
        }
        case Type::String: WriteEscaped(out, string_); break;
        case Type::Array: {
            out.push_back('[');
            for (size_t i = 0; i < array_.size(); ++i) {
                if (i > 0) out.push_back(',');
                newline(depth + 1);
                array_[i].write(out, indent, depth + 1);
            }
            if (!array_.empty()) newline(depth);
            out.push_back(']');
            break;
        }
        case Type::Object: {
            out.push_back('{');
            for (size_t i = 0; i < object_.size(); ++i) {
                if (i > 0) out.push_back(',');
                newline(depth + 1);
                WriteEscaped(out, object_[i].first);
                out.push_back(':');
                if (pretty) out.push_back(' ');
                object_[i].second.write(out, indent, depth + 1);
            }
            if (!object_.empty()) newline(depth);
            out.push_back('}');
            break;
        }
    }
}

std::optional<Value> Value::parse(std::string_view text, std::string* error, bool reject_duplicate_keys) {
    if (error) error->clear();
    Parser parser(text, error, reject_duplicate_keys);
    return parser.Run();
}

bool GetBool(const Value& object, std::string_view key, bool fallback) {
    const Value* member = object.find(key);
    return member && member->is_bool() ? member->as_bool() : fallback;
}

int64_t GetInt(const Value& object, std::string_view key, int64_t fallback) {
    const Value* member = object.find(key);
    return member && member->is_number() ? member->as_int(fallback) : fallback;
}

double GetDouble(const Value& object, std::string_view key, double fallback) {
    const Value* member = object.find(key);
    return member && member->is_number() ? member->as_double(fallback) : fallback;
}

std::string GetString(const Value& object, std::string_view key, std::string_view fallback) {
    const Value* member = object.find(key);
    return member && member->is_string() ? member->as_string() : std::string(fallback);
}

}  // namespace wp::json
