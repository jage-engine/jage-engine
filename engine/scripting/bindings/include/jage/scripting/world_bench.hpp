#pragma once
#include <span>
#include <string>
#include <string_view>
#include "jage/core/json.hpp"

namespace jage::ui {
int world_bench(std::span<const std::string_view> args, core::json::Value& report, std::string& error);
}  // namespace jage::ui
