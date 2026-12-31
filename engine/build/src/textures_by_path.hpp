#pragma once
// Controls which stripped material textures derive a second by-path blob (manual 28, "Derived textures").
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"

namespace jage::assets { class Database; }
namespace jage::renderer { struct DerivedTexturePlan; }
namespace jage::scene {
class Project;
struct LeftOutFiles;
}

namespace jage::build {

enum class TexturesByPathMode : std::uint8_t { Auto, All, None, Folders };

struct TexturesByPathPolicy {
    TexturesByPathMode mode = TexturesByPathMode::Auto;
    std::vector<std::string> folders;  // normalized asset-relative folder prefixes, sorted and unique
};

struct TexturesByPathScan {
    bool decided = true;
    std::string finding;  // human-readable verdict (what auto found, or why it stayed undecided)
    std::map<std::string, std::string, std::less<>> literal_textures;  // asset path below assets/ -> one-line kept-by reason
    [[nodiscard]] bool keeps_all() const noexcept { return !decided; }
};

[[nodiscard]] std::string_view textures_by_path_mode_name(TexturesByPathMode mode) noexcept;
[[nodiscard]] bool parse_textures_by_path_value(const core::json::Value& value, TexturesByPathPolicy& out, std::string& error);
[[nodiscard]] bool parse_textures_by_path_setting(const core::json::Value& settings, bool& present, TexturesByPathPolicy& out, std::string& error);
[[nodiscard]] bool parse_textures_by_path_cli(std::string_view arg, TexturesByPathPolicy& out, std::string& error);
[[nodiscard]] bool resolve_textures_by_path_policy(const scene::Project& project, std::string_view build_profile, const std::optional<std::string>& cli_override,
                                                   TexturesByPathPolicy& out, std::string& source_label, std::string& error);
[[nodiscard]] core::json::Value textures_by_path_json_value(const TexturesByPathPolicy& policy);
[[nodiscard]] bool set_textures_by_path_setting(scene::Project& project, std::string_view profile_name, const core::json::Value& value, std::string& error);
[[nodiscard]] bool textures_by_path_folder_match(const TexturesByPathPolicy& policy, std::string_view asset_path, std::string& matched_folder);

// Scans the project's readable C#/C++ sources, .csproj references, packages and scripts to determine which textures may be loaded by path.
[[nodiscard]] TexturesByPathScan scan_textures_by_path(const std::string& root, const scene::Project& project, const assets::Database& db,
                                                       const scene::LeftOutFiles& left_out, std::span<const std::string> extra_assemblies = {},
                                                       std::span<const std::string> extra_modules = {});

// Short human description of a derivation plan's role, colour space, normal channel count and target format.
[[nodiscard]] std::string describe_texture_plan_form(const renderer::DerivedTexturePlan& plan);

}  // namespace jage::build
