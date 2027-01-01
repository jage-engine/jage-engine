#pragma once
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"

// Property blocks of the material shaders (manual chapter 15, "Material shader library"); names and numbers are the material file's.
namespace jage::renderer {

inline constexpr float kDefaultSmoothness = 0.15f;
inline constexpr float kLegacyDefaultSmoothness = 0.5f;
inline constexpr std::int64_t kMatteDefaultMaterialVersion = 3;
[[nodiscard]] constexpr float material_default_smoothness(std::int64_t version) noexcept {
    return version < kMatteDefaultMaterialVersion ? kLegacyDefaultSmoothness : kDefaultSmoothness;
}

enum class SurfaceType : std::uint8_t { Opaque = 0, Transparent = 1 };                      // _Surface
enum class BlendMode : std::uint8_t { Alpha = 0, Premultiply = 1, Additive = 2, Multiply = 3 };  // _Blend
enum class RenderFace : std::uint8_t { Both = 0, Back = 1, Front = 2 };                     // _Cull: the faces that show
enum class WorkflowMode : std::uint8_t { Specular = 0, Metallic = 1 };                       // _WorkflowMode
enum class SmoothnessChannel : std::uint8_t { SpecularMetallicAlpha = 0, AlbedoAlpha = 1 };  // _SmoothnessTextureChannel, Particles Simple Lit _SmoothnessSource
enum class ParticleColorMode : std::uint8_t { Multiply = 0, Additive = 1, Subtractive = 2, Overlay = 3, Color = 4, Difference = 5 };  // _ColorMode
enum class TerrainSmoothnessSource : std::uint8_t { ConstantTimesDiffuseAlpha = 0, DiffuseAlpha = 1, Constant = 2 };  // m_SmoothnessSource
enum class StencilCompare : std::uint8_t { Disabled = 0, Never = 1, Less = 2, Equal = 3, LessEqual = 4, Greater = 5, NotEqual = 6, GreaterEqual = 7, Always = 8 };
enum class StencilOp : std::uint8_t { Keep = 0, Zero = 1, Replace = 2, IncClamp = 3, DecClamp = 4, Invert = 5, IncWrap = 6, DecWrap = 7 };
// Stochastic sampling's cell rotation (manual 15, "Stochastic sampling"): any angle, quarter turns only (tiles, paving), none (bricks, baked light)
enum class StochasticRotation : std::uint8_t { Free = 0, Quarter = 1, None = 2 };
// The switch and parameters of stochastic sampling, the same on Lit, Lit/GroundSplat, Terrain Lit and the world terrain.
struct StochasticSettings {
    bool enabled = false;
    StochasticRotation rotation = StochasticRotation::Free;
    float band = 0.15f;    // the blend band's width in cell units (0 to 1)
    float jitter = 0.85f;  // the feature point's spread inside its cell (0 a regular grid, at most 0.85)
    float scale = 1;       // texture repeats one cell spans (1/16 to 15.9375)
    bool operator==(const StochasticSettings&) const = default;
};

// Lit, Complex Lit, Simple Lit, Baked Lit, Unlit, Toon and Flat; a shader ignores fields it does not have.
struct SurfaceMaterialProperties {
    schema::Color base_color{1, 1, 1, 1};
    schema::Color emission_color{0, 0, 0, 1};
    schema::Color spec_color{0.2f, 0.2f, 0.2f, 1};
    float metallic = 0;
    float smoothness = kDefaultSmoothness;
    float occlusion_strength = 1;
    float bump_scale = 1;
    float cutoff = 0.5f;
    bool alpha_clip = false;
    bool alpha_to_mask = false;
    WorkflowMode workflow = WorkflowMode::Metallic;
    SurfaceType surface = SurfaceType::Opaque;
    BlendMode blend = BlendMode::Alpha;
    bool preserve_specular = true;
    RenderFace cull = RenderFace::Front;
    schema::Vec4 base_map_st{1, 1, 0, 0};
    SmoothnessChannel smoothness_channel = SmoothnessChannel::SpecularMetallicAlpha;
    bool specular_highlights = true;
    bool environment_reflections = true;
    bool receive_shadows = true;
    float parallax = 0.005f;
    float parallax_bias = 1;  // manual 15, "Parallax bias": 1 keeps Welsh's limit at every angle
    float parallax_surface = 0.5f;  // the height that lies on the mesh (manual 15, "The height that lies on the mesh")
    float parallax_ratio = 1;       // the width of the texture's tile divided by its height
    bool height_from_mask = false;  // the height is the blue of _MetallicGlossMap, _ParallaxMap is not read
    float detail_albedo_scale = 1;
    float detail_normal_scale = 1;
    schema::Vec4 detail_albedo_map_st{1, 1, 0, 0};
    bool clear_coat = false;
    float clear_coat_mask = 0;
    float clear_coat_smoothness = 0;
    float toon_steps = 0;
    float outline_width = 0;
    bool vertex_tint = false;       // a palette material: the vertex colour tints the albedo by its alpha
    bool user_value_fade = false;   // the renderer's user value dissolves it (bit 31 fading, bits 0..7 shown)
    bool depth_normals = true;      // false: it stays out of the depth-normals prepass and draws forward only
    bool waterline_shadow = false;  // below the water plane y 0 the main light's shadow falls where the view ray crosses it
    bool ground_splat = false;      // Lit/GroundSplat: the ground painted from four global layers by the splat weights (TEXCOORD3)
    bool world_grade = false;       // WorldContrast's darker, desaturated grade by rendering layer (globals _HcGroundGrade, _HcTrackGrade)
    bool flip_back_normals = true;  // a double-sided back face shades with the flipped normal; false keeps the front normal
    bool alpha_gradient = false;    // alpha times clamp(lerp(alpha_at_v0, alpha_at_v1, v) * alpha_gradient_scale, 0, 1), v of uv channel 0
    float alpha_at_v0 = 1;
    float alpha_at_v1 = 1;
    float alpha_gradient_scale = 1;
    float wind_sway = 0;         // metres the top sways in a strong wind (manual 15, "Wind sway"); 0 still
    float wind_frequency = 0.4f;  // the sway's cycles per second
    float wind_height = 1;        // object units above the pivot where the sway is whole
    StochasticSettings stochastic;  // the maps read through Voronoi cells against visible tiling (manual 15, "Stochastic sampling")
    StencilCompare stencil_compare = StencilCompare::Disabled;
    std::uint8_t stencil_ref = 0;
    std::uint8_t stencil_read_mask = 255;
    std::uint8_t stencil_write_mask = 255;
    StencilOp stencil_pass = StencilOp::Keep;
    StencilOp stencil_fail = StencilOp::Keep;
    StencilOp stencil_depth_fail = StencilOp::Keep;
    bool skin = false;
    schema::StringId diffusion_profile{};
    schema::StringId thickness_map{};
    float skin_lobe_sharp = 0.75f;
    float skin_lobe_broad = 1.25f;
    float skin_lobe_mix = 0.15f;
};

// Particles Lit, Particles Simple Lit and Particles Unlit.
struct ParticleMaterialProperties {
    schema::Color base_color{1, 1, 1, 1};
    schema::Color emission_color{0, 0, 0, 1};
    schema::Color spec_color{1, 1, 1, 1};
    float metallic = 0;
    float smoothness = kDefaultSmoothness;
    float bump_scale = 1;
    float cutoff = 0.5f;
    bool alpha_clip = false;
    SurfaceType surface = SurfaceType::Opaque;
    BlendMode blend = BlendMode::Alpha;
    bool preserve_specular = true;
    RenderFace cull = RenderFace::Front;
    bool receive_shadows = true;
    SmoothnessChannel smoothness_source = SmoothnessChannel::SpecularMetallicAlpha;
    bool specular_highlights = false;
    ParticleColorMode color_mode = ParticleColorMode::Multiply;
    bool flipbook_blending = false;
    bool soft_particles = false;
    float soft_particles_near = 0;
    float soft_particles_far = 1;
    bool camera_fading = false;
    float camera_near = 1;
    float camera_far = 2;
    bool distortion = false;
    float distortion_strength = 1;
    float distortion_blend = 0.5f;
    bool six_way = false;
    float six_way_absorption = 0;
    float six_way_ambient = 1;
};

// One terrain layer; the m_ names are the layer file's.
struct TerrainLayerProperties {
    schema::Vec2 tile_size{15, 15};
    schema::Vec2 tile_offset{0, 0};
    schema::Color specular{0, 0, 0, 0};
    float metallic = 0;
    float smoothness = 0;
    float normal_scale = 1;
    schema::Vec4 diffuse_remap_min{0, 0, 0, 0};
    schema::Vec4 diffuse_remap_max{1, 1, 1, 1};
    schema::Vec4 mask_map_remap_min{0, 0, 0, 0};
    schema::Vec4 mask_map_remap_max{1, 1, 1, 1};
    TerrainSmoothnessSource smoothness_source = TerrainSmoothnessSource::Constant;
    // the layer whose sampler states this layer uses: -1 its own
    std::int32_t sampler_layer = -1;
    bool specular_off = false;
    bool stochastic = true;  // with the material's stochastic sampling on: this layer takes it (false: a layer that must not move)
};

// Terrain Lit with the terrain's own values (basemap, size) and its layers.
struct TerrainMaterialProperties {
    bool enable_height_blend = false;
    float height_transition = 0;
    bool instanced_per_pixel_normal = true;
    schema::Color base_color{1, 1, 1, 1};
    float basemap_distance = 1000;
    std::uint32_t basemap_resolution = 1024;
    schema::Vec2 terrain_size{1000, 1000};
    StochasticSettings stochastic;  // the layers read through Voronoi cells (manual 15, "Stochastic sampling")
    std::vector<TerrainLayerProperties> layers;
};

// The decal material (manual chapter 15, "Decals"): base map, normal, tint, MAOS and emission.
enum class DecalMeshBiasType : std::uint8_t { DepthBias = 0, ViewBias = 1 };  // _DecalMeshBiasType
struct DecalMaterialProperties {
    float normal_blend = 0.5f;           // Normal_Blend: the decal normal's share where Blend (affects_normal_blend) is on
    std::int32_t draw_order = 0;         // _DrawOrder: higher draws on top
    DecalMeshBiasType mesh_bias_type = DecalMeshBiasType::DepthBias;
    float mesh_depth_bias = 0;           // _DecalMeshDepthBias: clip-space depth offset of a decal mesh, negative towards the camera
    float mesh_view_bias = 0;            // _DecalMeshViewBias: metres along the view ray, positive towards the camera
    bool affects_albedo = true;          // Affect BaseColor (with it the emission colour under the decal)
    bool affects_normal = true;          // Affect Normal
    bool affects_normal_blend = true;    // Affect Normal's Blend: off overrides the normal wherever the decal projects
    bool affects_maos = false;           // Affect MAOS: metallic, ambient occlusion, smoothness
    bool affects_emission = false;       // Affect Emission
    bool angle_fade = false;             // Angle Fade: the projector's start and end angle fade apply
    schema::Color base_color{1, 1, 1, 1};     // _BaseColor (linear): tint of Base_Map, its alpha the decal's alpha
    float normal_scale = 1;                   // _NormalScale: Normal_Map strength
    float metallic = 0;                       // _Metallic (times Mask_Map's red)
    float ambient_occlusion = 1;              // _AmbientOcclusion (times Mask_Map's green)
    float smoothness = kDefaultSmoothness;    // _Smoothness (times Mask_Map's alpha)
    float maos_opacity = 1;                   // _MAOSOpacity: MAOS Alpha is the decal's alpha times it
    schema::Color emission_color{0, 0, 0, 1}; // _EmissionColor (HDR, linear), times Emission_Map
};

// The shader families of the material library, each with the schema type of its properties.
enum class MaterialFamily : std::uint8_t { Surface, Particles, Terrain, Water, Decal, Skybox };
enum class EngineShaderKind : std::uint8_t { Material, Skybox, Internal };
struct EngineShader {
    std::string_view name;
    EngineShaderKind kind;
    MaterialFamily family;
    std::uint32_t program;  // Renderer::program_of index (0 for Lit-family, Decal and Skybox)
};
// Single engine-owned table of every built-in shader name (material library, skies and internal programs).
[[nodiscard]] std::span<const EngineShader> engine_shaders() noexcept;
[[nodiscard]] MaterialFamily material_family(std::string_view shader) noexcept;
[[nodiscard]] std::string_view material_schema_type(MaterialFamily family) noexcept;  // "UrpSurfaceMaterial", "UrpParticleMaterial", "UrpTerrainMaterial", "UrpDecalMaterial", "JageWaterMaterial" (Skybox: none)
// Every shader name a material asset may name: URP's, JAGE's own (Toon, Flat, Water) and the skybox shaders.
[[nodiscard]] std::span<const std::string_view> material_shaders() noexcept;
void link_material_types() noexcept;

}  // namespace jage::renderer

JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::SurfaceMaterialProperties, "UrpSurfaceMaterial");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::ParticleMaterialProperties, "UrpParticleMaterial");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::TerrainLayerProperties, "UrpTerrainLayer");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::StochasticSettings, "StochasticSampling");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::TerrainMaterialProperties, "UrpTerrainMaterial");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::DecalMaterialProperties, "UrpDecalMaterial");
