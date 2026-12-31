#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::core::json {

// The JSON document model: insertion-ordered objects, integer-preserving numbers, a deterministic writer (manual 02).
class Value;
using Object = std::vector<std::pair<std::string, Value>>;
using Array = std::vector<Value>;

enum class Type : std::uint8_t { Null, Bool, Int, Double, String, Array, Object };

class Value {
public:
    Value() = default;
    Value(std::nullptr_t) {}
    Value(bool b) : type_(Type::Bool), b_(b) {}
    Value(int i) : type_(Type::Int), i_(i) {}
    Value(std::int64_t i) : type_(Type::Int), i_(i) {}
    Value(std::uint64_t u) : type_(Type::Int), i_(static_cast<std::int64_t>(u)) {}  // its bits, written as the int64 they make
    // an integer literal above INT64_MAX as read from text: as_uint holds it, it writes back as the same digits
    [[nodiscard]] static Value unsigned_literal(std::uint64_t u) noexcept { Value v(u); v.b_ = u > static_cast<std::uint64_t>(INT64_MAX); return v; }
    Value(double d) : type_(Type::Double), d_(d) {}
    Value(std::string s) : type_(Type::String), s_(std::move(s)) {}
    Value(std::string_view s) : type_(Type::String), s_(s) {}
    Value(const char* s) : type_(Type::String), s_(s) {}
    Value(Array a) : type_(Type::Array), a_(std::make_unique<Array>(std::move(a))) {}
    Value(Object o) : type_(Type::Object), o_(std::make_unique<Object>(std::move(o))) {}
    Value(const Value& v) { *this = v; }
    Value(Value&&) noexcept = default;
    // Copy and destruction walk the tree with an explicit heap stack, so a document of any depth
    // can be copied and released on a thread with a small stack.
    ~Value();
    Value& operator=(const Value& v);
    Value& operator=(Value&&) noexcept = default;

    [[nodiscard]] Type type() const noexcept { return type_; }
    [[nodiscard]] bool is_null() const noexcept { return type_ == Type::Null; }
    [[nodiscard]] bool is_number() const noexcept { return type_ == Type::Int || type_ == Type::Double; }
    [[nodiscard]] bool as_bool() const noexcept { return b_; }
    [[nodiscard]] std::int64_t as_int() const noexcept { return type_ != Type::Double ? (b_ && type_ == Type::Int ? INT64_MAX : i_) : d_ >= -9.2e18 && d_ <= 9.2e18 ? static_cast<std::int64_t>(d_) : d_ > 0 ? INT64_MAX : INT64_MIN; }  // saturates
    // a U64's bits: an integer's own (a negative one written by an int64 cast included), a double saturated to [0, 2^64 - 1]
    [[nodiscard]] std::uint64_t as_uint() const noexcept { return type_ != Type::Double ? static_cast<std::uint64_t>(i_) : d_ > 0 ? (d_ < 18446744073709551616.0 ? static_cast<std::uint64_t>(d_) : UINT64_MAX) : 0; }
    [[nodiscard]] double as_double() const noexcept { return type_ == Type::Int ? (b_ ? static_cast<double>(static_cast<std::uint64_t>(i_)) : static_cast<double>(i_)) : d_; }
    [[nodiscard]] bool is_unsigned_int() const noexcept { return type_ == Type::Int && b_; }  // an integer above INT64_MAX: as_uint holds it
    [[nodiscard]] const std::string& as_string() const noexcept JAGE_LIFETIMEBOUND { return s_; }
    [[nodiscard]] Array& as_array() JAGE_LIFETIMEBOUND;
    [[nodiscard]] const Array& as_array() const JAGE_LIFETIMEBOUND;
    [[nodiscard]] Object& as_object() JAGE_LIFETIMEBOUND;
    [[nodiscard]] const Object& as_object() const JAGE_LIFETIMEBOUND;

    // Object helpers: nullptr when the key is absent or this is not an object.
    [[nodiscard]] const Value* find(std::string_view key) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] Value* find(std::string_view key) noexcept JAGE_LIFETIMEBOUND;
    Value& set(std::string_view key, Value v) JAGE_LIFETIMEBOUND;  // replaces in place or appends
    bool erase(std::string_view key);
    [[nodiscard]] std::uint64_t held_bytes() const;  // the heap below this value, for a memory pool; no recursion

private:
    void copy_from(const Value& src);
    void detach_nested(std::vector<Value>& into);

    Type type_ = Type::Null;
    bool b_ = false;
    std::int64_t i_ = 0;
    double d_ = 0.0;
    std::string s_;
    std::unique_ptr<Array> a_;
    std::unique_ptr<Object> o_;
};

struct ParseError {
    std::string message;
    int line = 0;
    int column = 0;
};

// Parses text; false with the error on failure, nesting beyond 256 levels refused, no recursion on any path.
bool parse(std::string_view text, Value& out, ParseError& error);

// Deterministic writer: 2-space indent, keys in stored order, integers without a fraction,
// doubles with the shortest round-trip representation, trailing newline. Any depth is written.
std::string write(const Value& v);
std::string write_line(const Value& v);
// The compact writer's text of a string and of a double, appended, for a writer that builds no Value.
void append_string(std::string& out, std::string_view s);
void append_number(std::string& out, double v);

// The shortest text that reads back as the same number, positional from 1e-6 to 1e15 (100000, 0.0001), else with an exponent.
[[nodiscard]] std::string shortest_number(double v);
[[nodiscard]] std::string shortest_number(float v);
// A whole text as a number in any locale ("2.5", "-1e3"); false on anything else, NaN and infinity included.
[[nodiscard]] bool read_number(std::string_view text, double& out);
// The longest leading number of a text ("12.5px", "2em") in any locale; `used` is its length, false and 0 when none leads.
[[nodiscard]] bool read_leading_number(std::string_view text, double& out, std::size_t& used);

}  // namespace jage::core::json

JAGE_FP_STRICT_END
