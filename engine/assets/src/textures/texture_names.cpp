// The table of map names and the match of a file name against it. source: own, manual 10 "Names of maps"
#include "jage/assets/texture_names.hpp"

#include "jage/assets/texture_set.hpp"

namespace jage::assets {
namespace {
using enum TextureMap;
using Role = TextureRole;

constexpr TextureName kNames[] = {
    {"_basecolor", Color, Role::Color},
    {"_base_color", Color, Role::Color},
    {"_base", Color, Role::Color},
    {"_albedo", Color, Role::Color},
    {"_albedotransparency", Color, Role::Color},
    {"_diffuse", Color, Role::Color},
    {"_color", Color, Role::Color},
    {"_n", Normal, Role::Normal},
    {"_nrm", Normal, Role::Normal},
    {"_normal", Normal, Role::Normal},
    {"_nor", Normal, Role::Normal},
    {"_norm", Normal, Role::Normal},
    {"_normal_opengl", Normal, Role::Normal, kNoChannels, NormalGreen::Up, true},
    {"_normal_directx", Normal, Role::Normal, kNoChannels, NormalGreen::Down, true},
    {"_r", Roughness, Role::Roughness},
    {"_rough", Roughness, Role::Roughness},
    {"_roughness", Roughness, Role::Roughness},
    {"_smoothness", Smoothness, Role::Mask, kNoChannels, NormalGreen::Unknown, true},
    {"_glossiness", Smoothness, Role::Mask, kNoChannels, NormalGreen::Unknown, true},
    {"_m", Metallic, Role::Metallic},
    {"_metal", Metallic, Role::Metallic},
    {"_metallic", Metallic, Role::Metallic},
    {"_metalness", Metallic, Role::Metallic},
    {"_ao", Occlusion, Role::Mask},
    {"_mixed_ao", Occlusion, Role::Mask},
    {"_occlusion", Occlusion, Role::Mask},
    {"_ambientocclusion", Occlusion, Role::Mask, kNoChannels, NormalGreen::Unknown, true},
    {"_ambient_occlusion", Occlusion, Role::Mask},
    {"_h", Height, Role::Height},
    {"_height", Height, Role::Height},
    {"_disp", Height, Role::Height},
    {"_displacement", Height, Role::Height},
    {"_e", Emissive, Role::Emissive},
    {"_emissive", Emissive, Role::Emissive},
    {"_emission", Emissive, Role::Emissive},
    {"_glow", Emissive, Role::Emissive},
    // alone it may be a colour picture with transparency: only among other maps of its name is it the opacity map
    {"_opacity", Opacity, Role::Color},
    {"_alpha", Opacity, Role::Color},
    {"_mask", Packed, Role::Mask, kMaskChannels},
    {"_orm", Packed, Role::Mask, {Occlusion, Roughness, Metallic, None}},
    {"_occlusionroughnessmetallic", Packed, Role::Mask, {Occlusion, Roughness, Metallic, None}, NormalGreen::Unknown, true},
    {"_mra", Packed, Role::Mask, {Metallic, Roughness, Occlusion, None}},
    {"_metallicsmoothness", Packed, Role::Mask, {Metallic, None, None, Smoothness}, NormalGreen::Unknown, true},
    {"_data", Extra, Role::Data},
    {"_lut", Extra, Role::Data},
    {"_flow", Extra, Role::Data},
};
constexpr std::string_view kMapNames[] = {"color", "normal", "metallic", "roughness", "smoothness", "occlusion", "height", "emissive", "opacity", "packed", "extra", "none"};
static_assert(std::size(kMapNames) == static_cast<std::size_t>(None) + 1);

constexpr char lower(char c) noexcept { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c); }
bool ends_as(std::string_view text, std::string_view ending, bool& respelled) noexcept {
    respelled = false;
    if (text.size() < ending.size()) return false;
    const std::string_view tail = text.substr(text.size() - ending.size());
    for (std::size_t i = 0; i < ending.size(); ++i) {
        const char c = lower(tail[i]);
        if (c == ending[i]) continue;
        if (i == 0 || ending[i] != '_' || (c != ' ' && c != '-')) return false;
        respelled = true;
    }
    return true;
}
// Takes ".1001" or "_1001" off the end.
std::uint32_t take_tile(std::string_view& text) noexcept {
    if (text.size() < 5) return 0;
    const std::string_view tail = text.substr(text.size() - 5);
    if ((tail[0] != '.' && tail[0] != '_') || tail[1] != '1') return 0;
    std::uint32_t tile = 0;
    for (const char c : tail.substr(1)) {
        if (c < '0' || c > '9') return 0;
        tile = tile * 10 + static_cast<std::uint32_t>(c - '0');
    }
    if (tile < 1001) return 0;
    text.remove_suffix(5);
    return tile;
}
}  // namespace

std::string_view texture_map_name(TextureMap map) noexcept { return static_cast<std::size_t>(map) < std::size(kMapNames) ? kMapNames[static_cast<std::size_t>(map)] : "none"; }
bool parse_texture_map(std::string_view name, TextureMap& out) noexcept {
    for (std::size_t i = 0; i < std::size(kMapNames); ++i) if (kMapNames[i] == name) { out = static_cast<TextureMap>(i); return true; }
    return false;
}
std::span<const TextureName> texture_names() noexcept { return kNames; }

TextureNameMatch match_texture_name(std::string_view path) noexcept {
    TextureNameMatch m;
    if (const std::size_t slash = path.find_last_of('/'); slash != std::string_view::npos) path.remove_prefix(slash + 1);
    if (const std::size_t dot = path.find_last_of('.'); dot != std::string_view::npos) path = path.substr(0, dot);
    m.stem = path;
    m.tile = take_tile(m.stem);
    m.tile_last = m.tile != 0;
    for (const TextureName& n : kNames) {
        bool respelled = false;
        if (!ends_as(m.stem, n.ending, respelled) || (m.name != nullptr && n.ending.size() <= m.name->ending.size())) continue;
        m.name = &n;
        m.respelled = respelled;
    }
    if (m.name == nullptr) return m;
    m.stem.remove_suffix(m.name->ending.size());
    if (m.tile == 0) m.tile = take_tile(m.stem);  // crate_1001_Normal.png
    return m;
}

bool texture_name_was_color(std::string_view path) noexcept {
    const TextureNameMatch m = match_texture_name(path);
    return m.name != nullptr && m.name->role != TextureRole::Color && (m.name->was_color || m.tile_last || m.respelled);
}

TextureRole detect_role(std::string_view filename) noexcept {
    if (is_texture_set_path(filename)) return TextureRole::Mask;
    const TextureNameMatch m = match_texture_name(filename);
    return m.name != nullptr ? m.name->role : TextureRole::Color;
}

}  // namespace jage::assets
