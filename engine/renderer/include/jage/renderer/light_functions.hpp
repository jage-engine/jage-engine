// What shapes a local light beyond its cone (manual 15, "Light cookies", "IES profiles"): a spot light's cookie, a local light's IES profile.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/light_profile.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {

// A cookie's longest side in texels: a larger image is scaled down to it.
inline constexpr std::uint32_t kLightCookieMaxSide = 2048;
// The light table's records: lights, sprite lights and the second records of lights with a cookie or a profile share them (common.slang).
inline constexpr std::uint32_t kLightTableRecords = 1024;
// What a light's kind word carries its second record's index in: kind + index / kLightFunctionSteps.
inline constexpr float kLightFunctionSteps = 4096.0f;

// The texture arrays the shaders read cookies and profiles from, a layer per texture in use: most bytes and most layers of each.
inline constexpr std::uint64_t kLightArrayBytes = 64ull << 20;
inline constexpr std::uint32_t kLightArrayLayers = 256;
struct LightArrayShape { std::uint32_t width = 0, height = 0, levels = 1, layers = 0; };
// The array for `count` cookies whose longest side is `longest`: a power of two that covers it, halved until the array fits its bytes.
[[nodiscard]] LightArrayShape light_cookie_shape(std::uint32_t longest, std::uint32_t count) noexcept;
// The array for `count` profiles, with the columns of one that changes around the aim where one does.
[[nodiscard]] LightArrayShape light_profile_shape(std::uint32_t columns, std::uint32_t count) noexcept;
// The first level a cookie fills in an array of `side`: a smaller one keeps its own texels and leaves the levels above empty.
[[nodiscard]] std::uint32_t light_layer_first_level(std::uint32_t side, std::uint32_t longest) noexcept;
// How a level of a layer is drawn: the source's smallest level that covers it and the reads a texel takes; exact: texel for texel.
struct LightLevelRead { std::uint32_t level = 0, across = 1, down = 1; bool exact = false; };
[[nodiscard]] LightLevelRead light_level_read(std::uint32_t source_width, std::uint32_t source_height, std::uint32_t source_levels, std::uint32_t width, std::uint32_t height) noexcept;

// False on a device that binds textures by slot (OpenGL ES, WebGPU) and under the low shader profile: no cookie and no profile is read, a light keeps its plain cone.
[[nodiscard]] bool light_functions_capable(const rhi::Device& device) noexcept;
// True where a document's JSON holds a lamp with a cookie (spot) or an IES profile (point, spot), as a component or as a prefab instance's override.
[[nodiscard]] bool has_shaped_lamps(const core::json::Value& document);
[[nodiscard]] bool has_shaped_lamps(const scene::Document& document);
// What a build and the editor say of `documents` with such lamps where `targets` draw them plain.
[[nodiscard]] std::string plain_lamps_text(std::span<const std::string> documents, std::string_view targets);
// The index of a light's second record from its kind word, 0 for a light without one.
[[nodiscard]] std::uint32_t light_function_record(float kind_word) noexcept;

// A cookie's mip chain from its image file, linear RGBA8; any thread. False names the reason in `error`.
[[nodiscard]] bool decode_light_cookie(std::span<const std::uint8_t> file, std::vector<assets::Image>& mips, std::string& error);
// The texture store's key of the cookie at a project path.
[[nodiscard]] std::string light_cookie_key(std::string_view path);
// Uploads the chain under the cookie's key unless it is held, and binds the asset id to it for `owner`.
bool bind_light_cookie(Renderer& renderer, std::uint64_t asset_id, std::string_view path, std::span<const assets::Image> mips, Renderer::AssetOwner owner);

// The texture store's key of the IES profile at a project path.
[[nodiscard]] std::string light_profile_key(std::string_view path);
// The profile's table as bind_light_profile uploads it.
[[nodiscard]] assets::Image light_profile_table(const assets::LightProfile& profile);
// Uploads the profile's table under its key unless it is held, and binds the asset id to it for `owner`.
bool bind_light_profile(Renderer& renderer, std::uint64_t asset_id, std::string_view path, const assets::LightProfile& profile, Renderer::AssetOwner owner);
// Reads and binds the IES file at `file` for the asset id; any thread may parse, this binds. False names file and line in `error`.
bool load_light_profile(Renderer& renderer, std::uint64_t asset_id, std::string_view path, std::span<const std::uint8_t> file, Renderer::AssetOwner owner, std::string& error);

}  // namespace jage::renderer
