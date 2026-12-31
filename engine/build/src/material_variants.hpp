#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/core/json.hpp"

namespace jage::build::detail {

// Parses build.max_variants_per_material (0 when unset = no limit); false on invalid type or value < 1.
[[nodiscard]] bool parse_max_variants_per_material(const core::json::Value* build_settings, std::uint64_t& out, std::string& error);

// Parses build.shader_census.keywords when present; false on invalid structure.
[[nodiscard]] bool parse_census_keyword_sets(const core::json::Value* build_settings, std::vector<std::vector<std::string>>& out, std::string& error);

// Collects shipped .material.json paths relative to assets/ using the build's own development-scene exclusion rules.
[[nodiscard]] bool collect_shipped_materials(std::string_view project_root, std::vector<std::string>& out_rel_paths, std::string& error, bool development = false);

// Verifies every material count stays at or below report.max_variants_per_material when > 0; false naming each offender and counts.
[[nodiscard]] bool check_material_variant_limit(const MaterialVariantReport& report, std::string& error);

// Counts distinct shader variants for `material_rel_paths` (paths relative to assets/) and optionally enforces a project-set limit.
[[nodiscard]] bool account_material_variants(std::string_view project_root, const core::json::Value* build_settings,
                                             const std::vector<std::string>& material_rel_paths,
                                             MaterialVariantReport& report, std::string& error, bool enforce_limit = true);

}  // namespace jage::build::detail
