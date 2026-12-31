#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/rhi/rhi.hpp"

// The texture table of a built client (manual 28, "Derived textures"): the profile its blobs were derived for and,
// per texture, whether its source ships, its derivation keys and the key a load by path binds.
namespace jage::assets {

class Manifest;

inline constexpr std::string_view kTextureTablePath = "cache/textures/derived.json";
inline constexpr std::int64_t kTextureTableFormat = 3;

// A mobile client's texture formats, player.android_textures (manual 28, "Texture packs"): each with its profile, table and pack.
struct TexturePacks {
    std::vector<std::string> formats{"astc", "etc2"};
};
// Reads player.android_textures from the project's settings; a list of distinct "astc" and "etc2" (default both). False with `error`.
[[nodiscard]] bool read_texture_packs(const core::json::Value& settings, TexturePacks& out, std::string& error);
[[nodiscard]] std::string_view texture_format_profile(std::string_view format) noexcept;  // "mobile-astc", "mobile-etc2"
[[nodiscard]] std::string texture_format_table_path(const TexturePacks& packs, std::string_view format);
[[nodiscard]] std::string texture_format_pack(std::string_view format);  // "jage.textures-astc"
[[nodiscard]] rhi::Format texture_format_probe(std::string_view format) noexcept;  // the format a device must sample to take the pack

// The table this process reads below a project root (default kTextureTablePath): the player sets it once it chose a format.
void set_active_texture_table(std::string_view relative_path);
[[nodiscard]] std::string active_texture_table();

struct TextureTableEntry {
    bool source = true;               // the source image ships beside the blobs
    std::vector<core::Sha256> keys;   // every derivation the build made of it, sorted
    core::Sha256 by_path;             // the derivation of its own import settings (a stripped texture's load by path)
    bool has_by_path = false;
};

struct TerrainArrayEntry {
    std::uint32_t width = 0, height = 0;
    rhi::Format format = rhi::Format::RGBA8Unorm;
    std::vector<core::Sha256> keys;   // per-slice JAGETEX3 derivation keys
};

struct TextureTable {
    std::string profile;
    std::map<std::string, TextureTableEntry, std::less<>> textures;  // by path below assets/
    std::map<std::string, std::map<std::string, core::Sha256, std::less<>>, std::less<>> model_textures;  // model path -> "<role>:<image>" -> derivation key
    std::map<std::string, std::map<std::string, TerrainArrayEntry, std::less<>>, std::less<>> terrain_arrays;  // material path -> "splat"|"normal"|"mask"|"control" -> array slices
};

// Parses the table; `error` names the member that is wrong. The text is untrusted input.
[[nodiscard]] bool parse_texture_table(std::string_view text, TextureTable& out, std::string& error);
// The table's JSON: members and keys sorted, no absolute path.
[[nodiscard]] std::string texture_table_json(const TextureTable& table);

enum class TextureTableState { Absent, Ready, Broken };
struct TextureTableView {
    TextureTableState state = TextureTableState::Absent;
    std::shared_ptr<const TextureTable> table;  // Ready only
    std::string error;                    // Broken: what is wrong, naming cache/textures/derived.json
    std::uint64_t generation = 0;         // the read it came from: a remount at the root reads again under a new one
};
// The table of a project below a read-only mount with its sealed parts, read once per mounted tree and revision; a writable project has none (Absent).
// Broken is said once through core::emit as an Error; every texture the manifest lacks makes it Broken, until a manifest handed in has that row.
[[nodiscard]] TextureTableView project_texture_table(std::string_view project_root, const Manifest& manifest);
// The reads of tables from disk in this process (tests count them).
[[nodiscard]] std::uint64_t texture_table_reads() noexcept;

// True when a built client shipped no source for the texture at `asset_path` (below assets/): `message` says why and how to keep it.
// A Broken table answers true for a path whose source is absent, with the table's error.
[[nodiscard]] bool texture_source_stripped(std::string_view project_root, const Manifest& manifest, std::string_view asset_path, std::string& message);

}  // namespace jage::assets
