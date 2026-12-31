#pragma once

#include <algorithm>
#include <string>
#include <string_view>

#include "jage/core/json.hpp"

namespace jage::build::detail {

inline std::string text_member(const core::json::Value& v, std::string_view name) {
    const core::json::Value* m = v.find(name);
    return m != nullptr && m->type() == core::json::Type::String ? m->as_string() : std::string();
}

inline bool hex_text(std::string_view s) {
    return std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

}  // namespace jage::build::detail
