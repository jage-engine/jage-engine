#pragma once
#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <string_view>

#include "jage/roads/document.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::detail {

using namespace core::json;
using Text = std::string_view;
using Names = std::initializer_list<Text>;
inline constexpr std::size_t max_bytes = 8 * 1024 * 1024;
inline constexpr Text lists[] = {"nodes", "ways", "stretches", "things", "crossings", "fields", "areas", "edits"};
inline bool one(Text s, Names choices) { return std::find(choices.begin(), choices.end(), s) != choices.end(); }
inline bool object(const Value& v) { return v.type() == Type::Object; }
inline bool array(const Value& v) { return v.type() == Type::Array; }
inline bool string(const Value& v) { return v.type() == Type::String; }
inline const Value& get(const Value& v, Text key) {
    static const Value missing;
    const auto* p = v.find(key);
    return p ? *p : missing;
}
inline const std::string& str(const Value& v, Text key) { return get(v, key).as_string(); }
inline bool number(const Value& v, double lo = -1e8, double hi = 1e8) {
    return v.is_number() && v.as_double() >= lo && v.as_double() <= hi;
}
bool identifier(Text s);
bool kind_name(Text s);
bool coordinate(const Value& v);
bool parse_file(Text text, Text format, Value& root, Problems& problems);
std::string decimal(double value);
std::string compact(const Value& value, Text context = {});
Value encode(const Document& d);
bool decode(const Value& root, Document& out, Problems& problems, Kinds kinds);
void references(Document& d, Problems& problems);
void check_features(const Document& d, Kinds kinds, Problems& problems, const ModelLookup& present = {});
void overrides(const Value& value, Text id, Problems& problems);

struct Fields {
    const Value& v;
    std::string id;
    Problems& problems;
    std::string prefix = {};
    void bad(Text key, Text allowed, Level level = Level::error) const;
    void expect(Text key, bool ok, Text allowed) const { if (!ok) bad(key, allowed); }
    void choice(Text key, Names choices, bool required = false) const;
    void range(Text key, double lo, double hi, bool required = false) const;
    void unknown(Names names, Object* extra = nullptr) const;
};

void rail_field(const Fields& f, Object& extra, bool kind);
void barrier_field(const Fields& f, Object* extra = nullptr);

inline bool failed(const Problems& problems, std::size_t start) {
    return std::any_of(problems.begin() + static_cast<std::ptrdiff_t>(start), problems.end(),
                       [](const Problem& p) { return p.level == Level::error; });
}
}  // namespace jage::roads::detail
JAGE_FP_STRICT_END
