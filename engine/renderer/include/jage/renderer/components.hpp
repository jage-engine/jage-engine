#pragma once
#include <array>
#include <cstdint>
#include <string_view>

#include "jage/assets/impostor.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"

// Layers are 32-bit masks: a camera draws, and a light lights, the renderers whose layers intersect its mask.
namespace jage::renderer {

// asset tags: the schema stores the hash of the tag name as the field's asset type
struct MeshAssetTag { static constexpr std::string_view name = "mesh"; };
struct MaterialAssetTag { static constexpr std::string_view name = "material"; };
struct RenderTextureAssetTag { static constexpr std::string_view name = "render_texture"; };  // a *.rendertexture.json asset or Renderer::create_render_texture

// Whether a renderer casts: not, from its drawn faces, from both faces, or as a shadow alone.
enum class ShadowCastingMode : std::uint8_t { Off = 0, On = 1, TwoSided = 2, ShadowsOnly = 3 };
// What keeps the rain and the lying snow off the place under it (manual 15, "The map from above"): Auto what casts a shadow, Only an unseen proxy.
enum class WeatherCover : std::uint8_t { Auto = 0, On = 1, Off = 2, Only = 3 };

struct MeshRenderer {
    schema::AssetRef<MeshAssetTag> mesh{};       // a model's primitive sub-asset (JAGEMDL1) with its mesh derivation (JAGEMSH3)
    schema::AssetRef<MaterialAssetTag> material{};   // a material asset (materials/<name>.material.json)
    std::uint32_t layers = 1;
    ShadowCastingMode shadow_casting_mode = ShadowCastingMode::On;
    bool receive_shadows = true;
    float lod_bias = 0;            // adds to the screen fraction before the LOD choice
    float lod_fade_width = 0;      // the far-end share of each LOD band that cross-fades (0: switch)
    bool lod_fade_animate = false; // a timed fade on every LOD change instead of the band
    bool is_static = false;        // never moves: beyond its cell's switch distance the cell's far-field proxy draws instead (manual 15)
    bool occluder = true;          // its depth may hide other renderers in occlusion culling (manual 15, "Occlusion culling")
    bool occludee = true;          // occlusion culling may leave it out when occluders hide its bounds
    // Unity's sharedMaterials: primitive i of the mesh draws materials[i]; entry 0 is always `material` (schema first_is).
    schema::Buffer<schema::AssetRef<MaterialAssetTag>, 4> materials;
    std::uint32_t sorting_layer = 0;  // transparent materials: the sorting layer's id (manual 46, "The transparent order")
    std::int16_t order_in_layer = 0;  // transparent materials: the order within the layer
    WeatherCover weather_cover = WeatherCover::Auto;
};
// How many materials a renderer names: its list, else the one `material` (manual 15, "Submeshes of an imported mesh").
[[nodiscard]] std::size_t material_count(const MeshRenderer& mr) noexcept;
// The material draw `slot` of a renderer uses: `material` for slot 0, materials[slot] after it (0: none).
[[nodiscard]] std::uint64_t material_of(const MeshRenderer& mr, std::size_t slot) noexcept;

// A sprite sub-asset of a texture in sprite mode (manual 46): `sprite:<name>`, or a Single texture's own id.
struct SpriteAssetTag { static constexpr std::string_view name = "sprite"; };
enum class SpriteDrawMode : std::uint8_t { Simple = 0, Sliced = 1, Tiled = 2 };
enum class SpriteSortPoint : std::uint8_t { Center = 0, Pivot = 1 };
enum class SpriteMaskInteraction : std::uint8_t { None = 0, VisibleInsideMask = 1, VisibleOutsideMask = 2 };
// A sprite drawn as a quad through the instance store (manual 46, "Drawing sprites"); an entity with a MeshRenderer draws that instead.
struct SpriteRenderer {
    schema::AssetRef<SpriteAssetTag> sprite{};
    schema::Color color{1, 1, 1, 1};           // sRGB as authored, alpha linear
    bool flip_x = false, flip_y = false;       // mirror about the pivot
    SpriteDrawMode draw_mode = SpriteDrawMode::Simple;
    schema::Vec2 size{1, 1};                   // Sliced and Tiled: the drawn size in units
    std::uint32_t sorting_layer = 0;
    std::int16_t order_in_layer = 0;
    SpriteSortPoint sort_point = SpriteSortPoint::Center;
    SpriteMaskInteraction mask_interaction = SpriteMaskInteraction::None;
    schema::AssetRef<MaterialAssetTag> material{};  // 0: the built-in JAGE/Sprite-Unlit
    std::uint32_t layers = 1;
};
// A sprite's alpha written into the stencil (manual 46, "Sprite masks"): sprites with a mask interaction draw inside or outside it.
struct SpriteMask {
    schema::AssetRef<SpriteAssetTag> sprite{};
    float alpha_cutoff = 0.2f;                 // texels of alpha below it are outside the mask
    bool custom_range = false;                 // false: the mask covers its sorting group, or every unit of the camera
    std::uint32_t front_sorting_layer = 0;     // custom range: the front key, inclusive
    std::int16_t front_order = 0;
    std::uint32_t back_sorting_layer = 0;      // custom range: the back key, exclusive
    std::int16_t back_order = 0;
    SpriteSortPoint sort_point = SpriteSortPoint::Center;
    std::uint32_t layers = 1;
};
// Its subtree sorts as one unit of the transparent order (manual 46, "Sorting groups").
struct SortingGroup {
    std::uint32_t sorting_layer = 0;
    std::int16_t order_in_layer = 0;
    bool sort_at_root = false;                 // the group sorts in the camera's root list, not in an enclosing group's
};

// An octahedral impostor as the last LOD of the entity's MeshRenderer, or beside a LodGroup of everything in the group (manual chapter 15, "Impostors").
struct Impostor {
    assets::ImpostorLayout layout = assets::ImpostorLayout::Hemisphere;  // Hemisphere: views above the horizon; Sphere: every direction
    float screen_fraction = 0.06f;  // bounding sphere radius over half the view height; the impostor draws below it
    std::uint32_t frames = 0;       // frames per side of the view grid; 0: the profile's impostor_frames
    std::uint32_t frame_size = 0;   // texels per frame side; 0: the profile's impostor_frame_size
};

// A sealed room of the portal walk, the box of half_extents about the entity (manual 15, "Cells and portals"): what lies wholly inside
// it draws only while the walk reaches it through open portals, so every opening of its walls needs an OcclusionPortal.
struct OcclusionCell {
    schema::Vec3 half_extents{1, 1, 1};
};
// An opening of a cell in the entity's x-y plane, between the cells on its two sides (or a cell and the outside), found at extraction.
// Two points are the corners of a rectangle, three to eight a convex polygon; closed, the walk does not pass it.
struct OcclusionPortal {
    schema::Buffer<schema::Vec2, 8> points;
    bool open = true;
    bool sunlight_passes = true;
};

enum class LightKind : std::uint8_t { Directional = 0, Point = 1, Spot = 2 };
// The unit of a point or spot light's intensity; a directional light's is always lux (manual 15, "Light units and exposure").
enum class LightUnit : std::uint8_t { Candela = 0, Lumen = 1 };
struct LightProfileAssetTag { static constexpr std::string_view name = "light_profile"; };
struct LightCookieAssetTag { static constexpr std::string_view name = "texture"; };  // a texture whose red channel masks a spot light's cone

struct Light {
    LightKind kind = LightKind::Point;
    schema::Color color{1, 1, 1, 1};
    float intensity = 800;         // directional: illuminance in lux; point and spot: candela or lumen by `unit`
    LightUnit unit = LightUnit::Lumen;
    float range = 10;              // point and spot
    float spot_angle = 45;         // degrees, full cone
    float spot_blend = 0.2f;       // inner cone fraction
    std::uint32_t layers = 0xFFFFFFFFu;
    bool shadows = true;
    bool soft_shadows = true;                // false: hard shadows (Unity's LightShadows.Hard)
    std::uint32_t soft_shadow_quality = 0;   // this light's filter: 0 the renderer setting's, 1 low, 2 medium, 3 high
    float shadow_strength = 1;     // how dark the shadow is: 0 none, 1 full (Unity's shadowStrength)
    float color_temperature = 0;   // blackbody filter in kelvin, 0 disables the filter
    bool use_main_light_shadow = false;  // a directional fill takes the main light's shadow and casts none
    float source_angle = 0.0f;           // directional angular diameter in degrees for variable penumbra (0: fixed filter)
    float source_radius = 0.0f;          // point and spot emitting radius in metres for variable penumbra (0: fixed filter)
    float fog_scatter = 1.0f;            // point and spot: how much of the light the fog scatters (manual 15, "Lights in the fog"); 0 none
    schema::AssetRef<LightCookieAssetTag> cookie{};    // spot: the mask the cone projects (manual 15, "Light cookies"); none: the plain cone
    float cookie_size = 1.0f;                          // spot: the cookie's side over the cone's diameter; 1 fills the cone
    schema::AssetRef<LightProfileAssetTag> profile{};  // point and spot: an IES file whose shape scales the intensity by direction
};

// Linear sRGB filter for a blackbody in kelvin (manual 15, "Lamp colour temperature").
[[nodiscard]] std::array<double, 3> correlated_color_temperature_rgb(double kelvin) noexcept;

// Photometric units (manual 15, "Light units and exposure"). Scene-linear values in the shaders are luminance over kReferenceLuminance,
// the luminance a camera at kReferenceEv100 maps to white: lights convert from lux, candela and lumen, emission and skies are authored so.
inline constexpr double kReferenceEv100 = 15;
inline constexpr double kReferenceLuminance = 1.2 * 32768.0;                          // cd/m2: 1.2 x 2^15, the saturation-based maximum at EV100 15
inline constexpr double kReferenceIlluminance = 3.14159265358979323846 * kReferenceLuminance;  // lux on a white Lambertian surface that renders as 1
// The luminance in cd/m2 a camera at `ev100` maps to white (saturation-based, S 100, q 0.65): 1.2 x 2^ev100.
[[nodiscard]] double max_luminance(double ev100) noexcept;
// EV100 of a lens and sensor: log2(N^2 / t) - log2(S / 100).
[[nodiscard]] double ev100_from_settings(double aperture, double shutter_seconds, double iso) noexcept;
// EV100 that maps an average luminance in cd/m2 to middle grey 0.18 of white.
[[nodiscard]] double ev100_for_average_luminance(double luminance) noexcept;
// The factor the forward passes scale scene-linear values by at `ev100`: 2^(15 - ev100).
[[nodiscard]] double pre_exposure(double ev100) noexcept;
// A camera's own EV100 without metering: ev100 (Fixed, and Auto's start) or the lens and sensor (Physical), less its compensation.
[[nodiscard]] double camera_ev100(const struct Camera& camera) noexcept;
// Luminous intensity in candela of a point or spot light (lumen over 4 pi for both: a spot keeps its brightness as its cone changes).
[[nodiscard]] double light_candela(const struct Light& light) noexcept;
// What an IES profile whose shape integrates to `shape_integral` steradian scales a light's candela by: Lumen spreads the flux over the shape.
[[nodiscard]] double light_profile_factor(const struct Light& light, double shape_integral) noexcept;
// The light record's intensity: illuminance (directional) or intensity (point, spot) over pi x kReferenceLuminance.
[[nodiscard]] float light_shader_intensity(const struct Light& light) noexcept;
// Lux or candela that render as `value` did at the reference exposure before photometric units (scenes migrated from version 1).
void set_reference_intensity(struct Light& light, float value) noexcept;

enum class AmbientMode : std::uint8_t { Skybox = 0, Trilight = 1, Flat = 3 };           // the sky, three colours by height, one colour
enum class ReflectionMode : std::uint8_t { Skybox = 0, Custom = 1 };                   // the sky or a cube of the project's own
enum class FogMode : std::uint8_t { Linear = 1, Exponential = 2, ExponentialSquared = 3 };  // the law of Environment's fog (manual 15, "Fog on surfaces")

// Scene lighting environment: highest priority wins, then the active scene's, then lowest owner and entity id. Colours are linear.
struct Environment {
    schema::AssetRef<MaterialAssetTag> skybox{};     // a sky material (environment.hpp); none: the camera's clear colour
    schema::EntityRef sun{};                         // RenderSettings.sun; none: the brightest directional light
    AmbientMode ambient_mode = AmbientMode::Skybox;
    schema::Color ambient_sky_color{0.036968f, 0.042149f, 0.054554f, 1};      // Trilight sky, Flat colour
    schema::Color ambient_equator_color{0.012335f, 0.014350f, 0.015928f, 1};
    schema::Color ambient_ground_color{0.003671f, 0.003335f, 0.002709f, 1};
    float ambient_intensity = 1;                     // Skybox mode
    ReflectionMode reflection_mode = ReflectionMode::Skybox;
    schema::AssetRef<MaterialAssetTag> custom_reflection{};  // Custom mode: a JAGE/CubeSky material; its cube is the reflection
    std::uint32_t reflection_resolution = 128;       // texels on a cube face's side; the octahedral map's side is four times that
    float reflection_intensity = 1;
    bool fog = false;
    FogMode fog_mode = FogMode::ExponentialSquared;
    schema::Color fog_color{0.214041f, 0.214041f, 0.214041f, 1};
    float fog_density = 0.01f;
    float fog_start = 0;
    float fog_end = 300;
    float fog_height_scale = 0;        // linear fog height scale H in metres; 0 or infinity: uniform with height
    float fog_sun_inscatter = 0;       // sun in-scatter strength k in modes 1-3; 0: off
    float fog_sun_anisotropy = 0.6f;   // Henyey-Greenstein phase asymmetry g in [0, 0.95]
    bool dynamic_gi = false;  // allocate and update the scene clipmap for dynamic sky/bounce GI (manual 15, "Scene clipmap")
    bool fog_display_mix = false;  // fog mode 1: the exposed surface and fog colours lerped in display (sRGB) encoding
    std::int32_t priority = 0;  // explicit override: higher priority wins across scenes; equal priority prefers the active scene
};

enum class CameraClearFlags : std::uint8_t { Skybox = 1, SolidColor = 2 };  // what the camera shows where nothing is drawn
enum class ExposureMode : std::uint8_t { Fixed = 0, Physical = 1, Auto = 2 };

struct TextureStreaming {
    std::uint32_t budget_mib = 512;
    float texels_per_pixel = 1.25f;
    std::uint32_t keep_frames = 8;
};

// The effects a camera draws, each for itself (manual 15, "The effects of one camera"); the project's settings still decide what there is to draw.
struct CameraEffects {
    bool shadows = true;            // the shadow maps of the sun and the lamps, and with them the contact shadows
    bool ambient_occlusion = true;
    bool contact_shadows = true;
    bool decals = true;
    bool clouds = true;             // the clouds in the picture; their shade on the surfaces stays
    bool fog = true;                // the fog, the light shafts and lamps in it, and the mist
    bool particles = true;
    bool precipitation = true;      // the rain, and whatever else falls
    bool operator==(const CameraEffects&) const = default;
};

struct Camera {
    float fov = 60;                // vertical, degrees
    float near_plane = 0.1f;
    float far_plane = 1000;
    bool orthographic = false;
    float ortho_size = 5;          // half height
    std::uint32_t layers = 0xFFFFFFFFu;
    std::int32_t priority = 0;     // render order, lowest first; the highest priority camera without a target renders the frame
    CameraClearFlags clear_flags = CameraClearFlags::Skybox;  // draw the environment's sky behind opaque objects
    schema::Color clear_color{0.1f, 0.12f, 0.15f, 1};  // SolidColor, and behind a scene without a skybox material
    std::uint32_t msaa = 4;        // 1, 2, 4, 8 (clamped to the device)
    ExposureMode exposure_mode = ExposureMode::Fixed;  // Fixed: ev100; Physical: aperture, shutter and iso; Auto: metered (manual 15, "Auto exposure")
    float ev100 = 15;              // Fixed, and where Auto starts: the sunny-day reference (Light units and exposure)
    float aperture = 16;           // f-number (Physical)
    float shutter = 0.008f;        // seconds (Physical)
    float iso = 100;               // sensitivity (Physical)
    float exposure_compensation = 0;  // stops brighter (positive) or darker, in every mode
    bool post_processing = false;  // volumes apply and the uber pass (with grading) runs
    bool dithering = false;        // one 8-bit step of triangular noise after grading
    schema::AssetRef<RenderTextureAssetTag> target_texture{};  // none: the screen
    schema::Vec4 viewport{0, 0, 1, 1};  // x, y, width, height as shares of the target, origin top-left
    bool main = false;             // main_camera() returns it (Unity's MainCamera tag)
    float aspect = 0;              // width over height set by code (Unity's Camera.aspect); 0: the target's
    schema::Vec2 lens_offset{0, 0};  // a perspective projection's off-centre terms (clip x and y per unit of depth): an AR camera's principal point
    bool occlusion_culling = true;   // the project's occlusion setting applies to this camera; false: it draws every renderer its frustum keeps
    std::uint32_t history_epoch = 0; // a change is a cut: the temporal method's history of this camera starts again
    CameraEffects effects;           // what this camera leaves out of its picture and pays nothing for
};

// Per-instance material overrides: the instances naming one property block share one derived material.
struct MaterialOverride {
    std::uint64_t block = 0;       // Renderer::create_property_block; 0: none
};

// The probe modes are part of the scene format (manual 15, "Reflection probes").
enum class ReflectionProbeType : std::uint8_t { Baked = 0, Realtime = 1, Custom = 2 };
enum class ReflectionProbeRefreshMode : std::uint8_t { OnAwake = 0, EveryFrame = 1, ViaScripting = 2 };
enum class ReflectionProbeTimeSlicing : std::uint8_t { AllFacesAtOnce = 0, IndividualFaces = 1, NoTimeSlicing = 2 };
enum class ReflectionProbeClearFlags : std::uint8_t { Skybox = 1, SolidColor = 2 };
struct CubemapAssetTag { static constexpr std::string_view name = "cubemap"; };                  // a cube texture (cube_mapping import setting)
struct ReflectionProbeAssetTag { static constexpr std::string_view name = "reflection_probe"; };  // `jage probe bake` output: six faces, OpenEXR (HDR) or PNG

enum class AmbientAxes : std::uint8_t { Carrier, World };

struct RendererAmbient {
    schema::Vec3 c0{}, c1{}, c2{}, c3{}, c4{}, c5{}, c6{}, c7{}, c8{};
    schema::Color above{}, sides{}, below{};
    AmbientAxes axes = AmbientAxes::World;
};

struct AmbientVolume {
    schema::Vec3 c0{}, c1{}, c2{}, c3{}, c4{}, c5{}, c6{}, c7{}, c8{};
    schema::Color above{}, sides{}, below{};
    AmbientAxes axes = AmbientAxes::Carrier;
    schema::Vec3 box_size{1, 1, 1}, box_offset{};
    float blend_distance = 0.1f;
    std::int32_t priority = 0;
};

void set_trilight(RendererAmbient& value, schema::Color above, schema::Color sides, schema::Color below) noexcept;
void set_trilight(AmbientVolume& value, schema::Color above, schema::Color sides, schema::Color below) noexcept;

struct ReflectionProbe {
    ReflectionProbeType type = ReflectionProbeType::Baked;
    ReflectionProbeRefreshMode refresh_mode = ReflectionProbeRefreshMode::EveryFrame;      // Realtime only
    ReflectionProbeTimeSlicing time_slicing = ReflectionProbeTimeSlicing::AllFacesAtOnce;  // Realtime only
    std::int32_t importance = 1;
    float intensity = 1;                  // multiplies the probe's texture
    bool box_projection = false;          // needs the renderer's reflection_probe_box_projection as well
    float blend_distance = 1;
    schema::Vec3 box_size{10, 10, 10};
    schema::Vec3 box_offset{0, 0, 0};
    std::uint32_t resolution = 128;       // cube face size, a power of two from 16 to 2048
    bool hdr = true;
    float shadow_distance = 100;
    ReflectionProbeClearFlags clear_flags = ReflectionProbeClearFlags::Skybox;
    schema::Color background{0.125f, 0.125f, 0.125f, 0};
    std::uint32_t culling_mask = 0xFFFFFFFFu;  // the render layers the capture draws
    bool exclude_vegetation = false;      // the capture leaves the vegetation cells out
    float near_clip = 0.3f;
    float far_clip = 1000;
    schema::AssetRef<CubemapAssetTag> custom_cubemap{};          // Custom: the probe's texture
    schema::AssetRef<ReflectionProbeAssetTag> baked_texture{};   // Baked: what `jage probe bake` wrote
};

// A placed mirror: the scene from the camera's mirror image, for the surfaces in a thin box around the entity's ground plane.
struct PlanarReflectionProbe {
    schema::Vec3 size{10, 0.5f, 10};           // the box in metres: the mirror spans x and z, y is the height surfaces may differ by
    float blend_distance = 0.1f;               // metres from the box faces over which the mirror fades in
    std::int32_t importance = 1;               // higher first where the quality tier draws fewer mirrors than are in view
    float intensity = 1;
    std::uint32_t resolution = 1024;           // the picture's side, a power of two from 64 to 2048
    std::uint32_t update_interval = 1;         // frames from one picture to the next
    std::uint32_t culling_mask = 0xFFFFFFFFu;  // the render layers the mirror draws
    float shadow_distance = 50;
};

// InheritFromHierarchy multiplies the size by the transform's lossy scale.
enum class DecalScaleMode : std::uint8_t { ScaleInvariant = 0, InheritFromHierarchy = 1 };

// A decal's box: it projects along the entity's local -z, and the pivot is the box centre in the entity's frame.
struct DecalProjector {
    schema::AssetRef<MaterialAssetTag> material{};  // a decal material (shader "Decal")
    schema::Vec3 size{1, 1, 1};                     // Width (x), Height (y), Projection Depth (z) in metres
    schema::Vec3 pivot{0, 0, -0.5f};                // the box centre in the entity's frame (Unity's m_Offset, z mirrored)
    schema::Vec2 uv_scale{1, 1};                    // Tiling: uv = box uv * scale + bias, v up
    schema::Vec2 uv_bias{0, 0};                     // Offset
    float opacity = 1;                              // Opacity (Unity's fadeFactor): multiplies the decal's alpha
    float draw_distance = 1000;                     // Draw Distance
    float start_fade = 0.9f;                        // Start Fade (Unity's fadeScale), a share of the draw distance
    float start_angle_fade = 180;                   // Angle Fade start: degrees to the decal's backward direction (material with angleFade only)
    float end_angle_fade = 180;                     // Angle Fade end: the angle (degrees) where the decal is gone
    std::uint32_t rendering_layers = 1;             // the renderers it affects when the feature's decal layers are on
    DecalScaleMode scale_mode = DecalScaleMode::ScaleInvariant;
};

// A value the renderer passes to the instance's shaders (`gInstance.user_value`):
// the instance record's bounds_max.w as its bits.
struct RendererUserValue { std::uint32_t value = 0; };

// The influences per vertex the skinning reads (Auto: the mesh's own, up to eight).
enum class SkinQuality : std::uint8_t { Auto = 0, One = 1, Two = 2, Four = 4 };

// The entity's MeshRenderer draws its mesh skinned on the GPU (manual chapter 15, "Skinned meshes"): by the bone entities, in the
// mesh's joint order, or, without bones, by the pose of the entity's animator (chapter 32).
struct SkinnedMesh {
    schema::EntityRef root_bone{};
    schema::Buffer<schema::EntityRef, 64> bones;
    SkinQuality quality = SkinQuality::Auto;
    bool update_when_offscreen = false;
    schema::Quat bone_frame{};  // a turn every bone carries before its inverse bind (the content converter's FBX-frame half turn)
};

// A group of levels (manual chapter 15, "LOD groups"): the group entity holds the levels, each renderer of a level names its group.
struct LodLevel {
    float screen_height = 0.5f;  // the group's relative screen height down to which this level draws (Unity's screenRelativeTransitionHeight)
    float fade_width = 0;        // the far share of the level's band that cross-fades into the next level (Unity's fadeTransitionWidth)
};
struct LodGroup {
    float size = 1;                      // the group's world size at scale 1 (Unity's LODGroup.size)
    schema::Vec3 reference_point{};      // the local point the camera distance is measured to (Unity's localReferencePoint)
    bool cross_fade = false;             // two levels fade into each other; off: the levels switch
    bool animate_cross_fade = false;     // every change fades over RenderSettings::lod_cross_fade_duration (Unity's animateCrossFading)
    schema::Buffer<LodLevel, 4> levels;  // nearest first; below the last level's height none of them draws
};
struct LodMember {
    schema::EntityRef group{};  // the entity with the LodGroup
    std::uint32_t level = 0;    // the level this renderer draws in
};

struct CurveKey { float time = 0, value = 0, in_tangent = 0, out_tangent = 0; };  // a curve's key (post colour curves, particle curves)
struct ColorKey { float time = 0; schema::Color color{1, 1, 1, 1}; };  // a gradient's colour key

void link_renderer_components() noexcept;

}  // namespace jage::renderer

JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::MeshRenderer, "MeshRenderer");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::SpriteRenderer, "SpriteRenderer");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::SpriteMask, "SpriteMask");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::SortingGroup, "SortingGroup");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::SkinnedMesh, "SkinnedMesh");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::Impostor, "Impostor");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::OcclusionCell, "OcclusionCell");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::OcclusionPortal, "OcclusionPortal");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::Light, "Light");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::TextureStreaming, "TextureStreaming");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::CameraEffects, "CameraEffects");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::Camera, "Camera");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::MaterialOverride, "MaterialOverride");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::Environment, "Environment");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::RendererAmbient, "RendererAmbient");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::AmbientVolume, "AmbientVolume");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::ReflectionProbe, "ReflectionProbe");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::PlanarReflectionProbe, "PlanarReflectionProbe");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::DecalProjector, "DecalProjector");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::RendererUserValue, "RendererUserValue");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::LodLevel, "LodLevel");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::LodGroup, "LodGroup");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::LodMember, "LodMember");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::CurveKey, "CurveKey");
JAGE_SCHEMA_TRAITS_NAMED(jage::renderer::ColorKey, "ColorKey");
