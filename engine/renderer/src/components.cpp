// source: lagarde2014, own, manual 15 "Light units and exposure"
#include "jage/renderer/light2d.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/flipbook.hpp"

#include <algorithm>
#include <iterator>
#include <string>

#include "jage/core/detmath.hpp"
#include "jage/scene/document.hpp"
#include "jage/shadergraph/planck.hpp"

using MeshRenderer = jage::renderer::MeshRenderer;
using Light = jage::renderer::Light;
using Camera = jage::renderer::Camera;
using CameraEffects = jage::renderer::CameraEffects;
using TextureStreaming = jage::renderer::TextureStreaming;
using LightKind = jage::renderer::LightKind;
using CameraClearFlags = jage::renderer::CameraClearFlags;
using ExposureMode = jage::renderer::ExposureMode;
using LightUnit = jage::renderer::LightUnit;
JAGE_ENUM(CameraClearFlags, {"Skybox", 1}, {"SolidColor", 2});
JAGE_ENUM(ExposureMode, {"Fixed", 0}, {"Physical", 1}, {"Auto", 2});
JAGE_ENUM(LightUnit, {"Candela", 0}, {"Lumen", 1});
using ShadowCastingMode = jage::renderer::ShadowCastingMode;
JAGE_ENUM(ShadowCastingMode, {"Off", 0}, {"On", 1}, {"TwoSided", 2}, {"ShadowsOnly", 3});
using WeatherCover = jage::renderer::WeatherCover;
JAGE_ENUM(WeatherCover, {"Auto", 0}, {"On", 1}, {"Off", 2}, {"Only", 3});
JAGE_ENUM(LightKind, {"Directional", 0}, {"Point", 1}, {"Spot", 2});
using Environment = jage::renderer::Environment;
using AmbientMode = jage::renderer::AmbientMode;
using ReflectionMode = jage::renderer::ReflectionMode;
using FogMode = jage::renderer::FogMode;
JAGE_ENUM(AmbientMode, {"Skybox", 0}, {"Trilight", 1}, {"Flat", 3});
JAGE_ENUM(ReflectionMode, {"Skybox", 0}, {"Custom", 1});
JAGE_ENUM(FogMode, {"Linear", 1}, {"Exponential", 2}, {"ExponentialSquared", 3});
JAGE_SCHEMA_IMPL(Environment, 1, true) { JAGE_FIELD(skybox).doc("sky material (JAGE/PhysicalSky, CubeSky, FaceSky, PanoramaSky); none: the camera's clear colour"); JAGE_FIELD(sun).doc("the sky's sun; none: the brightest directional light"); JAGE_FIELD(ambient_mode); JAGE_FIELD(ambient_sky_color); JAGE_FIELD(ambient_equator_color); JAGE_FIELD(ambient_ground_color); JAGE_FIELD(ambient_intensity).range(0, 8).doc("Skybox mode: multiplies the sky's light in the ambient probe, also under a presented sky (a look value, manual 15)"); JAGE_FIELD(reflection_mode); JAGE_FIELD(custom_reflection).doc("Custom mode: a JAGE/CubeSky material"); JAGE_FIELD(reflection_resolution).range(16, 2048); JAGE_FIELD(reflection_intensity).range(0, 1); JAGE_FIELD(fog); JAGE_FIELD(fog_mode); JAGE_FIELD(fog_color); JAGE_FIELD(fog_density).range(0, 10); JAGE_FIELD(fog_start); JAGE_FIELD(fog_end); JAGE_FIELD(fog_height_scale).range(0, 100000).doc("linear fog height scale H in metres; 0 or infinity: uniform with height"); JAGE_FIELD(fog_sun_inscatter).range(0, 8).doc("sun in-scatter strength k in fog modes 1-3; 0: off"); JAGE_FIELD(fog_sun_anisotropy).range(0, 0.95).doc("Henyey-Greenstein phase asymmetry g for fog sun in-scatter");  JAGE_FIELD(dynamic_gi).doc("allocate and update the scene clipmap for dynamic sky/bounce GI (manual 15, \"Scene clipmap\")"); JAGE_FIELD(fog_display_mix).doc("linear fog (mode 1) lerps the exposed surface and fog colours in display (sRGB) encoding, which keeps dark near surfaces clearer; off: in linear light (manual 15, \"Display-encoded fog\")"); JAGE_FIELD(priority).doc("higher priority wins across loaded scenes; equal priority takes the active scene's environment (manual 15)");}
using AmbientAxes = jage::renderer::AmbientAxes;
using AmbientVolume = jage::renderer::AmbientVolume;
using RendererAmbient = jage::renderer::RendererAmbient;
JAGE_ENUM(AmbientAxes, {"Carrier", 0}, {"World", 1});

namespace {
template<class T>
void ambient_fields(jage::schema::Builder<T>& b) {
    JAGE_FIELD(axes).doc("Carrier turns the light with the entity. World keeps its directions fixed.");
    JAGE_FIELD(above).doc("Apply Trilight uses this linear sky colour");
    JAGE_FIELD(sides).doc("Apply Trilight uses this linear horizon colour");
    JAGE_FIELD(below).doc("Apply Trilight uses this linear ground colour");
    JAGE_FIELD(c0).doc("constant linear RGB irradiance");
    JAGE_FIELD(c1).doc("linear RGB coefficient of y");
    JAGE_FIELD(c2).doc("linear RGB coefficient of z");
    JAGE_FIELD(c3).doc("linear RGB coefficient of x");
    JAGE_FIELD(c4).doc("linear RGB coefficient of xy");
    JAGE_FIELD(c5).doc("linear RGB coefficient of yz");
    JAGE_FIELD(c6).doc("linear RGB coefficient of 3zz - 1");
    JAGE_FIELD(c7).doc("linear RGB coefficient of zx");
    JAGE_FIELD(c8).doc("linear RGB coefficient of xx - yy");
}

template<class T>
void trilight(T& v, jage::schema::Color above, jage::schema::Color sides, jage::schema::Color below) noexcept {
    v.above = above;
    v.sides = sides;
    v.below = below;
    v.c2 = v.c3 = v.c4 = v.c5 = v.c7 = {};
    auto channel = [&](float s, float e, float g, float jage::schema::Vec3::*c) {
        v.c0.*c = (s + 4.0f * e + g) / 6.0f;
        v.c1.*c = 0.272165477f * (s - g);
        v.c6.*c = (5.0f / 192.0f) * (2.0f * e - s - g);
        v.c8.*c = (5.0f / 64.0f) * (2.0f * e - s - g);
    };
    channel(above.r, sides.r, below.r, &jage::schema::Vec3::x);
    channel(above.g, sides.g, below.g, &jage::schema::Vec3::y);
    channel(above.b, sides.b, below.b, &jage::schema::Vec3::z);
}
}  // namespace

namespace jage::renderer {
void set_trilight(RendererAmbient& value, schema::Color above, schema::Color sides, schema::Color below) noexcept { trilight(value, above, sides, below); }
void set_trilight(AmbientVolume& value, schema::Color above, schema::Color sides, schema::Color below) noexcept { trilight(value, above, sides, below); }
}  // namespace jage::renderer

JAGE_SCHEMA_IMPL(RendererAmbient, 1, true) {
    b.doc("Replaces the diffuse sky and any ambient volume on this renderer, even for black.");
    ambient_fields(b);
}
JAGE_SCHEMA_IMPL(AmbientVolume, 1, true) {
    b.doc("A moving box of diffuse light for renderers whose bounds centre lies inside.");
    JAGE_FIELD(box_size).doc("full size along the carrier axes in metres");
    JAGE_FIELD(box_offset).doc("centre relative to the carrier in metres");
    JAGE_FIELD(blend_distance).range(0, 100000).doc("metres inside the faces over which the light fades to sky, zero for a hard edge");
    JAGE_FIELD(priority).doc("higher wins, then the lower entity id");
    ambient_fields(b);
}

using ReflectionProbe = jage::renderer::ReflectionProbe;
using ReflectionProbeType = jage::renderer::ReflectionProbeType;
using ReflectionProbeRefreshMode = jage::renderer::ReflectionProbeRefreshMode;
using ReflectionProbeTimeSlicing = jage::renderer::ReflectionProbeTimeSlicing;
using ReflectionProbeClearFlags = jage::renderer::ReflectionProbeClearFlags;
JAGE_ENUM(ReflectionProbeType, {"Baked", 0}, {"Realtime", 1}, {"Custom", 2});
JAGE_ENUM(ReflectionProbeRefreshMode, {"OnAwake", 0}, {"EveryFrame", 1}, {"ViaScripting", 2});
JAGE_ENUM(ReflectionProbeTimeSlicing, {"AllFacesAtOnce", 0}, {"IndividualFaces", 1}, {"NoTimeSlicing", 2});
JAGE_ENUM(ReflectionProbeClearFlags, {"Skybox", 1}, {"SolidColor", 2});
// source: own, manual 15 "Reflection probes"
JAGE_MIGRATION(ReflectionProbe, 1)(jage::core::json::Value& v) {
    if (!v.find("background")) v.set("background", jage::core::json::Array{0.030713, 0.074214, 0.191202, 0.0});
}
JAGE_SCHEMA_IMPL(ReflectionProbe, 2, true) { JAGE_FIELD(type).doc("Baked (jage probe bake), Realtime (captured at runtime) or Custom (a cubemap)"); JAGE_FIELD(refresh_mode).doc("Realtime: OnAwake once, EveryFrame continuously, ViaScripting on request"); JAGE_FIELD(time_slicing).doc("Realtime: AllFacesAtOnce over 9 frames, IndividualFaces over 14, NoTimeSlicing in one"); JAGE_FIELD(importance).range(-1000000, 1000000).doc("higher wins where probes overlap"); JAGE_FIELD(intensity).range(0, 100).doc("multiplier of the probe's texture"); JAGE_FIELD(box_projection).doc("parallax-correct the reflection inside the box"); JAGE_FIELD(blend_distance).range(0, 1000).doc("distance from the box faces over which the probe fades in"); JAGE_FIELD(box_size).doc("influence box size in world units"); JAGE_FIELD(box_offset).doc("influence box centre relative to the probe"); JAGE_FIELD(resolution).range(16, 2048).doc("cube face size, a power of two"); JAGE_FIELD(hdr).doc("HDR capture (OpenEXR when baked); off clamps to 0..1 (PNG)"); JAGE_FIELD(shadow_distance).range(0, 100000).doc("shadow distance of the capture"); JAGE_FIELD(clear_flags).doc("Skybox or SolidColor behind the captured geometry"); JAGE_FIELD(background).doc("SolidColor clear colour (linear)"); JAGE_FIELD(culling_mask).doc("render layers the capture draws"); JAGE_FIELD(exclude_vegetation).doc("the capture leaves out the vegetation cells that have grown around the camera"); JAGE_FIELD(near_clip).range(0.01, 100000); JAGE_FIELD(far_clip).range(0.01, 100000); JAGE_FIELD(custom_cubemap).doc("Custom: a cube texture"); JAGE_FIELD(baked_texture).doc("Baked: the faces jage probe bake wrote"); }
using PlanarReflectionProbe = jage::renderer::PlanarReflectionProbe;
JAGE_SCHEMA_IMPL(PlanarReflectionProbe, 1, true) {
    JAGE_FIELD(size).doc("the mirror's box in metres: x and z span the plane, y is the height surfaces may differ by; the entity's up axis is the mirror's normal");
    JAGE_FIELD(blend_distance).range(0, 1000).doc("distance from the box faces over which the mirror fades in");
    JAGE_FIELD(importance).range(-1000000, 1000000).doc("higher first where the quality tier draws fewer mirrors than are in view");
    JAGE_FIELD(intensity).range(0, 100).doc("multiplier of the picture");
    JAGE_FIELD(resolution).range(64, 2048).doc("the picture's side in pixels, a power of two; planar_probe_max_resolution caps it");
    JAGE_FIELD(update_interval).range(1, 60).doc("frames from one picture to the next");
    JAGE_FIELD(culling_mask).doc("render layers the mirror draws");
    JAGE_FIELD(shadow_distance).range(0, 100000).doc("shadow distance in the mirror");
}
using DecalProjector = jage::renderer::DecalProjector;
using DecalScaleMode = jage::renderer::DecalScaleMode;
JAGE_ENUM(DecalScaleMode, {"ScaleInvariant", 0}, {"InheritFromHierarchy", 1});
JAGE_SCHEMA_IMPL(DecalProjector, 1, true) { JAGE_FIELD(material).doc("decal material (shader Decal)"); JAGE_FIELD(size).doc("Width, Height and Projection Depth of the box in metres; the projection runs along the entity's -z"); JAGE_FIELD(pivot).doc("the box centre in the entity's frame (default: the box starts at the entity and reaches size.z forward)"); JAGE_FIELD(uv_scale).doc("Tiling of the decal's uv"); JAGE_FIELD(uv_bias).doc("Offset of the decal's uv"); JAGE_FIELD(opacity).range(0, 1).doc("Opacity: multiplies the decal's alpha"); JAGE_FIELD(draw_distance).range(0, 1000000).doc("distance in metres from the camera to the box centre at which the decal disappears, at most the Decal feature's maxDrawDistance"); JAGE_FIELD(start_fade).range(0, 1).doc("share of the draw distance where the distance fade starts"); JAGE_FIELD(start_angle_fade).range(0, 180).doc("angle in degrees between the receiving normal and the decal's backward direction where the angle fade starts (materials with angleFade)"); JAGE_FIELD(end_angle_fade).range(0, 180).doc("angle in degrees where the angle fade has removed the decal"); JAGE_FIELD(rendering_layers).doc("the renderer layers it affects when the Decal feature's decalLayers is on"); JAGE_FIELD(scale_mode).doc("ScaleInvariant ignores the transform's scale; InheritFromHierarchy multiplies the size by it"); }
// version 2: the bool cast_shadows became Unity's four-value ShadowCastingMode (true: On, false: Off)
JAGE_MIGRATION(MeshRenderer, 1)(jage::core::json::Value& v) {
    if (const auto* old = v.find("cast_shadows")) {
        using jage::core::json::Type;
        jage::core::json::Value mode = *old;  // anything but a bool or a number stays as written, so the enum reader reports it on shadow_casting_mode
        if (old->type() == Type::Bool) mode = jage::core::json::Value(std::string(old->as_bool() ? "On" : "Off"));
        else if (old->is_number()) mode = jage::core::json::Value(std::string(old->as_double() != 0.0 ? "On" : "Off"));
        v.erase("cast_shadows");
        v.set("shadow_casting_mode", mode);
    }
}
// version 3: sort_key went; order_in_layer is the one transparent tiebreak (manual 46, "The transparent order")
JAGE_MIGRATION(MeshRenderer, 2)(jage::core::json::Value& v) { v.erase("sort_key"); }
JAGE_SCHEMA_IMPL(MeshRenderer, 3, true) { JAGE_FIELD(mesh).inspector("order=-1").doc("mesh sub-asset"); JAGE_FIELD(material).inspector("order=-1").doc("material asset"); JAGE_FIELD(layers).mask_of("render_layers").doc("render layer mask: a camera draws it and takes its shadow only on a layer of its mask; 0 draws and casts nothing"); JAGE_FIELD(shadow_casting_mode).doc("shadow casting: Off, On, TwoSided (both faces, whatever the material Cull) or ShadowsOnly (casts, not drawn in the camera)"); JAGE_FIELD(receive_shadows); JAGE_FIELD(lod_bias).inspector("foldout=Level of Detail").range(-4, 4).doc("Add to the mesh level bias: +1 doubles the apparent size for selection and keeps detail farther away, -1 halves it"); JAGE_FIELD(lod_fade_width).inspector("foldout=Level of Detail").range(0, 1).doc("cross-fade share of each LOD band"); JAGE_FIELD(lod_fade_animate).inspector("foldout=Level of Detail").doc("timed cross-fade on LOD changes"); JAGE_FIELD(is_static).inspector("foldout=Visibility").doc("never moves: baked into its cell's far-field proxy, which draws instead beyond the switch distance"); JAGE_FIELD(occluder).inspector("foldout=Visibility").doc("its depth may hide other renderers in occlusion culling (opaque materials without alpha clipping)"); JAGE_FIELD(occludee).inspector("foldout=Visibility").doc("occlusion culling may leave it out where occluders hide its bounds"); JAGE_FIELD(materials).inspector("order=-1").first_is("material").doc("per-primitive materials: primitive i draws materials[i], entry 0 is material; a primitive without a material draws nothing, extra entries draw the last primitive again"); JAGE_FIELD(sorting_layer).inspector("foldout=Sorting").choices("sorting_layers").doc("sorting layer id; acts on transparent materials, opaque draws keep their state order"); JAGE_FIELD(order_in_layer).inspector("foldout=Sorting").doc("order within the sorting layer; acts on transparent materials, opaque draws keep their state order"); JAGE_FIELD(weather_cover).inspector("foldout=Visibility").doc("keeps rain and lying snow off the place under it: Auto (when it casts shadows), On (without a shadow too), Off (never) or Only (an unseen proxy: it covers and is not drawn)"); }
using SpriteRenderer = jage::renderer::SpriteRenderer;
using SpriteDrawMode = jage::renderer::SpriteDrawMode;
using SpriteSortPoint = jage::renderer::SpriteSortPoint;
using SpriteMaskInteraction = jage::renderer::SpriteMaskInteraction;
JAGE_ENUM(SpriteDrawMode, {"Simple", 0}, {"Sliced", 1}, {"Tiled", 2});
JAGE_ENUM(SpriteSortPoint, {"Center", 0}, {"Pivot", 1});
JAGE_ENUM(SpriteMaskInteraction, {"None", 0}, {"VisibleInsideMask", 1}, {"VisibleOutsideMask", 2});
JAGE_SCHEMA_IMPL(SpriteRenderer, 1, true) { JAGE_FIELD(sprite).doc("sprite sub-asset of a texture in sprite mode, or a Single texture"); JAGE_FIELD(color).range(0, 1).doc("tint: sRGB as authored, alpha linear"); JAGE_FIELD(flip_x).doc("mirror about the pivot along x"); JAGE_FIELD(flip_y).doc("mirror about the pivot along y"); JAGE_FIELD(draw_mode).doc("Simple: the sprite's own size; Sliced and Tiled draw at size"); JAGE_FIELD(size).min(0).doc("Sliced and Tiled: the drawn size in units"); JAGE_FIELD(sorting_layer).choices("sorting_layers").doc("sorting layer id; acts on transparent materials"); JAGE_FIELD(order_in_layer).doc("order within the sorting layer; acts on transparent materials"); JAGE_FIELD(sort_point).doc("the point the transparent order measures: the sprite's centre or its pivot"); JAGE_FIELD(mask_interaction).doc("drawn inside or outside sprite masks, or regardless"); JAGE_FIELD(material).doc("a JAGE/Sprite-Unlit material; none: the built-in one"); JAGE_FIELD(layers).mask_of("render_layers").doc("render layer mask"); }
using SpriteMask = jage::renderer::SpriteMask;
JAGE_SCHEMA_IMPL(SpriteMask, 1, true) { JAGE_FIELD(sprite).doc("the sprite whose alpha is the mask"); JAGE_FIELD(alpha_cutoff).range(0, 1).doc("texels of alpha below it are outside the mask"); JAGE_FIELD(custom_range).doc("false: the mask covers its sorting group, or every unit of the camera; true: the units after the back key up to the front key"); JAGE_FIELD(front_sorting_layer).choices("sorting_layers").doc("custom range: the front key's sorting layer id, inclusive"); JAGE_FIELD(front_order).doc("custom range: the front key's order in layer, inclusive"); JAGE_FIELD(back_sorting_layer).choices("sorting_layers").doc("custom range: the back key's sorting layer id, exclusive"); JAGE_FIELD(back_order).doc("custom range: the back key's order in layer, exclusive"); JAGE_FIELD(sort_point).doc("the point the transparent order measures: the mask's centre or its pivot"); JAGE_FIELD(layers).mask_of("render_layers").doc("render layer mask"); }
using SortingGroup = jage::renderer::SortingGroup;
JAGE_SCHEMA_IMPL(SortingGroup, 1, true) { JAGE_FIELD(sorting_layer).choices("sorting_layers").doc("sorting layer id of the group as one unit"); JAGE_FIELD(order_in_layer).doc("order of the group within its sorting layer"); JAGE_FIELD(sort_at_root).doc("the group sorts in the camera's root list, not in an enclosing group's"); }
using Impostor = jage::renderer::Impostor;
using ImpostorLayout = jage::assets::ImpostorLayout;
JAGE_ENUM(ImpostorLayout, {"Hemisphere", 0}, {"Sphere", 1});
JAGE_SCHEMA_IMPL(Impostor, 1, true) { JAGE_FIELD(layout).doc("Hemisphere: views from above the horizon (vegetation, props on the ground); Sphere: every direction"); JAGE_FIELD(screen_fraction).range(0, 1).doc("the impostor draws in place of the mesh, whatever LOD, below this fraction of the screen (the bounding sphere's radius over half the view height; beside a LodGroup the group's height, for all of its parts)"); JAGE_FIELD(frames).range(0, 32).doc("frames per side of the view grid; 0: the profile's impostor_frames"); JAGE_FIELD(frame_size).range(0, 1024).doc("texels per frame side, a power of two; 0: the profile's impostor_frame_size"); }
using OcclusionCell = jage::renderer::OcclusionCell;
using OcclusionPortal = jage::renderer::OcclusionPortal;
JAGE_SCHEMA_IMPL(OcclusionCell, 1, true) { JAGE_FIELD(half_extents).range(0, 100000).doc("half the box's size along the entity's axes: what lies wholly inside draws only while the portal walk reaches the cell through open portals"); }
JAGE_SCHEMA_IMPL(OcclusionPortal, 1, true) {
    JAGE_FIELD(points).doc("the opening in the entity's x-y plane: two points are a rectangle's corners, three to eight a convex polygon; it joins the cells on its two sides, or a cell and the outside");
    JAGE_FIELD(open).doc("the portal walk passes it: a closed door hides the cell behind it in the same frame");
    JAGE_FIELD(sunlight_passes).inspector("label=Sunlight passes").doc("an open portal lets direct sun through, even behind the camera. Turn off only where a bend blocks the sun all day");
}
// Version 1 held the intensity in the shaders' units at a camera exposure of 1: lux and candela at the reference exposure EV100 15.
JAGE_MIGRATION(Light, 1)(jage::core::json::Value& v) {
    const jage::core::json::Value* old = v.find("intensity");
    const double value = old != nullptr && old->is_number() ? old->as_double() : 1.0;
    v.set("intensity", jage::core::json::Value(value * jage::renderer::kReferenceIlluminance));
    v.set("unit", jage::core::json::Value(std::string("Candela")));
}
using Light2D = jage::renderer::Light2D;
using Occluder2D = jage::renderer::Occluder2D;
JAGE_SCHEMA_IMPL(Light2D, 1, true) {
    JAGE_FIELD(kind);
    JAGE_FIELD(color).range(0, 1).doc("linear light colour");
    JAGE_FIELD(intensity).min(0).doc("light multiplier");
    JAGE_FIELD(range).min(0.001).doc("radius or directional shadow reach in world units");
    JAGE_FIELD(height).min(0.001).doc("source height above the sprite plane");
    JAGE_FIELD(direction).doc("local direction of the rays");
    JAGE_FIELD(cone).range(1, 179).doc("full spot angle in degrees");
    JAGE_FIELD(softness).min(0).doc("emitter radius in world units, zero for hard edges");
    JAGE_FIELD(layers).mask_of("render_layers");
    JAGE_FIELD(shadows);
}
JAGE_SCHEMA_IMPL(Occluder2D, 1, true) {
    JAGE_FIELD(a).doc("start of the two-sided local shadow edge");
    JAGE_FIELD(b).doc("end of the two-sided local shadow edge");
    JAGE_FIELD(layers).mask_of("render_layers");
}

JAGE_SCHEMA_IMPL(Light, 2, true) { JAGE_FIELD(kind); JAGE_FIELD(color); JAGE_FIELD(intensity).range(0, 1e11).doc("directional: lux; point and spot: candela or lumen by unit"); JAGE_FIELD(unit).shown_when("kind=Point|Spot").doc("a point or spot light's intensity unit: Candela or Lumen (lumen over 4 pi is its candela)"); JAGE_FIELD(range).shown_when("kind=Point|Spot").range(0, 10000); JAGE_FIELD(spot_angle).shown_when("kind=Spot").range(1, 179); JAGE_FIELD(spot_blend).shown_when("kind=Spot").range(0, 1); JAGE_FIELD(layers).mask_of("render_layers"); JAGE_FIELD(shadows).inspector("foldout=Shadows"); JAGE_FIELD(soft_shadows).inspector("foldout=Shadows").doc("false: hard shadows"); JAGE_FIELD(soft_shadow_quality).inspector("foldout=Shadows").range(0, 3).doc("this light's soft shadow filter: 0 the renderer setting's, 1 low, 2 medium, 3 high"); JAGE_FIELD(shadow_strength).inspector("foldout=Shadows").range(0, 1).doc("how dark the shadow is: 0 none, 1 full"); JAGE_FIELD(color_temperature).inspector("foldout=Advanced").range(0, 40000).doc("kelvin the colour is multiplied by; 0: none"); JAGE_FIELD(use_main_light_shadow).inspector("foldout=Advanced").shown_when("kind=Directional").doc("directional fill: attenuate by the main light's directional shadow map without casting own shadows"); JAGE_FIELD(source_angle).inspector("foldout=Advanced").shown_when("kind=Directional").range(0, 15).doc("directional light angular diameter in degrees for variable shadow penumbra; 0 keeps fixed filter"); JAGE_FIELD(source_radius).inspector("foldout=Advanced").shown_when("kind=Point|Spot").range(0, 10).doc("point and spot light physical radius in metres for variable shadow penumbra; 0 keeps fixed filter"); JAGE_FIELD(fog_scatter).shown_when("kind=Point|Spot").range(0, 16).doc("how much of the light the fog scatters: 1 the lamp's own light, 0 no beam and no halo"); JAGE_FIELD(cookie).shown_when("kind=Spot").doc("a texture whose red channel masks the cone: 1 lets the light through, 0 blocks it; it turns with the light and lies under its shadow"); JAGE_FIELD(cookie_size).shown_when("kind=Spot").range(0.01, 100).doc("the cookie's side over the cone's diameter: 1 fills the cone, 2 shows its middle half"); JAGE_FIELD(profile).shown_when("kind=Point|Spot").doc("an IES file: its shape scales the intensity by direction and its peak counts as 1. Candela: the intensity is the peak. Lumen: the intensity is the flux of the whole distribution. The candela the file states are not used"); }
namespace {
double ev100_of_factor(double factor) { return std::min(35.0, jage::renderer::kReferenceEv100 - jage::core::detmath::log(std::max(factor, 0x1p-20)) / jage::core::detmath::log(2.0)); }
bool ends_with(const std::string& s, std::string_view tail) { return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0; }
// Scene format 1 to 2: a prefab instance's Light/intensity and Camera/exposure overrides as Light 1 and Camera 1 migrate
void migrate_lighting_overrides(jage::core::json::Value& v) {
    if (v.type() == jage::core::json::Type::Array) { for (jage::core::json::Value& e : v.as_array()) migrate_lighting_overrides(e); return; }
    if (v.type() != jage::core::json::Type::Object) return;
    jage::core::json::Value* prefab = v.find("prefab");
    jage::core::json::Value* overrides = prefab != nullptr ? prefab->find("overrides") : nullptr;
    if (overrides != nullptr && overrides->type() == jage::core::json::Type::Object) {
        jage::core::json::Object out;
        for (auto& [path, value] : overrides->as_object()) {
            if ((path == "Light/intensity" || ends_with(path, "/Light/intensity")) && value.is_number()) {
                out.emplace_back(path, jage::core::json::Value(value.as_double() * jage::renderer::kReferenceIlluminance));
            } else if ((path == "Camera/exposure" || ends_with(path, "/Camera/exposure")) && value.is_number()) {
                const std::string base = path.substr(0, path.size() - 8);
                out.emplace_back(base + "exposure_mode", jage::core::json::Value(std::string("Fixed")));
                out.emplace_back(base + "ev100", jage::core::json::Value(ev100_of_factor(value.as_double())));
            } else {
                out.emplace_back(path, std::move(value));
            }
        }
        *overrides = jage::core::json::Value(std::move(out));
    }
    for (auto& [key, child] : v.as_object()) if (key != "prefab") migrate_lighting_overrides(child);
}
void migrate_scene_format_1(jage::core::json::Value& file, bool) { migrate_lighting_overrides(file); }
[[maybe_unused]] const bool kOverridesMigrate = (jage::scene::register_format_migration(1, &migrate_scene_format_1), true);
}  // namespace
// Version 1 scaled the scene by a factor `exposure`; the same image is a fixed EV100 of 15 - log2(exposure), 0 as 2^-20 (black).
JAGE_MIGRATION(Camera, 1)(jage::core::json::Value& v) {
    const jage::core::json::Value* old = v.find("exposure");
    const double factor = old != nullptr && old->is_number() ? old->as_double() : 1.0;
    v.erase("exposure");
    v.set("exposure_mode", jage::core::json::Value(std::string("Fixed")));
    v.set("ev100", jage::core::json::Value(ev100_of_factor(factor)));
}
JAGE_SCHEMA_IMPL(TextureStreaming, 1, true) {
    JAGE_FIELD(budget_mib).range(0, 16384).doc("MiB for mesh material mip chains on this camera. Zero disables streaming.");
    JAGE_FIELD(texels_per_pixel).range(0.25, 4).doc("Target texture texels per projected pixel of a mesh.");
    JAGE_FIELD(keep_frames).range(0, 600).doc("Frames to keep detail after a texture leaves the view.");
}
JAGE_STRUCT_IMPL(CameraEffects, 1) {
    b.doc("The effects a camera draws, all by default. The project's settings still decide what there is to draw.");
    JAGE_FIELD(shadows).doc("the shadow maps of the sun and the lamps, and the contact shadows; off, light reaches through walls");
    JAGE_FIELD(ambient_occlusion).doc("screen-space ambient occlusion");
    JAGE_FIELD(contact_shadows).doc("screen-space contact shadows");
    JAGE_FIELD(decals).doc("decal projectors, decal meshes and the decals particles leave");
    JAGE_FIELD(clouds).doc("the clouds in the picture; their shade on the surfaces stays");
    JAGE_FIELD(fog).doc("the fog, the light shafts and lamps in it, and the mist");
    JAGE_FIELD(particles).doc("particle systems and trails");
    JAGE_FIELD(precipitation).doc("the rain; the wet surfaces stay");
}
JAGE_SCHEMA_IMPL(Camera, 2, true) { b.doc("Viewpoint in JAGE's right-handed, Y-up frame (+X right, +Y up): at identity rotation the camera looks along -Z with +X right and +Y up (aim with LookRotation(position - target)); glTF and voxel models face +Z"); JAGE_FIELD(fov).shown_when("orthographic=false").range(1, 179); JAGE_FIELD(near_plane).range(0.001, 1000); JAGE_FIELD(far_plane).range(0.01, 100000); JAGE_FIELD(orthographic); JAGE_FIELD(ortho_size).shown_when("orthographic=true").range(0.01, 10000); JAGE_FIELD(layers).mask_of("render_layers"); JAGE_FIELD(priority).doc("render order, lowest first; the highest priority camera without a target texture renders the frame"); JAGE_FIELD(clear_flags).doc("Skybox (the default): the environment's sky behind the opaques; SolidColor: the clear colour"); JAGE_FIELD(clear_color).shown_when("clear_flags=SolidColor").doc("linear RGB clear colour (not sRGB), used when clear_flags is SolidColor"); JAGE_FIELD(msaa).range(1, 8).doc("samples a pixel, at most those of aa.msaa; a camera with a target texture keeps its own number where the screen takes one sample from temporal anti-aliasing, and 1 costs it the least"); JAGE_FIELD(exposure_mode).doc("Fixed: ev100; Physical: aperture, shutter and iso; Auto: metered from the frame (the exposure volumes' limits and speeds)"); JAGE_FIELD(ev100).shown_when("exposure_mode=Fixed|Auto").range(-10, 35).doc("exposure value at ISO 100 of Fixed, and where Auto starts; 15 is a sunny day"); JAGE_FIELD(aperture).shown_when("exposure_mode=Physical").range(0.7, 64).doc("f-number (Physical)"); JAGE_FIELD(shutter).shown_when("exposure_mode=Physical").range(0.00001, 30).doc("shutter time in seconds (Physical)"); JAGE_FIELD(iso).shown_when("exposure_mode=Physical").range(12, 409600).doc("sensor sensitivity (Physical)"); JAGE_FIELD(exposure_compensation).range(-15, 15).doc("stops brighter (positive) or darker, in every mode");  JAGE_FIELD(post_processing).doc("volumes apply and the post-processing stack runs (URP renderPostProcessing)"); JAGE_FIELD(dithering).doc("8-bit dithering after grading"); JAGE_FIELD(target_texture).doc("render texture the camera renders into; none: the screen"); JAGE_FIELD(viewport).doc("x, y, width, height as shares of the target, origin top-left"); JAGE_FIELD(main).doc("the camera main_camera() returns"); JAGE_FIELD(aspect).range(0, 100).doc("width over height set by code; 0: the target's"); JAGE_FIELD(lens_offset).doc("a perspective projection's off-centre terms, clip x and y per unit of depth (an AR camera's principal point, manual 15, Camera math)"); JAGE_FIELD(occlusion_culling).doc("the project's occlusion culling applies to this camera; false: it draws every renderer its frustum keeps"); JAGE_FIELD(history_epoch).doc("a change is a camera cut: the temporal anti-aliasing history of this camera starts again that frame"); JAGE_FIELD(effects).doc("the effects this camera draws; one that is off is not recorded for it"); }
using MaterialOverride = jage::renderer::MaterialOverride;
JAGE_SCHEMA_IMPL(MaterialOverride, 1, true) { JAGE_FIELD(block).doc("property block (Renderer::create_property_block) whose values override the material for this instance"); }

using RendererUserValue = jage::renderer::RendererUserValue;
using SkinnedMesh = jage::renderer::SkinnedMesh;
using SkinQuality = jage::renderer::SkinQuality;
JAGE_ENUM(SkinQuality, {"Auto", 0}, {"One", 1}, {"Two", 2}, {"Four", 4});
JAGE_SCHEMA_IMPL(SkinnedMesh, 1, true) { JAGE_FIELD(root_bone).doc("the bone the skinned bounds follow"); JAGE_FIELD(bones).doc("the bone entities in the mesh's joint order; empty: the pose of the entity's Animator"); JAGE_FIELD(quality).doc("influences per vertex: Auto (the mesh's, up to eight), One, Two or Four"); JAGE_FIELD(update_when_offscreen).doc("skin while outside every camera's view"); JAGE_FIELD(bone_frame).doc("a rotation every bone carries before its inverse bind: the half turn of meshes the content converter keeps in the FBX frame"); }
JAGE_SCHEMA_IMPL(RendererUserValue, 1, true) { JAGE_FIELD(value).doc("a value the instance's shaders read"); }
using LodLevel = jage::renderer::LodLevel;
using LodGroup = jage::renderer::LodGroup;
using LodMember = jage::renderer::LodMember;
JAGE_STRUCT_IMPL(LodLevel, 1) { JAGE_FIELD(screen_height).range(0, 1).doc("the group's relative screen height down to which the level draws"); JAGE_FIELD(fade_width).range(0, 1).doc("the far share of the level's band that cross-fades into the next level"); }
JAGE_SCHEMA_IMPL(LodGroup, 1, true) { JAGE_FIELD(size).range(0, 1000000).doc("the group's world size at scale 1"); JAGE_FIELD(reference_point).doc("the local point the camera distance is measured to"); JAGE_FIELD(cross_fade).doc("levels cross-fade over their fade widths; off: they switch"); JAGE_FIELD(animate_cross_fade).doc("every change fades over the cross-fade duration"); JAGE_FIELD(levels).doc("nearest first; below the last level's height nothing of the group draws"); }
JAGE_SCHEMA_IMPL(LodMember, 1, true) { JAGE_FIELD(group).doc("the entity with the LodGroup"); JAGE_FIELD(level).range(0, 7).doc("the level this renderer draws in"); }
using CurveKey = jage::renderer::CurveKey;
using ColorKey = jage::renderer::ColorKey;
JAGE_STRUCT_IMPL(CurveKey, 1) { JAGE_FIELD(time); JAGE_FIELD(value); JAGE_FIELD(in_tangent); JAGE_FIELD(out_tangent); }
JAGE_STRUCT_IMPL(ColorKey, 1) { JAGE_FIELD(time).range(0, 1); JAGE_FIELD(color); }

namespace jage::renderer {
namespace {
double log2_of(double x) noexcept { return core::detmath::log(x) / core::detmath::log(2.0); }
}  // namespace
double max_luminance(double ev100) noexcept { return 1.2 * core::detmath::pow(2.0, ev100); }
double ev100_from_settings(double aperture, double shutter_seconds, double iso) noexcept {
    return log2_of(aperture * aperture / std::max(shutter_seconds, 1e-9)) - log2_of(std::max(iso, 1e-6) / 100.0);
}
double ev100_for_average_luminance(double luminance) noexcept { return log2_of(std::max(luminance, 1e-9) / (0.18 * 1.2)); }
double pre_exposure(double ev100) noexcept { return core::detmath::pow(2.0, kReferenceEv100 - ev100); }
double camera_ev100(const Camera& camera) noexcept {
    const double base = camera.exposure_mode == ExposureMode::Physical ? ev100_from_settings(static_cast<double>(camera.aperture), static_cast<double>(camera.shutter), static_cast<double>(camera.iso)) : static_cast<double>(camera.ev100);
    return base - static_cast<double>(camera.exposure_compensation);
}
double light_candela(const Light& light) noexcept {
    const double v = std::max(0.0, static_cast<double>(light.intensity));
    return light.unit == LightUnit::Lumen ? v / (4.0 * 3.14159265358979323846) : v;
}
double light_profile_factor(const Light& light, double shape_integral) noexcept {
    if (light.unit != LightUnit::Lumen || !(shape_integral > 1e-9)) return 1.0;
    return 4.0 * 3.14159265358979323846 / shape_integral;
}
float light_shader_intensity(const Light& light) noexcept {
    const double v = light.kind == LightKind::Directional ? std::max(0.0, static_cast<double>(light.intensity)) : light_candela(light);
    return static_cast<float>(v / kReferenceIlluminance);
}
void set_reference_intensity(Light& light, float value) noexcept {
    light.intensity = static_cast<float>(static_cast<double>(value) * kReferenceIlluminance);
    light.unit = LightUnit::Candela;
}
void link_post_components() noexcept;
void link_renderer_components() noexcept { link_flipbooks(); link_post_components(); }
// source: cie2019, cie2020, w3c2026, own, manual 15 "Lamp colour temperature"
std::array<double, 3> correlated_color_temperature_rgb(double kelvin) noexcept {
    const auto& cct = jage::shadergraph::detail::kCct;
    const double mired = 1e6 / std::max(1e6 / cct[0].mired, kelvin);
    for (std::size_t i = 0; i + 1 < std::size(cct); ++i) {
        const auto& hi = cct[i];
        const auto& lo = cct[i + 1];
        if (mired > hi.mired || mired < lo.mired) continue;
        const double t = (hi.mired - mired) / static_cast<double>(hi.mired - lo.mired);
        return {hi.r + (lo.r - hi.r) * t, hi.g + (lo.g - hi.g) * t, hi.b + (lo.b - hi.b) * t};
    }
    const auto& last = cct[std::size(cct) - 1];
    return {last.r, last.g, last.b};
}

std::size_t material_count(const MeshRenderer& mr) noexcept { return std::max<std::size_t>(1, mr.materials.size()); }
std::uint64_t material_of(const MeshRenderer& mr, std::size_t slot) noexcept {
    if (slot == 0) return mr.material.id;
    return slot < mr.materials.size() ? mr.materials[slot].id : 0;
}

}  // namespace jage::renderer
