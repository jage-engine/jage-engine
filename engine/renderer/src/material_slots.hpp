#pragma once
// The texture slots of the built-in shaders and the values of the skies, one table each: the binder, the texture plans, the inspector,
// the check of a file's names and the generated reference read them. source: own, manual 15 "Texture slots"
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "jage/assets/texture.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/gpu.hpp"

namespace jage::renderer {

// How a slot is written: "_BaseMap"; "_Splat0", "_Splat1"; "_Control", "_Control1"
enum class SlotCount : std::uint8_t { One, PerLayer, PerGroup };
// When a material of the slot's family has it
enum class SlotUse : std::uint8_t { Always, MetallicWorkflow, SpecularWorkflow, ClearCoat, Skin, OpaqueLit, SixWay };
// What stands in for a texture that is named and did not load
enum class SlotStandIn : std::uint8_t { None, White, MidGrey, FlatNormal };

struct MaterialTextureSlot {
    std::string_view name;
    MaterialFamily family = MaterialFamily::Surface;
    std::array<std::string_view, 8> shaders{};  // whose picture shows it; the other shaders of the family bind it all the same
    std::string_view holds, channels, without;  // the reference's columns
    bool srgb = false;                          // the colour space of a texture whose import settings state none
    assets::TextureRole role = assets::TextureRole::Color;  // Normal, Height, Mask: what the slot makes of any import; Color leaves the import's role
    bool one_channel = false;                   // its shader reads one channel, so the upload may hold that one alone
    SlotCount count = SlotCount::One;
    SlotUse use = SlotUse::Always;
    SlotStandIn stand_in = SlotStandIn::None;
    std::uint32_t GpuMaterial::* map = nullptr;  // null: bound by code of its own (terrain arrays, skin, decals, skies)
    std::uint32_t GpuMaterial::* sampler = nullptr;
};

inline constexpr MaterialTextureSlot kMaterialTextureSlots[] = {
    // the Lit family
    {.name = "_BaseMap", .family = MaterialFamily::Surface, .shaders = {"Lit", "ComplexLit", "SimpleLit", "BakedLit", "Unlit", "Toon", "Flat", kSpriteShader},
     .holds = "base colour, times `_BaseColor`", .channels = "RGB colour; A opacity (alpha clip, transparency), or the smoothness when `_SmoothnessTextureChannel` is `albedo_alpha`",
     .without = "white, opaque", .srgb = true, .map = &GpuMaterial::base_map, .sampler = &GpuMaterial::sampler},
    {.name = "_BumpMap", .family = MaterialFamily::Surface, .shaders = {"Lit", "ComplexLit", "SimpleLit", "BakedLit", "Toon", kSpriteShader},
     .holds = "tangent space normal, scaled by `_BumpScale`", .channels = "RG the normal's x and y, 0.5 is zero, green points up; the shader rebuilds z",
     .without = "the mesh's own normal", .role = assets::TextureRole::Normal, .stand_in = SlotStandIn::FlatNormal, .map = &GpuMaterial::bump_map, .sampler = &GpuMaterial::bump_sampler},
    {.name = "_MetallicGlossMap", .family = MaterialFamily::Surface, .shaders = {"Lit", "ComplexLit", "Toon", "Flat"},
     .holds = "metallic and smoothness, with `_WorkflowMode` `metallic`", .channels = "R metallic, in place of `_Metallic`; A smoothness, times `_Smoothness`; B the height with `_HeightFromMask`; G is not read",
     .without = "`_Metallic` and `_Smoothness`", .use = SlotUse::MetallicWorkflow, .stand_in = SlotStandIn::White, .map = &GpuMaterial::metallic_gloss_map, .sampler = &GpuMaterial::metallic_gloss_sampler},
    {.name = "_SpecGlossMap", .family = MaterialFamily::Surface, .shaders = {"Lit", "ComplexLit", "SimpleLit"},
     .holds = "specular colour and smoothness, with `_WorkflowMode` `specular` or in SimpleLit",
     .channels = "RGB specular colour, in place of `_SpecColor` (SimpleLit: times it); A smoothness, times `_Smoothness`",
     .without = "`_SpecColor` and `_Smoothness`", .use = SlotUse::SpecularWorkflow, .stand_in = SlotStandIn::White, .map = &GpuMaterial::metallic_gloss_map, .sampler = &GpuMaterial::metallic_gloss_sampler},
    {.name = "_EmissionMap", .family = MaterialFamily::Surface, .shaders = {"Lit", "ComplexLit", "SimpleLit", "BakedLit", "Unlit", "Toon", "Flat"},
     .holds = "emitted light, times `_EmissionColor`, which is black by default", .channels = "RGB colour; A is not read", .without = "white, so `_EmissionColor` alone",
     .srgb = true, .map = &GpuMaterial::emission_map, .sampler = &GpuMaterial::emission_sampler},
    {.name = "_OcclusionMap", .family = MaterialFamily::Surface, .shaders = {"Lit", "ComplexLit", "Toon", "Flat"},
     .holds = "ambient occlusion, by the share `_OcclusionStrength`", .channels = "G the light that arrives, 1 all of it; R, B and A are not read", .without = "1, nothing is occluded",
     .stand_in = SlotStandIn::White, .map = &GpuMaterial::occlusion_map, .sampler = &GpuMaterial::occlusion_sampler},
    {.name = "_ParallaxMap", .family = MaterialFamily::Surface, .shaders = {"Lit", "ComplexLit", "SimpleLit", "BakedLit", "Unlit", "Toon", "Flat"},
     .holds = "height for the parallax shift, scaled by `_Parallax`", .channels = "G the height, `_ParallaxSurface` of it on the mesh; a picture of one channel: that channel", .without = "no shift",
     .role = assets::TextureRole::Height, .one_channel = true, .stand_in = SlotStandIn::MidGrey, .map = &GpuMaterial::parallax_map, .sampler = &GpuMaterial::parallax_sampler},
    {.name = "_DetailMask", .family = MaterialFamily::Surface, .shaders = {"Lit", "ComplexLit", "SimpleLit", "BakedLit", "Unlit", "Toon", "Flat"},
     .holds = "where the detail maps show", .channels = "A the share of the detail; R, G and B are not read", .without = "1, everywhere",
     .map = &GpuMaterial::detail_mask, .sampler = &GpuMaterial::detail_mask_sampler},
    {.name = "_DetailAlbedoMap", .family = MaterialFamily::Surface, .shaders = {"Lit", "ComplexLit", "SimpleLit", "BakedLit", "Unlit", "Toon", "Flat"},
     .holds = "fine colour over the base map, tiled by `_DetailAlbedoMap_ST`, scaled by `_DetailAlbedoMapScale`", .channels = "RGB twice the factor on the base colour, 0.5 leaves it; A is not read",
     .without = "0.5, no change", .stand_in = SlotStandIn::MidGrey, .map = &GpuMaterial::detail_albedo_map, .sampler = &GpuMaterial::detail_albedo_sampler},
    {.name = "_DetailNormalMap", .family = MaterialFamily::Surface, .shaders = {"Lit", "ComplexLit", "SimpleLit", "BakedLit", "Toon"},
     .holds = "fine normal over the normal map, tiled by `_DetailAlbedoMap_ST`, scaled by `_DetailNormalMapScale`", .channels = "RG as `_BumpMap`", .without = "no change",
     .role = assets::TextureRole::Normal, .stand_in = SlotStandIn::FlatNormal, .map = &GpuMaterial::detail_normal_map, .sampler = &GpuMaterial::detail_normal_sampler},
    {.name = "_ClearCoatMap", .family = MaterialFamily::Surface, .shaders = {"ComplexLit"},
     .holds = "the clear coat, with `_ClearCoat` on", .channels = "R the coat's amount, times `_ClearCoatMask`; G its smoothness, times `_ClearCoatSmoothness`; B and A are not read",
     .without = "1, so `_ClearCoatMask` and `_ClearCoatSmoothness` alone", .use = SlotUse::ClearCoat, .map = &GpuMaterial::clear_coat_map, .sampler = &GpuMaterial::clear_coat_sampler},
    {.name = "_ThicknessMap", .family = MaterialFamily::Surface, .shaders = {"Lit", "ComplexLit"},
     .holds = "thickness for the light that shines through, with `skin` on; it comes before the property `thickness_map`", .channels = "R the thickness; G, B and A are not read",
     .without = "1, the thickest the diffusion profile maps", .role = assets::TextureRole::Mask, .one_channel = true, .use = SlotUse::Skin},
    {.name = "_PuddleMap", .family = MaterialFamily::Surface, .shaders = {"Lit", "ComplexLit", "SimpleLit", "Toon", "Flat"},
     .holds = "where rain stands in puddles, on opaque materials", .channels = "R how low the spot lies: 1 fills first, 0 last; G, B and A are not read", .without = "puddles by the engine's own pattern in the world",
     .role = assets::TextureRole::Mask, .one_channel = true, .use = SlotUse::OpaqueLit, .map = &GpuMaterial::holes_map, .sampler = &GpuMaterial::holes_sampler},
    // the particle shaders
    {.name = "_BaseMap", .family = MaterialFamily::Particles, .shaders = {"ParticlesLit", "ParticlesSimpleLit", "ParticlesUnlit"},
     .holds = "base colour, times `_BaseColor` and mixed with the particle's colour by `_ColorMode`", .channels = "RGB colour; A opacity", .without = "white, opaque",
     .srgb = true, .map = &GpuMaterial::base_map, .sampler = &GpuMaterial::sampler},
    {.name = "_BumpMap", .family = MaterialFamily::Particles, .shaders = {"ParticlesLit", "ParticlesSimpleLit", "ParticlesUnlit"},
     .holds = "tangent space normal; it also bends what lies behind when `_DistortionEnabled` is on, the only use ParticlesUnlit has for it", .channels = "RG the normal's x and y, 0.5 is zero, green points up",
     .without = "the particle's own normal", .role = assets::TextureRole::Normal, .map = &GpuMaterial::bump_map, .sampler = &GpuMaterial::bump_sampler},
    {.name = "_MetallicGlossMap", .family = MaterialFamily::Particles, .shaders = {"ParticlesLit"},
     .holds = "metallic and smoothness", .channels = "R metallic, in place of `_Metallic`; A smoothness, times `_Smoothness`; G and B are not read", .without = "`_Metallic` and `_Smoothness`",
     .use = SlotUse::MetallicWorkflow, .map = &GpuMaterial::metallic_gloss_map, .sampler = &GpuMaterial::metallic_gloss_sampler},
    {.name = "_SpecGlossMap", .family = MaterialFamily::Particles, .shaders = {"ParticlesSimpleLit"},
     .holds = "specular colour and smoothness", .channels = "RGB specular colour and A smoothness, in place of `_SpecColor`", .without = "`_SpecColor` and `_Smoothness`",
     .use = SlotUse::SpecularWorkflow, .map = &GpuMaterial::metallic_gloss_map, .sampler = &GpuMaterial::metallic_gloss_sampler},
    {.name = "_EmissionMap", .family = MaterialFamily::Particles, .shaders = {"ParticlesLit", "ParticlesSimpleLit", "ParticlesUnlit"},
     .holds = "emitted light, times `_EmissionColor`, which is black by default", .channels = "RGB colour; A is not read", .without = "white, so `_EmissionColor` alone",
     .srgb = true, .map = &GpuMaterial::emission_map, .sampler = &GpuMaterial::emission_sampler},
    {.name = "_PositiveLightmap", .family = MaterialFamily::Particles, .shaders = {"ParticlesLit"},
     .holds = "smoke lit from three sides, with `_SixWay` on", .channels = "R light from the right, G from above, B from the front; A opacity when there is no `_BaseMap`", .without = "1, fully lit",
     .use = SlotUse::SixWay, .map = &GpuMaterial::detail_albedo_map, .sampler = &GpuMaterial::detail_albedo_sampler},
    {.name = "_NegativeLightmap", .family = MaterialFamily::Particles, .shaders = {"ParticlesLit"},
     .holds = "smoke lit from the other three sides, with `_SixWay` on", .channels = "R light from the left, G from below, B from behind; A is not read", .without = "1, fully lit",
     .use = SlotUse::SixWay, .map = &GpuMaterial::detail_normal_map, .sampler = &GpuMaterial::detail_normal_sampler},
    // the terrain
    {.name = "_Splat", .family = MaterialFamily::Terrain, .shaders = {"TerrainLit"},
     .holds = "a layer's base colour, times its `m_DiffuseRemapMax`", .channels = "RGB colour; A smoothness by the layer's `m_SmoothnessSource`, or its opacity as density", .without = "mid grey, opaque",
     .srgb = true, .count = SlotCount::PerLayer},
    {.name = "_Normal", .family = MaterialFamily::Terrain, .shaders = {"TerrainLit"},
     .holds = "a layer's tangent space normal, scaled by its `m_NormalScale`", .channels = "RG the normal's x and y, 0.5 is zero, green points up", .without = "flat",
     .role = assets::TextureRole::Normal, .count = SlotCount::PerLayer},
    {.name = "_Mask", .family = MaterialFamily::Terrain, .shaders = {"TerrainLit"},
     .holds = "a layer's mask, mapped by its `m_MaskMapRemapMin` and `m_MaskMapRemapMax`", .channels = "R metallic, G occlusion, B height for `_EnableHeightBlend`, A smoothness",
     .without = "the layer's `m_Metallic` and `m_Smoothness`", .role = assets::TextureRole::Mask, .count = SlotCount::PerLayer},
    {.name = "_Control", .family = MaterialFamily::Terrain, .shaders = {"TerrainLit"},
     .holds = "the weights of four layers: `_Control` for layers 0 to 3, `_Control1` for 4 to 7, and so on", .channels = "R, G, B and A the weight of one layer each",
     .without = "layer 0 everywhere", .role = assets::TextureRole::Mask, .count = SlotCount::PerGroup},
    {.name = "_TerrainHolesTexture", .family = MaterialFamily::Terrain, .shaders = {"TerrainLit"},
     .holds = "holes in the ground", .channels = "R 0 a hole, 1 ground; a picture of one channel is enough", .without = "no holes", .role = assets::TextureRole::Height, .one_channel = true},
    {.name = "_PuddleMap", .family = MaterialFamily::Terrain, .shaders = {"TerrainLit"},
     .holds = "where rain stands in puddles", .channels = "R how low the spot lies: 1 fills first, 0 last; G, B and A are not read", .without = "puddles by the engine's own pattern in the world",
     .role = assets::TextureRole::Mask, .one_channel = true, .map = &GpuMaterial::detail_mask, .sampler = &GpuMaterial::detail_mask_sampler},
    // the decal
    {.name = "Base_Map", .family = MaterialFamily::Decal, .shaders = {"Decal"}, .holds = "the decal's colour, times `_BaseColor`", .channels = "RGB colour; A the decal's opacity", .without = "white, opaque", .srgb = true},
    {.name = "Normal_Map", .family = MaterialFamily::Decal, .shaders = {"Decal"}, .holds = "the decal's normal, with `affectsNormal` on, scaled by `_NormalScale`",
     .channels = "RGB the normal's x, y and z, 0.5 is zero, green points up", .without = "the decal's own plane", .role = assets::TextureRole::Normal},
    {.name = "Mask_Map", .family = MaterialFamily::Decal, .shaders = {"Decal"}, .holds = "metallic, occlusion and smoothness, with `affectsMAOS` on",
     .channels = "R metallic, times `_Metallic`; G occlusion, times `_AmbientOcclusion`; A smoothness, times `_Smoothness`; B is not read", .without = "1, so the three properties alone"},
    {.name = "Emission_Map", .family = MaterialFamily::Decal, .shaders = {"Decal"}, .holds = "emitted light, with `affectsEmission` on, times `_EmissionColor`", .channels = "RGB colour; A is not read",
     .without = "white, so `_EmissionColor` alone", .srgb = true},
    // the skies
    {.name = "_SkyView", .family = MaterialFamily::Skybox, .shaders = {kPhysicalSky}, .holds = "the sky's table; the weather sets it, a file leaves it out", .channels = "RGB radiance", .without = "the renderer builds the table from the values above"},
    {.name = "_MilkyWay", .family = MaterialFamily::Skybox, .shaders = {kPhysicalSky}, .holds = "the band of the Milky Way; the weather sets it, a file leaves it out", .channels = "RGB radiance", .without = "no band"},
    {.name = "_CloudMap", .family = MaterialFamily::Skybox, .shaders = {kPhysicalSky}, .holds = "the clouds seen from above; the weather sets it, a file leaves it out",
     .channels = "R the way to the nearest cloud's outline, G the cloud type, B the cloud's radius, A its height over that radius", .without = "the clouds by a noise of their own"},
    {.name = "_CloudTile", .family = MaterialFamily::Skybox, .shaders = {kPhysicalSky}, .holds = "the relief of the layer clouds, tiled; the weather sets it, a file leaves it out",
     .channels = "R the lumps, G and B their slopes over x and z, A the small bumps", .without = "clouds without relief"},
    {.name = "_MoonFace", .family = MaterialFamily::Skybox, .shaders = {kPhysicalSky}, .holds = "the moon's face across its disc, north up; the weather sets it, a file leaves it out",
     .channels = "RGB the brightness, white the brightest point; A is not read", .without = "the built-in maria", .srgb = true},
    {.name = "_CloudGround", .family = MaterialFamily::Skybox, .shaders = {kPhysicalSky}, .holds = "the land under the clouds and the clouds that stand at its summits; the weather sets it, a file leaves it out",
     .channels = "R the lift of the wind, G the valley's height, B the relief, A the ground's place in it; the right half as `_CloudMap`", .without = "clouds that know no land"},
    {.name = "cube", .family = MaterialFamily::Skybox, .shaders = {kCubeSky}, .holds = "the sky as a cube texture", .channels = "RGB radiance, times `tint` and `exposure`; A is not read", .without = "black", .srgb = true},
    {.name = "panorama", .family = MaterialFamily::Skybox, .shaders = {kPanoramaSky}, .holds = "the sky as one picture, laid out as `layout` says", .channels = "RGB radiance, times `tint` and `exposure`; A is not read", .without = "black", .srgb = true},
    {.name = "pos_x", .family = MaterialFamily::Skybox, .shaders = {kFaceSky}, .holds = "the face towards +x", .channels = "RGB radiance, times `tint` and `exposure`; A is not read", .without = "black", .srgb = true},
    {.name = "neg_x", .family = MaterialFamily::Skybox, .shaders = {kFaceSky}, .holds = "the face towards -x", .channels = "as `pos_x`", .without = "black", .srgb = true},
    {.name = "pos_y", .family = MaterialFamily::Skybox, .shaders = {kFaceSky}, .holds = "the face towards +y, the top", .channels = "as `pos_x`", .without = "black", .srgb = true},
    {.name = "neg_y", .family = MaterialFamily::Skybox, .shaders = {kFaceSky}, .holds = "the face towards -y, the bottom", .channels = "as `pos_x`", .without = "black", .srgb = true},
    {.name = "pos_z", .family = MaterialFamily::Skybox, .shaders = {kFaceSky}, .holds = "the face towards +z", .channels = "as `pos_x`", .without = "black", .srgb = true},
    {.name = "neg_z", .family = MaterialFamily::Skybox, .shaders = {kFaceSky}, .holds = "the face towards -z", .channels = "as `pos_x`", .without = "black", .srgb = true},
};

[[nodiscard]] constexpr const MaterialTextureSlot* slot_row(MaterialFamily family, std::string_view name) noexcept {
    for (const MaterialTextureSlot& s : kMaterialTextureSlots) if (s.family == family && s.name == name) return &s;
    return nullptr;
}
// The slot code names: a name without a row in the table does not compile, so what is read is what the reference lists.
[[nodiscard]] consteval const MaterialTextureSlot& texture_slot(std::string_view name, MaterialFamily family = MaterialFamily::Surface) { return *slot_row(family, name); }

// The slot a file's key names, its layer number included ("_Splat3", "_Control1"); null for a key that names none of the family.
[[nodiscard]] const MaterialTextureSlot* find_texture_slot(MaterialFamily family, std::string_view key) noexcept;
[[nodiscard]] const MaterialTextureSlot* find_texture_slot(std::string_view key) noexcept;  // the mesh, particle and terrain families
// The key of layer or group `index`: "_Splat2"; "_Control", "_Control1".
[[nodiscard]] std::string slot_key(const MaterialTextureSlot& slot, std::size_t index);
[[nodiscard]] bool slot_shows_in(const MaterialTextureSlot& slot, std::string_view shader) noexcept;
// Whether this material has the slot; `flags` are its record's.
[[nodiscard]] bool slot_in_use(const MaterialTextureSlot& slot, const MaterialAsset& asset, std::uint32_t flags) noexcept;

// A value of a sky material, which has no schema type.
struct SkyValue {
    std::string_view name;
    std::array<std::string_view, 3> shaders{};
    bool color = false;
    std::array<float, 4> fallback{};  // a number: the first
    std::string_view doc;
};
inline constexpr SkyValue kSkyValues[] = {
    {"tint", {}, true, {1, 1, 1, 1}, "times the sky's radiance"},
    {"exposure", {}, false, {1}, "times the sky's radiance, linear"},
    {"turbidity", {kPhysicalSky}, false, {1}, "haze: the factor on the air's aerosol, 0 to 10"},
    {"rayleigh", {kPhysicalSky}, false, {1}, "the blue of the sky: the factor on the air's molecules, 0 to 10"},
    {"ozone", {kPhysicalSky}, false, {1}, "the factor on the ozone layer, 0 to 10"},
    {"ground_albedo", {kPhysicalSky}, true, {0.3f, 0.3f, 0.3f, 1}, "the colour of the ground below the horizon"},
    {"sun_diameter", {kPhysicalSky}, false, {0.53f}, "the sun's width in degrees, 0 to 20"},
    {"sun_disc", {kPhysicalSky}, false, {1}, "1 draws the sun, 0 leaves it out"},
    {"rotation", {kCubeSky, kFaceSky, kPanoramaSky}, false, {0}, "degrees the picture turns about +y, -z towards +x"},
    {"layout", {kPanoramaSky}, false, {0}, "0 latitude and longitude, 1 six frames in one picture"},
    {"span", {kPanoramaSky}, false, {360}, "degrees the picture covers, 360 or 180"},
    {"mirror_back", {kPanoramaSky}, false, {0}, "with a span of 180: 1 mirrors the front half behind, 0 leaves black"},
    {"stereo", {kPanoramaSky}, false, {0}, "0 one picture, 1 two side by side, 2 two over and under; the left eye's shows"},
};
[[nodiscard]] const SkyValue* find_sky_value(std::string_view name) noexcept;
[[nodiscard]] bool sky_value_in(const SkyValue& value, std::string_view shader) noexcept;  // no shaders in the row: every sky

// Shader property names scripts may use for a field of the material types.
struct PropertyAlias { std::string_view alias, field; };
inline constexpr PropertyAlias kPropertyAliases[] = {
    {"_StencilRef", "stencil_ref"}, {"_Stencil", "stencil_ref"}, {"_StencilReadMask", "stencil_read_mask"}, {"_StencilWriteMask", "stencil_write_mask"},
    {"_StencilComp", "stencil_compare"}, {"_StencilPass", "stencil_pass"}, {"_StencilOp", "stencil_pass"}, {"_StencilFail", "stencil_fail"}, {"_StencilZFail", "stencil_depth_fail"},
    {"_Skin", "skin"}, {"_DiffusionProfile", "diffusion_profile"}, {"_ThicknessMap", "thickness_map"}, {"_SkinLobeSharp", "skin_lobe_sharp"}, {"_SkinLobeBroad", "skin_lobe_broad"},
    {"_SkinLobeMix", "skin_lobe_mix"},
};
[[nodiscard]] std::string_view property_field(std::string_view name) noexcept;  // the field an alias stands for, any other name as it is

// The types of the material property blocks as declared here, the family's first: read without the registry and its lock.
[[nodiscard]] const schema::Type* material_property_type(MaterialFamily family) noexcept;  // null for the skies
[[nodiscard]] const schema::Type* material_property_type(std::uint64_t hash) noexcept;     // a struct inside a block

}  // namespace jage::renderer
