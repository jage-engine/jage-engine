#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"

namespace jage::renderer {

// One line for each key of a material file's `properties` and `textures` its shader does not know, each name once (manual 15, "Names a
// shader does not know"). A shader graph material is read against its graph; a graph that cannot be read gives that message alone.
[[nodiscard]] std::vector<std::string> material_name_issues(const core::json::Value& material, std::string_view assets_dir);

}  // namespace jage::renderer
