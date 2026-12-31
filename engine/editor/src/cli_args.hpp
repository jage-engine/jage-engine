#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"

namespace jage::editor {

constexpr std::string_view kCliParams[] = {"args"};

// Splits an optional `"args"` string property on spaces while keeping double-quoted groups intact.
inline std::vector<std::string> split_cli_args(const core::json::Value& params) {
    std::vector<std::string> parts;
    const core::json::Value* a = params.type() == core::json::Type::Object ? params.find("args") : nullptr;
    if (a == nullptr || a->type() != core::json::Type::String) return parts;
    std::string cur;
    bool quoted = false, in_string = false, escaped = false;
    std::size_t depth = 0;
    for (const char ch : a->as_string()) {
        // Keep a --set key={...} object in one argument, including its JSON quotes.
        if (depth || (ch == '{' && !quoted && cur.ends_with('=') && !parts.empty() && parts.back() == "--set")) {
            cur.push_back(ch);
            if (escaped) escaped = false;
            else if (in_string && ch == '\\') escaped = true;
            else if (ch == '"') in_string = !in_string;
            else if (!in_string && ch == '{') ++depth;
            else if (!in_string && ch == '}') --depth;
            continue;
        }
        if (ch == '"') { quoted = !quoted; continue; }
        if (ch == ' ' && !quoted) { if (!cur.empty()) { parts.push_back(cur); cur.clear(); } continue; }
        cur.push_back(ch);
    }
    if (!cur.empty()) parts.push_back(cur);
    return parts;
}

}  // namespace jage::editor
