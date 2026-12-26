// Wallpaper project — services/common/Json.h
// Small, dependency-free JSON DOM + parser + serializer.
//
// Supported JSON types and operations:
//   * DOM: null / bool / int64 / double / string / array / object
//   * strict RFC 8259 parser (UTF-8 pass-through, \\uXXXX escapes, no comments,
//     no trailing commas), with line/column error messages
//   * deterministic serializer (compact or pretty) that preserves object order
// Limitations: no JSON Pointer / schema validation, no
// NaN/Infinity, integers are limited to int64 range, duplicate object keys keep
// the last occurrence by default, maximum nesting depth 200.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wp::json {

class Value;
using Array = std::vector<Value>;
using Member = std::pair<std::string, Value>;
using Object = std::vector<Member>;

class Value {
public:
    enum class Type { Null, Bool, Int, Double, String, Array, Object };

    Value() noexcept;
    Value(std::nullptr_t) noexcept;
    Value(bool value) noexcept;
    Value(int value) noexcept;
    Value(int64_t value) noexcept;
    Value(double value) noexcept;
    Value(const char* value);
    Value(std::string value);
    Value(std::string_view value);

    static Value MakeArray();
    static Value MakeArray(Array values);
    static Value MakeObject();

    Type type() const noexcept { return type_; }
    bool is_null() const noexcept { return type_ == Type::Null; }
    bool is_bool() const noexcept { return type_ == Type::Bool; }
    bool is_number() const noexcept { return type_ == Type::Int || type_ == Type::Double; }
    bool is_int() const noexcept { return type_ == Type::Int; }
    bool is_double() const noexcept { return type_ == Type::Double; }
    bool is_string() const noexcept { return type_ == Type::String; }
    bool is_array() const noexcept { return type_ == Type::Array; }
    bool is_object() const noexcept { return type_ == Type::Object; }

    bool as_bool(bool fallback = false) const noexcept;
    int64_t as_int(int64_t fallback = 0) const noexcept;
    double as_double(double fallback = 0.0) const noexcept;
    // Returns a copy only when the value is a string.
    std::string as_string(std::string_view fallback = {}) const;
    // Precondition: is_string().
    const std::string& string_ref() const noexcept;

    // --- array -------------------------------------------------------------
    size_t size() const noexcept;  // array/object element count, otherwise 0
    bool empty() const noexcept { return size() == 0; }
    const Value& at(size_t index) const;  // throws std::out_of_range
    Value& at(size_t index);
    void push_back(Value value);  // converts *this to an array if needed
    const Array* array() const noexcept;
    Array* array() noexcept;

    // --- object ------------------------------------------------------------
    const Value* find(std::string_view key) const noexcept;
    Value* find(std::string_view key) noexcept;
    bool contains(std::string_view key) const noexcept { return find(key) != nullptr; }
    // Returns an existing member or inserts a null member.
    Value& operator[](std::string_view key);
    void set(std::string key, Value value);
    const Object* object() const noexcept;
    Object* object() noexcept;

    // --- serialization -----------------------------------------------------
    // indent < 0 -> compact; indent >= 0 -> pretty printed with that many spaces.
    std::string dump(int indent = -1) const;
    void dump_to(std::string& out, int indent = -1) const;

    // --- parsing -----------------------------------------------------------
    // Returns std::nullopt on error; `error` (when non-null) receives a
    // "line L, column C: reason" message.  Leading UTF-8 BOM is tolerated.
    static std::optional<Value> parse(std::string_view text, std::string* error = nullptr,
                                      bool reject_duplicate_keys = false);

private:
    void write(std::string& out, int indent, int depth) const;
    Type type_ = Type::Null;
    bool bool_ = false;
    int64_t int_ = 0;
    double double_ = 0.0;
    std::string string_;
    std::vector<Value> array_;
    std::vector<Member> object_;
};

// Convenience getters on a JSON object: return `fallback` when the member is
// missing or has an incompatible type.
bool GetBool(const Value& object, std::string_view key, bool fallback);
int64_t GetInt(const Value& object, std::string_view key, int64_t fallback);
double GetDouble(const Value& object, std::string_view key, double fallback);
std::string GetString(const Value& object, std::string_view key, std::string_view fallback = {});

}  // namespace wp::json
