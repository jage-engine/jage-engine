#pragma once
#include "jage/editor/object_why.hpp"
#include "jage/editor/session.hpp"

namespace jage::editor::why {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

inline std::string text(const Value& v, const char* field, std::string fallback = {}) {
    const auto* f = v.find(field);
    return f && f->type() == Type::String ? f->as_string() : fallback;
}
inline double number(const Value& v, const char* field, double fallback = 0) {
    const auto* f = v.find(field);
    return f && f->is_number() ? f->as_double() : fallback;
}
inline bool flag(const Value& v, const char* field, bool fallback = false) {
    const auto* f = v.find(field);
    return f && f->type() == Type::Bool ? f->as_bool() : fallback;
}
inline bool present(const Value& v) { return v.type() == Type::Object; }
inline bool none(std::string_view id) { return id.empty() || id.find_first_not_of('0') == std::string_view::npos; }
}  // namespace jage::editor::why
