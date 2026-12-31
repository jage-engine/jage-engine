#pragma once
#include <cstdio>
#include <span>
#include <string>
#include "jage/core/json.hpp"
#include "jage/water/water.hpp"

namespace jage::water::command {
using core::json::Array;
using core::json::Object;
using core::json::Value;
inline std::string hex(std::uint64_t h) { char b[24]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(h)); return b; }
inline Value vec(Vec3 v) { return Value(Array{Value(static_cast<double>(v.x)), Value(static_cast<double>(v.y)), Value(static_cast<double>(v.z))}); }
inline std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
inline void print(const Value& v) { std::printf("%s\n", core::json::write(v).c_str()); }
}  // namespace jage::water::command
