// source: own, manual 15 "Materials and shaders"

// Material properties, their file representation and the records shaders read.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#include "jage/assets/image.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/saturate.hpp"

#include "jage/renderer/environment.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/skin.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/core/detmath.hpp"
#include "jage/schema/schema.hpp"

#include "material_slots.hpp"

using SurfaceType = jage::renderer::SurfaceType;
using BlendMode = jage::renderer::BlendMode;
using RenderFace = jage::renderer::RenderFace;
using WorkflowMode = jage::renderer::WorkflowMode;
using SmoothnessChannel = jage::renderer::SmoothnessChannel;
using ParticleColorMode = jage::renderer::ParticleColorMode;
using TerrainSmoothnessSource = jage::renderer::TerrainSmoothnessSource;
using StencilCompare = jage::renderer::StencilCompare;
using StencilOp = jage::renderer::StencilOp;
using StochasticRotation = jage::renderer::StochasticRotation;
using StochasticSampling = jage::renderer::StochasticSettings;
JAGE_ENUM(SurfaceType, {"opaque", 0}, {"transparent", 1});
JAGE_ENUM(BlendMode, {"alpha", 0}, {"premultiply", 1}, {"additive", 2}, {"multiply", 3});
JAGE_ENUM(RenderFace, {"both", 0}, {"back", 1}, {"front", 2});
JAGE_ENUM(WorkflowMode, {"specular", 0}, {"metallic", 1});
JAGE_ENUM(SmoothnessChannel, {"specular_metallic_alpha", 0}, {"albedo_alpha", 1});
JAGE_ENUM(ParticleColorMode, {"multiply", 0}, {"additive", 1}, {"subtractive", 2}, {"overlay", 3}, {"color", 4}, {"difference", 5});
JAGE_ENUM(TerrainSmoothnessSource, {"constant_times_diffuse_alpha", 0}, {"diffuse_alpha", 1}, {"constant", 2});
JAGE_ENUM(StencilCompare, {"disabled", 0}, {"never", 1}, {"less", 2}, {"equal", 3}, {"less_equal", 4}, {"greater", 5}, {"not_equal", 6}, {"greater_equal", 7}, {"always", 8});
JAGE_ENUM(StencilOp, {"keep", 0}, {"zero", 1}, {"replace", 2}, {"inc_clamp", 3}, {"dec_clamp", 4}, {"invert", 5}, {"inc_wrap", 6}, {"dec_wrap", 7});
JAGE_ENUM(StochasticRotation, {"free", 0}, {"quarter", 1}, {"none", 2});
JAGE_STRUCT_IMPL(StochasticSampling, 1) {
    using T = StochasticSampling;
    b.field("enabled", &T::enabled).doc("the maps read through Voronoi cells each with a random offset and rotation, blended around the map's mean, against visible tiling (manual 15, \"Stochastic sampling\")");
    b.field("rotation", &T::rotation).doc("the cells' rotation: free (any angle), quarter (quarter turns, for 4-fold symmetric tiles and paving) or none (bricks, baked light)");
    b.field("band", &T::band).range(0, 1).doc("width of the band along a cell border where the cells blend, in cell units");
    b.field("jitter", &T::jitter).range(0, 1).doc("how far a cell's feature point strays from the cell centre (0: a square grid); above 0.85 it draws as 0.85, the most at which the shader's 3 x 3 search still finds the four nearest points");
    b.field("scale", &T::scale).range(0.0625, 15.9375).doc("texture repeats one cell spans");
}

using UrpSurfaceMaterial = jage::renderer::SurfaceMaterialProperties;
using UrpParticleMaterial = jage::renderer::ParticleMaterialProperties;
using UrpTerrainLayer = jage::renderer::TerrainLayerProperties;
using UrpTerrainMaterial = jage::renderer::TerrainMaterialProperties;
JAGE_STRUCT_IMPL(UrpSurfaceMaterial, 1) {
    using T = UrpSurfaceMaterial;
    b.field("_BaseColor", &T::base_color).doc("base colour (linear), every shader");
    b.field("_EmissionColor", &T::emission_color).doc("emission (HDR, linear); Lit, Complex Lit, Simple Lit, Baked Lit, Unlit");
    b.field("_SpecColor", &T::spec_color).doc("specular colour: Lit and Complex Lit specular workflow, Simple Lit (its alpha is the smoothness)");
    b.field("_Metallic", &T::metallic).range(0, 1).doc("Lit, Complex Lit metallic workflow");
    b.field("_Smoothness", &T::smoothness).range(0, 1).doc("Lit, Complex Lit, Simple Lit");
    b.field("_OcclusionStrength", &T::occlusion_strength).range(0, 1).doc("Lit, Complex Lit");
    b.field("_BumpScale", &T::bump_scale).doc("normal map strength");
    b.field("_Cutoff", &T::cutoff).range(0, 1).doc("alpha clip threshold");
    b.field("_AlphaClip", &T::alpha_clip).doc("alpha clipping (_ALPHATEST_ON)");
    b.field("_AlphaToMask", &T::alpha_to_mask).doc("Opaque Lit cutouts: cover samples by alpha above one sample. One sample uses _Cutoff.");
    b.field("_WorkflowMode", &T::workflow).doc("Lit, Complex Lit: metallic or specular (_SPECULAR_SETUP)");
    b.field("_Surface", &T::surface).doc("opaque or transparent");
    b.field("_Blend", &T::blend).doc("transparent blending: alpha, premultiply, additive, multiply");
    b.field("_BlendModePreserveSpecular", &T::preserve_specular).doc("Lit, Complex Lit, Simple Lit (Unlit and Baked Lit have no such property): transparent alpha and additive keep the specular unfaded by alpha (_ALPHAPREMULTIPLY_ON)");
    b.field("_Cull", &T::cull).doc("render face: front, back or both");
    b.field("_BaseMap_ST", &T::base_map_st).doc("base map tiling (xy) and offset (zw); every map of the shader uses it");
    b.field("_SmoothnessTextureChannel", &T::smoothness_channel).doc("Lit, Complex Lit (opaque): smoothness from the metallic or specular map's alpha or the base map's alpha");
    b.field("_SpecularHighlights", &T::specular_highlights).doc("direct specular highlights (Simple Lit: the specular map or colour)");
    b.field("_EnvironmentReflections", &T::environment_reflections).doc("Lit, Complex Lit: glossy environment reflections");
    b.field("_ReceiveShadows", &T::receive_shadows).doc("receives shadows (_RECEIVE_SHADOWS_OFF when off)");
    b.field("_Parallax", &T::parallax).range(0, 0.08).doc("Lit, Complex Lit: height map scale (_ParallaxMap; URP's slider 0.005 to 0.08)");
    b.field("_FlipBackNormals", &T::flip_back_normals).doc("Lit family, double sided: a back face shades with the flipped normal (the default); off keeps the front normal");
    b.field("_AlphaGradient", &T::alpha_gradient).doc("Lit family: the alpha is multiplied by a gradient along v of uv channel 0 (a glow that fades with height); transparent surfaces show it");
    b.field("_AlphaAtV0", &T::alpha_at_v0).range(0, 1).doc("_AlphaGradient: the gradient's value at v 0 (the top of the texture space)");
    b.field("_AlphaAtV1", &T::alpha_at_v1).range(0, 1).doc("_AlphaGradient: the gradient's value at v 1");
    b.field("_AlphaGradientScale", &T::alpha_gradient_scale).range(0, 10).doc("_AlphaGradient: the gradient's scale, the product clamped to 0 to 1");
    b.field("_ParallaxBias", &T::parallax_bias).range(0, 2).doc("Lit, Complex Lit: the bias added to the view's z in the parallax step (1 keeps the offset within the height)");
    b.field("_ParallaxSurface", &T::parallax_surface).range(0, 1).doc("Lit, Complex Lit: the height that lies on the mesh; what is higher comes forward, what is lower sinks in");
    b.field("_ParallaxRatio", &T::parallax_ratio).min(0).doc("Lit, Complex Lit: the width of the texture's tile divided by its height, so a long tile shifts by the same metres both ways");
    b.field("_HeightFromMask", &T::height_from_mask).doc("Lit, Complex Lit: the height is the blue channel of _MetallicGlossMap and _ParallaxMap is not read (metallic workflow)");
    b.field("_DetailAlbedoMapScale", &T::detail_albedo_scale).range(0, 2).doc("Lit, Complex Lit: detail albedo strength (_DETAIL_SCALED when not 1)");
    b.field("_DetailNormalMapScale", &T::detail_normal_scale).range(0, 2).doc("Lit, Complex Lit: detail normal strength");
    b.field("_DetailAlbedoMap_ST", &T::detail_albedo_map_st).doc("Lit, Complex Lit: detail maps tiling and offset (on top of _BaseMap_ST)");
    b.field("_ClearCoat", &T::clear_coat).doc("Complex Lit: clear coat (_CLEARCOAT, _CLEARCOATMAP with a map)");
    b.field("_ClearCoatMask", &T::clear_coat_mask).range(0, 1).doc("Complex Lit: clear coat amount (times the map's red channel)");
    b.field("_ClearCoatSmoothness", &T::clear_coat_smoothness).range(0, 1).doc("Complex Lit: clear coat smoothness (times the map's green channel)");
    b.field("_ToonSteps", &T::toon_steps).range(0, 16).doc("Toon: lighting ramp steps (0: 3)");
    b.field("_OutlineWidth", &T::outline_width).range(0, 1).doc("Toon: inverted hull outline width in object units (0: none)");
    b.field("_VertexTint", &T::vertex_tint).doc("Lit family: the vertex colour tints the albedo, lerp(1, colour.rgb, colour.a) (a palette material)");
    b.field("_DepthNormals", &T::depth_normals).doc("Lit family: draws in the depth-normals prepass; off keeps it out, so ambient occlusion and decals do not see it");
    b.field("_UserValueFade", &T::user_value_fade).doc("Lit family: the renderer's user value dissolves it in a 4 x 4 dither in every pass, bit 31 fading, bits 0 to 7 the share shown");
    b.field("_WorldGrade", &T::world_grade).doc("Lit family: the colour takes the grade of the globals _HcGroundGrade (rendering layer 8) or _HcTrackGrade (layer 9) when its z is on: luma towards the colour by y, times x");
    b.field("_GroundSplat", &T::ground_splat).doc("Lit: the albedo is the ground painted from four global layers (_PtSandMap, _PtGrassMap, _PtJungleMap, _PtRockMap with their colours) by the vertex's splat weights in uv channel 3, drawn by Lit/GroundSplat");
    b.field("_WaterlineShadow", &T::waterline_shadow).doc("Lit family: a surface below the water plane (world y under -0.05) takes the main light's shadow where the view ray crosses y 0, none with the camera below it");
    b.field("_WindSway", &T::wind_sway).range(0, 10).doc("Lit family: metres the top of the mesh sways on the GPU in every pass, times speed / (speed + 10) of the wind in m/s (manual 15, \"Wind sway\"); 0 keeps it still");
    b.field("_WindFrequency", &T::wind_frequency).range(0, 4).doc("_WindSway: the sway's cycles per second");
    b.field("_WindHeight", &T::wind_height).range(0.001, 1000).doc("_WindSway: the height above the object's pivot, in object units, at which the sway is whole; it grows with the square of the height, nothing below the pivot moves");
    b.field("_Stochastic", &T::stochastic).doc("Lit family and Lit/GroundSplat: the base, normal, metallic-gloss, occlusion and emission maps (the ground's layers) read through Voronoi cells against visible tiling (manual 15, \"Stochastic sampling\")");
    b.field("stencil_compare", &T::stencil_compare).doc("stencil comparison function; disabled turns stencil off");
    b.field("stencil_ref", &T::stencil_ref).range(0, 255).doc("stencil reference value (0 to 255)");
    b.field("stencil_read_mask", &T::stencil_read_mask).range(0, 255).doc("stencil read mask (0 to 255)");
    b.field("stencil_write_mask", &T::stencil_write_mask).range(0, 255).doc("stencil write mask (0 to 255)");
    b.field("stencil_pass", &T::stencil_pass).doc("stencil operation when stencil and depth pass");
    b.field("stencil_fail", &T::stencil_fail).doc("stencil operation when stencil fails");
    b.field("stencil_depth_fail", &T::stencil_depth_fail).doc("stencil operation when stencil passes and depth fails");
    b.field("skin", &T::skin).group("Skin").doc("Lit: subsurface scattering, transmission and two-lobe skin specular (manual 15, \"Skin shading\")");
    b.field("diffusion_profile", &T::diffusion_profile).group("Skin").doc("diffusion profile asset path (profiles/<name>.diffusion.json)");
    b.field("thickness_map", &T::thickness_map).group("Skin").doc("thickness texture path for backlit transmission (red channel; 1 without a map)");
    b.field("skin_lobe_sharp", &T::skin_lobe_sharp).range(0.05, 4).group("Skin").doc("roughness multiplier of skin sharp specular lobe");
    b.field("skin_lobe_broad", &T::skin_lobe_broad).range(0.05, 4).group("Skin").doc("roughness multiplier of skin broad specular lobe");
    b.field("skin_lobe_mix", &T::skin_lobe_mix).range(0, 1).group("Skin").doc("share of skin sharp specular lobe (1 minus it is the broad lobe share)");
}
JAGE_STRUCT_IMPL(UrpParticleMaterial, 1) {
    using T = UrpParticleMaterial;
    b.field("_BaseColor", &T::base_color).doc("base colour (linear), multiplied with the particle colour by _ColorMode");
    b.field("_EmissionColor", &T::emission_color).doc("emission (HDR, linear); Particles Lit, Simple Lit, Unlit");
    b.field("_SpecColor", &T::spec_color).doc("Particles Simple Lit: specular colour (its alpha is the smoothness)");
    b.field("_Metallic", &T::metallic).range(0, 1).doc("Particles Lit");
    b.field("_Smoothness", &T::smoothness).range(0, 1).doc("Particles Lit, Particles Simple Lit");
    b.field("_BumpScale", &T::bump_scale).doc("Particles Lit: normal map strength");
    b.field("_Cutoff", &T::cutoff).range(0, 1).doc("alpha clip threshold");
    b.field("_AlphaClip", &T::alpha_clip).doc("alpha clipping (_ALPHATEST_ON)");
    b.field("_Surface", &T::surface).doc("opaque or transparent");
    b.field("_Blend", &T::blend).doc("transparent blending: alpha, premultiply, additive, multiply");
    b.field("_BlendModePreserveSpecular", &T::preserve_specular).doc("Particles Lit only (Particles Simple Lit and Unlit have no such property): transparent alpha and additive, _ALPHAPREMULTIPLY_ON");
    b.field("_Cull", &T::cull).doc("render face: front, back or both");
    b.field("_ReceiveShadows", &T::receive_shadows).doc("Particles Lit, Particles Simple Lit");
    b.field("_SmoothnessSource", &T::smoothness_source).doc("Particles Simple Lit: smoothness from the specular map's alpha or the base alpha (_GLOSSINESS_FROM_BASE_ALPHA, opaque only)");
    b.field("_SpecularHighlights", &T::specular_highlights).doc("Particles Simple Lit: specular from _SpecGlossMap or _SpecColor");
    b.field("_ColorMode", &T::color_mode).doc("how the particle colour mixes with the base colour, channel by channel");
    b.field("_FlipbookBlending", &T::flipbook_blending).doc("blend two flipbook frames (UV2 and AnimBlend vertex streams)");
    b.field("_SoftParticlesEnabled", &T::soft_particles).doc("transparent: fade where the particle meets opaque geometry (needs the depth texture)");
    b.field("_SoftParticlesNearFadeDistance", &T::soft_particles_near).min(0).doc("soft particles: distance from the geometry where the fade starts");
    b.field("_SoftParticlesFarFadeDistance", &T::soft_particles_far).min(0).doc("soft particles: distance where the particle is fully visible");
    b.field("_CameraFadingEnabled", &T::camera_fading).doc("transparent: fade near the camera");
    b.field("_CameraNearFadeDistance", &T::camera_near).min(0).doc("camera fading: invisible up to this distance");
    b.field("_CameraFarFadeDistance", &T::camera_far).min(0).doc("camera fading: fully visible from this distance");
    b.field("_DistortionEnabled", &T::distortion).doc("transparent: distort what is behind through the normal map (needs the opaque texture)");
    b.field("_DistortionStrength", &T::distortion_strength).doc("how far the normal map shifts what is behind, in render pixels; a negative value shifts the other way");
    b.field("_DistortionBlend", &T::distortion_blend).range(0, 1).doc("distortion: share of the shifted picture in the particle's colour, 0 the base colour alone, 1 the picture alone");
    b.field("_SixWay", &T::six_way).doc("Particles Lit: shade smoke from six baked directional lightmaps (_PositiveLightmap, _NegativeLightmap)");
    b.field("_SixWayAbsorption", &T::six_way_absorption).range(0, 1).doc("Particles Lit six-way mode: chromatic multi-scatter absorption in shadowed smoke");
    b.field("_SixWayAmbient", &T::six_way_ambient).range(0, 4).doc("Particles Lit six-way mode: indirect sky ambient lighting scale");
}
JAGE_STRUCT_IMPL(UrpTerrainLayer, 1) {
    using T = UrpTerrainLayer;
    b.field("m_TileSize", &T::tile_size).doc("world size of one tile of the layer's textures");
    b.field("m_TileOffset", &T::tile_offset).doc("tile offset in world units");
    b.field("m_Specular", &T::specular).doc("terrain layer specular (kept for round trips; the shader does not read it)");
    b.field("m_Metallic", &T::metallic).range(0, 1);
    b.field("m_Smoothness", &T::smoothness).range(0, 1);
    b.field("m_NormalScale", &T::normal_scale);
    b.field("m_DiffuseRemapMin", &T::diffuse_remap_min).doc("w: 1 opacity as density (with four layers or fewer)");
    b.field("m_DiffuseRemapMax", &T::diffuse_remap_max).doc("rgb: the diffuse tint");
    b.field("m_MaskMapRemapMin", &T::mask_map_remap_min).doc("mask map channels: metallic, occlusion, height, smoothness");
    b.field("m_MaskMapRemapMax", &T::mask_map_remap_max);
    b.field("m_SmoothnessSource", &T::smoothness_source).doc("constant times diffuse alpha, diffuse alpha, or constant");
    b.field("sampler_layer", &T::sampler_layer).range(-1, 255).doc("the layer whose textures' sampler states this layer samples with (-1: its own; 0: the first layer's, for a terrain whose layers share one sampler)");
    b.field("specular_off", &T::specular_off).doc("suppress direct F0 and environment specular on this layer");
    b.field("stochastic", &T::stochastic).doc("with the material's _Stochastic on: this layer reads through the cells (off for bricks or baked light)");
}
JAGE_STRUCT_IMPL(UrpTerrainMaterial, 1) {
    using T = UrpTerrainMaterial;
    b.field("_EnableHeightBlend", &T::enable_height_blend).doc("blend layers by the mask maps' height (four layers or fewer, _TERRAIN_BLEND_HEIGHT)");
    b.field("_HeightTransition", &T::height_transition).range(0, 1).doc("height blend transition");
    b.field("_EnableInstancedPerPixelNormal", &T::instanced_per_pixel_normal).doc("per-pixel normals of an instanced heightmap terrain (the terrain system); a mesh terrain shades with its vertex normals");
    b.field("_BaseColor", &T::base_color).doc("base colour of Terrain Lit (kept for round trips; the shader does not read it)");
    b.field("basemap_distance", &T::basemap_distance).min(0).doc("the base map distance: beyond it the baked base map replaces the layers (_TerrainBasemapDistance)");
    b.field("basemap_resolution", &T::basemap_resolution).range(16, 4096).doc("size of the baked base map");
    b.field("terrain_size", &T::terrain_size).doc("the terrain's size in x and z: the layers' tile sizes are in these units over the terrain's uv");
    b.field("_Stochastic", &T::stochastic).doc("the layers read through Voronoi cells in the repeats of layer 0 (manual 15, \"Stochastic sampling\"), drawn by JAGE/TerrainLit's cells form");
    b.field("layers", &T::layers).doc("the terrain layers in splat order (control map channels r, g, b, a of _Control, then _Control1, ...)");
}
using DecalMeshBiasType = jage::renderer::DecalMeshBiasType;
JAGE_ENUM(DecalMeshBiasType, {"depth_bias", 0}, {"view_bias", 1});
using UrpDecalMaterial = jage::renderer::DecalMaterialProperties;
JAGE_STRUCT_IMPL(UrpDecalMaterial, 1) {
    using T = UrpDecalMaterial;
    b.field("Normal_Blend", &T::normal_blend).range(0, 1).doc("the decal normal's share where affectsNormalBlend is on (URP's prebuilt decal: 0.5)");
    b.field("_DrawOrder", &T::draw_order).doc("priority: decals with a higher value draw on top; equal values by material, then entity");
    b.field("_DecalMeshBiasType", &T::mesh_bias_type).doc("decal meshes: depth_bias or view_bias");
    b.field("_DecalMeshDepthBias", &T::mesh_depth_bias).doc("decal meshes: clip-space depth offset, negative towards the camera");
    b.field("_DecalMeshViewBias", &T::mesh_view_bias).doc("decal meshes: metres along the view ray, positive towards the camera");
    b.field("affectsAlbedo", &T::affects_albedo).doc("Affect BaseColor: the decal colours the surface (and covers its emission)");
    b.field("affectsNormal", &T::affects_normal).doc("Affect Normal: the decal's normal (Normal_Map) reaches the surface");
    b.field("affectsNormalBlend", &T::affects_normal_blend).doc("Blend: the decal normal blends by its alpha and Normal_Blend; off overrides the normal wherever the decal projects");
    b.field("affectsMAOS", &T::affects_maos).doc("Affect MAOS: metallic, ambient occlusion and smoothness");
    b.field("affectsEmission", &T::affects_emission).doc("Affect Emission: the decal adds _EmissionColor times Emission_Map");
    b.field("angleFade", &T::angle_fade).doc("Angle Fade: the projector's start and end angle fade apply");
    b.field("_BaseColor", &T::base_color).doc("tint of Base_Map (linear); its alpha multiplies the decal's alpha");
    b.field("_NormalScale", &T::normal_scale).range(0, 8).doc("Normal_Map strength");
    b.field("_Metallic", &T::metallic).range(0, 1).doc("metallic (times Mask_Map's red)");
    b.field("_AmbientOcclusion", &T::ambient_occlusion).range(0, 1).doc("ambient occlusion (times Mask_Map's green)");
    b.field("_Smoothness", &T::smoothness).range(0, 1).doc("smoothness (times Mask_Map's alpha)");
    b.field("_MAOSOpacity", &T::maos_opacity).range(0, 1).doc("MAOS Alpha: the decal's alpha times this");
    b.field("_EmissionColor", &T::emission_color).doc("emission (HDR, linear), times Emission_Map");
}

// ---- JAGE/Water ----
using JageWaterMaterial = jage::renderer::WaterSurfaceProperties;
using WaterSurfaceKind = jage::renderer::WaterSurfaceKind;
JAGE_ENUM(WaterSurfaceKind, {"Ocean", 0}, {"Lake", 1}, {"River", 2});
JAGE_STRUCT_IMPL(JageWaterMaterial, 1) {
    using T = JageWaterMaterial;
    b.doc("JAGE/Water: the water material of the ocean, lakes and rivers; the waves come from the ocean's FFT cascades");
    b.field("_Kind", &T::kind).doc("Ocean: the camera-centred grid displaced by the cascades; Lake: a still surface with the small cascades' ripples; River: ripples advected along the mesh's v coordinate");
    b.field("_DeepColor", &T::deep_color).doc("colour of deep water looking down (linear)");
    b.field("_ScatterColor", &T::scatter_color).doc("light scattered inside the wave crests towards the viewer (linear)");
    b.field("_ShallowColor", &T::shallow_color).doc("tint of the refracted ground in shallow water (linear)");
    b.field("_FoamColor", &T::foam_color).doc("whitecap and shore foam colour (linear)");
    b.field("_Roughness", &T::roughness).range(0.02, 0.5).doc("perceptual roughness of the surface between the waves");
    b.field("_Clarity", &T::clarity).range(0.1, 100).doc("metres of water through which the ground stays visible");
    b.field("_Refraction", &T::refraction).range(0, 2).doc("screen offset of the refracted ground by the surface normal");
    b.field("_ShoreFade", &T::shore_fade).range(0, 10).doc("water depth in metres over which the surface fades in at the shore");
    b.field("_Foam", &T::foam).range(0, 4).doc("whitecap and shore foam amount");
    b.field("_Scatter", &T::scatter).range(0, 4).doc("strength of the light scattered in the crests");
    b.field("_NormalStrength", &T::normal_strength).range(0, 4).doc("scale of the small cascades' slopes on lakes and rivers");
    b.field("_FlowSpeed", &T::flow_speed).range(0, 20).doc("River: metres per second along the mesh's v coordinate; Lake: along _Flow");
    b.field("_FlowCycle", &T::flow_cycle).range(0.5, 60).doc("seconds of one flow phase (two phases cross-fade)");
    b.field("_Flow", &T::flow).doc("Lake: the surface's drift direction (xz); River: the drift of the lake its banks meet (m/s), set by the water renderer");
    b.field("_FlowField", &T::flow_field).min(0).doc("Lake, River: the bindless index of the flow field the water renderer uploads (water::set_flow_field), 0 none");
    b.field("_FlowRect", &T::flow_rect).doc("the flow field's world rectangle: least x and z, one over its size in x and z");
    b.field("_FlowRotation", &T::flow_rotation).doc("the rotation from the current origin to the flow grid");
    b.field("_FlowTexel", &T::flow_texel).doc("half a texel of the flow field in u and v");
    b.field("_FlowImpact", &T::flow_impact).doc("the current has a white water mask at drops");
    b.field("_FlowFoam", &T::flow_foam).range(0, 4).doc("foam where the flow field is fast or turbulent");
    b.field("_FlowStreaks", &T::flow_streaks).range(0, 4).doc("streak lines along the flow field's stream");
    b.field("_WakeField", &T::wake_field).range(0, 1).doc("1: the frame binds a wake field, the program variant that reads it (set by the water renderer)");
    b.field("_SurfaceDetail", &T::surface_detail).range(1, 2).doc("the surface detail the program variant draws: 1 Low (the flow field read at the vertices, one wake level), 2 Full");
    b.field("_DryVolumes", &T::dry_volumes).range(0, 2).doc("1 beside dry sea volumes, 2 beside hulls (manual 37, \"Dry volumes\"; set by the water renderer)");
    b.field("_Detail", &T::detail).range(0, 2).doc("Lake, River: the fine ripple band read from the smallest cascade at two smaller tiles, faded by the pixel's footprint; 0 none");
    b.field("_WakeSlope", &T::wake_slope).range(0, 4).doc("gain on the wake field's wave slopes (manual 37, \"Wakes\"); 1 as the wake computes them");
    b.field("_WakeFoam", &T::wake_foam).range(0, 4).doc("gain on the wake field's foam; 1 as the wake computes it");
    b.field("_SurfHeight", &T::surf_height).range(0, 10).doc("shore surf (manual 37, \"Shore surf\"): metres of the breaking wave that runs up the beach; 0 none");
    b.field("_SurfWavelength", &T::surf_wavelength).range(2, 500).doc("shore surf: metres between crests offshore of the breaking band");
    b.field("_SurfSpeed", &T::surf_speed).range(0.5, 40).doc("shore surf: metres per second of the crests offshore of the band");
    b.field("_SurfBand", &T::surf_band).range(0.5, 500).doc("shore surf: metres of the breaking band seaward of the still-water line");
    b.field("_SurfReach", &T::surf_reach).range(0, 200).doc("shore surf: metres up the beach the longest swash runs");
    b.field("_SurfFoam", &T::surf_foam).range(0, 4).doc("shore surf: gain on the band's foam");
    b.field("_SurfVariation", &T::surf_variation).range(0, 1).doc("shore surf: how much height and arrival vary from wave to wave; 0 every wave the same");
    b.field("_SurfBreakup", &T::surf_breakup).range(0, 1).doc("shore surf: how far the foam breaks up along the crests and into patches; 0 closed bands");
    b.field("_SurfChannels", &T::surf_channels).range(0, 1).doc("shore surf: how far the sheet drains back in channels, each wave at its own pace; 0 one even sheet");
    b.field("_SurfDrying", &T::surf_drying).range(0, 15).doc("shore surf: seconds the wet sand dries in; 0 by the waves' period");
    b.field("_Caustics", &T::caustics).range(0, 1).doc("underwater (manual 37, \"Under water\"): the light the waves focus on the ground under them; 0 none");
    b.field("_Shafts", &T::shafts).range(0, 1).doc("underwater: the shafts of sunlight a camera in the water sees, at full surface detail; 0 none");
    b.field("_Distortion", &T::distortion).range(0, 1).doc("underwater: how far the picture of a camera in the water sways; 0 still");
    b.field("_View", &T::view).range(0, 3).doc("what the program variant draws, set by the water renderer: 0 the surface from above, 1 the medium in front of a camera in the water, 2 the surface from below, 3 the line across the lens");
    b.field("_RippleScale", &T::ripple_scale).range(1, 8).doc("Lake, River: the ripples this many times shorter than the world's, a whole number; 1 the world's");
    b.field("_RippleEdge", &T::ripple_edge).range(0, 1000).doc("Lake: the band in the box's units inside the stretches of its sides another body meets, over which its own ripples blend in from the world's; set by the water renderer; 0 none");
    b.field("_RippleHalf", &T::ripple_half).doc("Lake: its half size in x and z, set by the water renderer");
    b.field("_RippleSides", &T::ripple_sides).doc("Lake: per side (-x, +x, -z, +z) the stretch another body meets, start * 4096 + end in 4095ths of the side from its least end, 0 none, where its own ripples blend in; River: 1 where its own ripples (x) or the lake's at its banks (y) take no flow field, where its banks meet a lake (z) and where that lake draws the river's own ripples up to them (w); set by the water renderer");
    b.field("_FlowDrift", &T::flow_drift).doc("Lake, River: how far the surface drifted since each of the two flow phases began (x and y the first, z and w the second); set by the water renderer");
    b.field("_FlowDriftBlend", &T::flow_drift_blend).range(0, 1).doc("Lake, River: the cross-fade of those two phases; set by the water renderer");
    b.field("_FlowDriftActive", &T::flow_drift_active).range(0, 1).doc("Lake, River: 1 while the flow has changed since a phase began and _FlowDrift holds; set by the water renderer");
    b.field("_RipplePart", &T::ripple_part).doc("Lake: the part of its box _RippleMap covers in x and in z, packed as _RippleSides; set by the water renderer");
    b.field("_RippleMap", &T::ripple_map).min(0).doc("Lake: the bindless index of the distance to the rivers reaching inside its box, 0 none; set by the water renderer");
    b.field("_LakeDrift", &T::lake_drift).doc("River: _FlowDrift of the lake its banks meet; set by the water renderer");
    b.field("_LakeDriftState", &T::lake_drift_state).range(0, 2).doc("River: 1 plus the cross-fade of that lake's phases while _LakeDrift holds, 0 none; set by the water renderer");
    b.field("m_CustomRenderQueue", &T::render_queue).min(-1).doc("render queue; -1 2990 (after the opaques)");
}

namespace jage::renderer {
namespace {
using core::json::Object;
using core::json::Value;
constexpr EngineShader kEngineShaders[] = {
    {"Lit", EngineShaderKind::Material, MaterialFamily::Surface, 0},
    {"ComplexLit", EngineShaderKind::Material, MaterialFamily::Surface, 0},
    {"SimpleLit", EngineShaderKind::Material, MaterialFamily::Surface, 0},
    {"BakedLit", EngineShaderKind::Material, MaterialFamily::Surface, 0},
    {"Unlit", EngineShaderKind::Material, MaterialFamily::Surface, 0},
    {"ParticlesLit", EngineShaderKind::Material, MaterialFamily::Particles, 1},
    {"ParticlesSimpleLit", EngineShaderKind::Material, MaterialFamily::Particles, 1},
    {"ParticlesUnlit", EngineShaderKind::Material, MaterialFamily::Particles, 1},
    {"TerrainLit", EngineShaderKind::Material, MaterialFamily::Terrain, 2},
    {"Decal", EngineShaderKind::Material, MaterialFamily::Decal, 0},
    {"Toon", EngineShaderKind::Material, MaterialFamily::Surface, 0},
    {"Flat", EngineShaderKind::Material, MaterialFamily::Surface, 0},
    {kJageWater, EngineShaderKind::Material, MaterialFamily::Water, 5},
    {kPhysicalSky, EngineShaderKind::Skybox, MaterialFamily::Skybox, 0},
    {kCubeSky, EngineShaderKind::Skybox, MaterialFamily::Skybox, 0},
    {kFaceSky, EngineShaderKind::Skybox, MaterialFamily::Skybox, 0},
    {kPanoramaSky, EngineShaderKind::Skybox, MaterialFamily::Skybox, 0},
    {kImpostorShader, EngineShaderKind::Internal, MaterialFamily::Surface, 3},
    {kGroundSplatShader, EngineShaderKind::Internal, MaterialFamily::Surface, 4},
    {kHlodShader, EngineShaderKind::Internal, MaterialFamily::Surface, 6},
    {kTerrainShader, EngineShaderKind::Internal, MaterialFamily::Terrain, 7},
    {kTerrainHolesShader, EngineShaderKind::Internal, MaterialFamily::Terrain, 8},
    {kSpriteShader, EngineShaderKind::Material, MaterialFamily::Surface, 9},
    {kSpriteMaskShader, EngineShaderKind::Internal, MaterialFamily::Surface, 10},
    {kWaterFallShader, EngineShaderKind::Internal, MaterialFamily::Water, 11},
    {kWorldTextShader, EngineShaderKind::Internal, MaterialFamily::Surface, 12},
};
constexpr std::size_t kMaterialShaderCount = [] {
    std::size_t n = 0;
    for (const EngineShader& s : kEngineShaders) if (s.kind != EngineShaderKind::Internal) ++n;
    return n;
}();
constexpr auto kShaders = [] {
    std::array<std::string_view, kMaterialShaderCount> out{};
    std::size_t n = 0;
    for (const EngineShader& s : kEngineShaders) if (s.kind != EngineShaderKind::Internal) out[n++] = s.name;
    return out;
}();
}  // namespace

void link_material_types() noexcept { link_skin_types(); }

namespace {
template <typename T>
schema::Type described(std::string_view name, void (*describe)(schema::Builder<T>&)) { return schema::declare<T>(name, 1, false, false, describe, {}); }

std::span<const schema::Type> material_property_types() {
    static const std::array<schema::Type, 7> types{
        described("UrpSurfaceMaterial", &jage_schema_describe_UrpSurfaceMaterial), described("UrpParticleMaterial", &jage_schema_describe_UrpParticleMaterial), described("UrpTerrainMaterial", &jage_schema_describe_UrpTerrainMaterial),
        described("UrpDecalMaterial", &jage_schema_describe_UrpDecalMaterial), described("JageWaterMaterial", &jage_schema_describe_JageWaterMaterial), described("UrpTerrainLayer", &jage_schema_describe_UrpTerrainLayer),
        described("StochasticSampling", &jage_schema_describe_StochasticSampling),
    };
    return types;
}
}  // namespace

const schema::Type* material_property_type(std::uint64_t hash) noexcept {
    for (const schema::Type& t : material_property_types()) if (t.hash == hash) return &t;
    return nullptr;
}
const schema::Type* material_property_type(MaterialFamily family) noexcept {
    return family == MaterialFamily::Skybox ? nullptr : material_property_type(core::fnv1a64(material_schema_type(family)));
}

std::span<const EngineShader> engine_shaders() noexcept { return kEngineShaders; }

MaterialFamily material_family(std::string_view shader) noexcept {
    for (const EngineShader& s : kEngineShaders) if (s.name == shader) return s.family;
    return MaterialFamily::Surface;
}
std::string_view material_schema_type(MaterialFamily family) noexcept {
    switch (family) { case MaterialFamily::Particles: return "UrpParticleMaterial"; case MaterialFamily::Terrain: return "UrpTerrainMaterial"; case MaterialFamily::Decal: return "UrpDecalMaterial"; case MaterialFamily::Water: return "JageWaterMaterial"; case MaterialFamily::Skybox: return {}; default: return "UrpSurfaceMaterial"; }
}
std::span<const std::string_view> material_shaders() noexcept { return kShaders; }

std::uint32_t shader_flags(std::string_view shader) noexcept {
    if (shader == kSpriteShader) return kUnlit;
    if (shader == "Unlit" || shader == "ParticlesUnlit") return kUnlit | (shader == "ParticlesUnlit" ? kParticle : 0u);
    if (shader == "BakedLit") return kBakedLit;
    if (shader == "SimpleLit") return kSimpleLit;
    if (shader == "ParticlesSimpleLit") return kSimpleLit | kParticle;
    if (shader == "ParticlesLit") return kParticle;
    if (shader == "TerrainLit") return kTerrain;
    if (shader == kJageWater) return kWater;
    return 0;
}

// Lit texture-dependent variant bits derived from present, resolvable texture references.
std::uint32_t material_texture_variant_flags(const MaterialAsset& asset, const MaterialTextureResolver& resolves) {
    if (asset.family() != MaterialFamily::Surface) return 0;
    const auto has_ref = [&](const MaterialTextureSlot& slot) {
        const auto it = asset.textures.find(std::string(slot.name));
        return it != asset.textures.end() && !it->second.empty() && (!resolves || resolves(it->second));
    };
    std::uint32_t bits = 0;
    const std::uint32_t sflags = shader_flags(asset.shader);
    const bool specular_map = (asset.surface.workflow == WorkflowMode::Specular && (asset.shader == "Lit" || asset.shader == "ComplexLit")) || (sflags & kSimpleLit) != 0;
    const bool detail = has_ref(texture_slot("_DetailAlbedoMap")) || has_ref(texture_slot("_DetailNormalMap"));
    if (detail) bits |= kLitDetail;
    if (has_ref(texture_slot("_BumpMap")) || (detail && has_ref(texture_slot("_DetailNormalMap")))) bits |= kLitNormalMap;
    const bool from_mask = asset.surface.height_from_mask && !specular_map && (sflags & (kUnlit | kBakedLit)) == 0;
    if (has_ref(from_mask ? texture_slot("_MetallicGlossMap") : texture_slot("_ParallaxMap"))) bits |= kLitParallax;
    if ((sflags & (kUnlit | kBakedLit)) == 0) {
        if (has_ref(specular_map ? texture_slot("_SpecGlossMap") : texture_slot("_MetallicGlossMap")) || ((sflags & kSimpleLit) == 0 && has_ref(texture_slot("_OcclusionMap")))) bits |= kLitMaps;
    }
    return bits;
}

namespace {
std::uint32_t unit_bits(float v, float scale, std::uint32_t top) noexcept {
    if (!std::isfinite(v)) return 0;
    return static_cast<std::uint32_t>(std::clamp(v * scale, 0.0f, static_cast<float>(top)) + 0.5f);
}
}  // namespace

float stochastic_word(const StochasticSettings& s) noexcept {
    const std::uint32_t scale = std::max(unit_bits(s.scale, 16.0f, 255u), 1u);
    const std::uint32_t w = unit_bits(std::min(s.jitter, kStochasticMaxJitter), 127.0f, 127u) | (unit_bits(s.band, 127.0f, 127u) << 7) | ((static_cast<std::uint32_t>(s.rotation) & 3u) << 14) | (scale << 16);
    return static_cast<float>(w);
}
float stochastic_mean_rgb_word(const float (&mean)[4]) noexcept {
    std::uint32_t w = 0;
    for (std::uint32_t c = 0; c < 3; ++c) w |= unit_bits(std::sqrt(std::clamp(std::isfinite(mean[c]) ? mean[c] : 0.0f, 0.0f, 1.0f)), 255.0f, 255u) << (8 * c);
    return static_cast<float>(w);
}
float stochastic_mean_rgba_word(const float (&mean)[4]) noexcept {
    std::uint32_t w = 0;
    for (std::uint32_t c = 0; c < 4; ++c) w |= unit_bits(mean[c], 63.0f, 63u) << (6 * c);
    return static_cast<float>(w);
}
float stochastic_layer_word(const float (&normal_mean)[4], float normal_scale) noexcept {
    const float x = normal_mean[0] * 2 - 1, y = normal_mean[1] * 2 - 1, blue = normal_mean[2] * 2 - 1, flat = x * x + y * y;
    const float z = blue > 0 ? blue : std::sqrt(std::max(0.0f, 1 - flat)), length = std::sqrt(flat + z * z);
    float scale = length > 1e-3f && std::isfinite(length) && std::isfinite(normal_scale) ? normal_scale / length : 0.0f;
    // the frame that turns the lean upright needs some height left in it
    const float slope = std::sqrt(flat) * std::fabs(scale);
    if (slope > 0.95f) scale *= 0.95f / slope;
    const auto bits = [&](float v) { return core::saturate_cast<std::uint32_t>(std::round(std::clamp(std::isfinite(v) ? v * scale : 0.0f, -1.0f, 1.0f) * 2047.0f + 2047.0f)); };
    return static_cast<float>(1u + bits(x) + (bits(y) << 12));
}
float stochastic_normal_word(const float (&normal_mean)[4]) noexcept {
    // a map packed in alpha holds no z in its blue
    const bool packed = normal_mean[3] < 0.999f;
    const float mean[4] = {normal_mean[0] * normal_mean[3], normal_mean[1], packed ? 0.0f : normal_mean[2], 1};
    const bool level = std::fabs(mean[0] * 2 - 1) < 0.006f && std::fabs(mean[1] * 2 - 1) < 0.006f;
    return level ? stochastic_layer_word(kStochasticFlatNormal, 1) : stochastic_layer_word(mean, 1);
}

// The shade_lit paths for the record, in its order; Unlit and Baked Lit return before the lighting.
std::uint32_t lit_material_bits(const GpuMaterial& m) noexcept {
    std::uint32_t bits = 0;
    if ((m.features & GpuMaterial::kFeatureStochastic) != 0) bits |= kLitStochastic;
    const bool emission = (m.emission_color[0] != 0 || m.emission_color[1] != 0 || m.emission_color[2] != 0) && m.emission_color[3] != 0;
    if (emission) bits |= kLitEmission;
    if ((m.flags & kAlphaClip) != 0) bits |= kLitAlphaClip;
    if ((m.flags & kOutline) != 0 || (m.variant & kLitStylised) != 0 || m.stylised[3] > 0.5f) bits |= kLitStylised;
    if (m.parallax_map != 0 || (m.variant & kLitParallax) != 0) bits |= kLitParallax;
    if ((m.flags & kDetail) != 0 || (m.variant & kLitDetail) != 0) bits |= kLitDetail;
    if (m.bump_map != 0 || ((m.flags & kDetail) != 0 && m.detail_normal_map != 0) || (m.variant & kLitNormalMap) != 0) bits |= kLitNormalMap;
    if ((m.flags & kUnlit) != 0) return bits | kLitUnlit;
    if ((m.flags & kBakedLit) != 0) return bits | kLitBaked;
    bits |= (m.flags & kSimpleLit) != 0 ? kLitSimple : kLitPbr;
    if (m.metallic_gloss_map != 0 || ((m.flags & kSimpleLit) == 0 && m.occlusion_map != 0) || (m.variant & kLitMaps) != 0) bits |= kLitMaps;
    if ((m.flags & kSimpleLit) == 0 && (m.flags & kClearCoat) != 0) bits |= kLitClearCoat;
    if ((m.flags & kSimpleLit) == 0 && (m.features & GpuMaterial::kFeatureSkin) != 0 && !read_skin_overlay(m).zero_distance) bits |= kLitSkin;
    if ((m.flags & kReceiveShadowsOff) == 0) bits |= kLitShadows;
    if ((m.flags & kEnvironmentReflectionsOff) == 0) bits |= kLitReflections;
    return bits;
}

// ---- render states ----------------------------------------------------------------------

std::uint32_t make_render_state(const RenderState& s) noexcept {
    return static_cast<std::uint32_t>(s.src_color) | (static_cast<std::uint32_t>(s.dst_color) << 4) | (static_cast<std::uint32_t>(s.src_alpha) << 8) | (static_cast<std::uint32_t>(s.dst_alpha) << 12) |
           (s.blend ? 1u << 16 : 0u) | (s.depth_write ? 1u << 17 : 0u) | ((s.cull & 3u) << 18) | (1u << 20) | ((s.ztest & 15u) << 22) | (s.alpha_to_coverage ? 1u << 26 : 0u) |
           ((static_cast<std::uint32_t>(s.response) & 7u) << 27);
}
RenderState unpack_render_state(std::uint32_t p) noexcept {
    RenderState s;
    s.src_color = static_cast<rhi::BlendFactor>(p & 15u); s.dst_color = static_cast<rhi::BlendFactor>((p >> 4) & 15u);
    s.src_alpha = static_cast<rhi::BlendFactor>((p >> 8) & 15u); s.dst_alpha = static_cast<rhi::BlendFactor>((p >> 12) & 15u);
    s.blend = (p & (1u << 16)) != 0; s.depth_write = (p & (1u << 17)) != 0; s.cull = (p >> 18) & 3u; s.ztest = (p >> 22) & 15u; s.alpha_to_coverage = (p & (1u << 26)) != 0;
    s.response = static_cast<TemporalResponse>((p >> 27) & 7u);
    return s;
}
RenderState material_render_state(const GpuMaterial& m) noexcept {
    RenderState s;
    if (m.render_state != 0) s = unpack_render_state(m.render_state);
    else {
        if ((m.flags & kTransparent) != 0) { s.blend = true; s.src_color = rhi::BlendFactor::SrcAlpha; s.dst_color = rhi::BlendFactor::OneMinusSrcAlpha; s.src_alpha = rhi::BlendFactor::One; s.dst_alpha = rhi::BlendFactor::OneMinusSrcAlpha; s.depth_write = false; }
        s.cull = (m.flags & kDoubleSided) != 0 ? 0u : 2u;
    }
    s.response = temporal_response(m);
    return s;
}
void set_temporal_response(GpuMaterial& m, TemporalResponse response, float scale) noexcept {
    const std::uint32_t kept = 255u - unit_bits(scale, 255.0f, 255u);
    m.features = (m.features & ~(GpuMaterial::kFeatureResponseMask | GpuMaterial::kFeatureReactiveMask)) | ((static_cast<std::uint32_t>(response) & 7u) << GpuMaterial::kFeatureResponseShift) |
                 (kept << GpuMaterial::kFeatureReactiveShift);
}
std::string_view temporal_response_name(TemporalResponse r) noexcept {
    switch (r) {
        case TemporalResponse::Auto: return "auto";
        case TemporalResponse::Surface: return "surface";
        case TemporalResponse::Reactive: return "reactive";
        case TemporalResponse::None: return "none";
        case TemporalResponse::SurfaceReactive: return "surface_reactive";
    }
    return "auto";
}
bool parse_temporal_response(std::string_view name, TemporalResponse& out) noexcept {
    for (const TemporalResponse r : {TemporalResponse::Auto, TemporalResponse::Surface, TemporalResponse::Reactive, TemporalResponse::None, TemporalResponse::SurfaceReactive})
        if (name == temporal_response_name(r)) { out = r; return true; }
    return false;
}
namespace {
constexpr const char* kLyingSnowTakes = "lying_snow takes true or false";
constexpr const char* kRainWetnessTakes = "rain_wetness takes full, film or none";
bool read_temporal_response(const Value& v, TemporalResponse& response, float& scale, std::string& error) {
    if (const Value* t = v.find("temporal_response"); t != nullptr) {
        if (t->type() != core::json::Type::String || !parse_temporal_response(t->as_string(), response)) { error = "temporal_response takes auto, surface, reactive, surface_reactive or none"; return false; }
    }
    if (const Value* k = v.find("reactive_scale"); k != nullptr) {
        if (!k->is_number() || k->as_double() < 0.0 || k->as_double() > 1.0) { error = "reactive_scale takes 0 to 1"; return false; }
        scale = static_cast<float>(k->as_double());
    }
    return true;
}
}  // namespace
bool apply_temporal_response(const Value& material, GpuMaterial& record, std::string* error) {
    TemporalResponse response = TemporalResponse::Auto;
    float scale = 1.0f;
    std::string reason;
    if (!read_temporal_response(material, response, scale, reason)) {
        if (error != nullptr) *error = reason;
        else core::emit(core::Severity::Warning, "renderer", "a material's " + reason + "; it keeps the default");
        return false;
    }
    if (response != TemporalResponse::Auto || scale != 1.0f) set_temporal_response(record, response, scale);
    return true;
}
bool apply_lying_snow(const Value& material, GpuMaterial& record, std::string* error) {
    const Value* v = material.find("lying_snow");
    if (v == nullptr) return true;
    if (v->type() != core::json::Type::Bool) {
        if (error != nullptr) *error = kLyingSnowTakes;
        else core::emit(core::Severity::Warning, "renderer", "a material's " + std::string(kLyingSnowTakes) + "; it keeps the default");
        return false;
    }
    if (v->as_bool()) record.features &= ~GpuMaterial::kFeatureNoSnow; else record.features |= GpuMaterial::kFeatureNoSnow;
    return true;
}
std::string_view rain_wetness_name(RainWetness w) noexcept { return w == RainWetness::None ? "none" : w == RainWetness::Film ? "film" : "full"; }
std::optional<RainWetness> rain_wetness_from_name(std::string_view name) noexcept {
    for (const RainWetness w : {RainWetness::None, RainWetness::Film, RainWetness::Full}) if (name == rain_wetness_name(w)) return w;
    return std::nullopt;
}
void set_rain_wetness(GpuMaterial& record, RainWetness w) noexcept {
    record.features &= ~(GpuMaterial::kFeatureNoWet | GpuMaterial::kFeatureNoPuddles);
    if (w == RainWetness::None) record.features |= GpuMaterial::kFeatureNoWet;
    if (w == RainWetness::Film) record.features |= GpuMaterial::kFeatureNoPuddles;
}
RainWetness rain_wetness_of(const GpuMaterial& record) noexcept {
    return (record.features & GpuMaterial::kFeatureNoWet) != 0 ? RainWetness::None : (record.features & GpuMaterial::kFeatureNoPuddles) != 0 ? RainWetness::Film : RainWetness::Full;
}
bool apply_rain_wetness(const Value& material, GpuMaterial& record, std::string* error) {
    const Value* v = material.find("rain_wetness");
    if (v == nullptr) return true;
    const std::optional<RainWetness> w = v->type() == core::json::Type::String ? rain_wetness_from_name(v->as_string()) : std::nullopt;
    if (!w) {
        if (error != nullptr) *error = kRainWetnessTakes;
        else core::emit(core::Severity::Warning, "renderer", "a material's " + std::string(kRainWetnessTakes) + "; it keeps the default");
        return false;
    }
    set_rain_wetness(record, *w);
    return true;
}
TemporalResponse temporal_response(const GpuMaterial& m) noexcept {
    const std::uint32_t bits = (m.features & GpuMaterial::kFeatureResponseMask) >> GpuMaterial::kFeatureResponseShift;
    return bits == 1 || bits == 2 || bits == 4 || bits == 5 ? static_cast<TemporalResponse>(bits) : TemporalResponse::Auto;
}
float reactive_scale(const GpuMaterial& m) noexcept {
    return static_cast<float>(255u - ((m.features & GpuMaterial::kFeatureReactiveMask) >> GpuMaterial::kFeatureReactiveShift)) / 255.0f;
}
// source: w3c2024, own, manual 15 "Materials and shaders"
RenderState urp_render_state(SurfaceType surface, BlendMode blend, bool preserve_specular, RenderFace face) noexcept {
    using F = rhi::BlendFactor;
    RenderState s;
    s.cull = static_cast<std::uint32_t>(face);
    if (surface == SurfaceType::Opaque) return s;  // One Zero, depth write
    s.blend = true;
    s.depth_write = false;
    if (blend == BlendMode::Multiply) {
        s.src_color = F::DstColor;
        s.dst_color = F::Zero;
        s.src_alpha = F::Zero;
        s.dst_alpha = F::One;
        return s;
    }
    // Source over and plus differ only in how much of the destination they keep.
    s.dst_color = s.dst_alpha = blend == BlendMode::Additive ? F::One : F::OneMinusSrcAlpha;
    s.src_alpha = F::One;
    s.src_color = preserve_specular || blend == BlendMode::Premultiply ? F::One : F::SrcAlpha;
    return s;
}

GpuTerrainLayer terrain_layer_record(const TerrainLayerProperties& l, const schema::Vec2& size, bool has_mask) noexcept {
    GpuTerrainLayer g;
    const float tx = std::max(l.tile_size.x, 1e-6f), ty = std::max(l.tile_size.y, 1e-6f);
    g.splat_st[0] = size.x / tx; g.splat_st[1] = size.y / ty; g.splat_st[2] = l.tile_offset.x / tx; g.splat_st[3] = l.tile_offset.y / ty;
    const float dmin[4] = {l.diffuse_remap_min.x, l.diffuse_remap_min.y, l.diffuse_remap_min.z, l.diffuse_remap_min.w}, dmax[4] = {l.diffuse_remap_max.x, l.diffuse_remap_max.y, l.diffuse_remap_max.z, l.diffuse_remap_max.w};
    const float mmin[4] = {l.mask_map_remap_min.x, l.mask_map_remap_min.y, l.mask_map_remap_min.z, l.mask_map_remap_min.w}, mmax[4] = {l.mask_map_remap_max.x, l.mask_map_remap_max.y, l.mask_map_remap_max.z, l.mask_map_remap_max.w};
    for (int i = 0; i < 4; ++i) { g.diffuse_remap_scale[i] = dmax[i] - dmin[i]; g.mask_remap_offset[i] = mmin[i]; g.mask_remap_scale[i] = mmax[i] - mmin[i]; }
    g.metallic = l.metallic; g.smoothness = l.smoothness; g.normal_scale = l.normal_scale;
    g.smoothness_source = static_cast<float>(static_cast<int>(l.smoothness_source));
    g.has_mask = has_mask ? 1.0f : 0.0f;
    g.specular_off = l.specular_off ? 1.0f : 0.0f;
    g.stochastic = l.stochastic ? stochastic_layer_word(kStochasticFlatNormal, 1) : 0.0f;
    return g;
}

// ---- material assets ----------------------------------------------------------------------

bool has_preserve_specular(std::string_view shader) noexcept {
    // Only these shaders can apply coverage to the diffuse term separately.
    return shader == "Lit" || shader == "ComplexLit" || shader == "SimpleLit" || shader == "ParticlesLit";
}

std::uint32_t pack_stencil_state(const MaterialStencil& s) noexcept {
    StencilCompare comp = s.compare;
    const bool writes = s.write_mask != 0 && (s.pass != StencilOp::Keep || s.fail != StencilOp::Keep || s.depth_fail != StencilOp::Keep);
    if (comp == StencilCompare::Disabled && writes) comp = StencilCompare::Always;
    if (comp == StencilCompare::Disabled) return 0u;
    if (comp == StencilCompare::Always && !writes) return 0u;
    return static_cast<std::uint32_t>(comp) | (static_cast<std::uint32_t>(s.pass) << 4) | (static_cast<std::uint32_t>(s.fail) << 7) |
           (static_cast<std::uint32_t>(s.depth_fail) << 10) | (static_cast<std::uint32_t>(s.read_mask) << 13) | (static_cast<std::uint32_t>(s.write_mask) << 21);
}

MaterialStencil unpack_material_stencil(std::uint32_t packed) noexcept {
    MaterialStencil s;
    if (packed == 0u) return s;
    s.compare = static_cast<StencilCompare>(std::min(packed & 0xFu, 8u));
    s.pass = static_cast<StencilOp>((packed >> 4) & 0x7u);
    s.fail = static_cast<StencilOp>((packed >> 7) & 0x7u);
    s.depth_fail = static_cast<StencilOp>((packed >> 10) & 0x7u);
    s.read_mask = static_cast<std::uint8_t>((packed >> 13) & 0xFFu);
    s.write_mask = static_cast<std::uint8_t>((packed >> 21) & 0xFFu);
    return s;
}

bool stencil_passes_all(std::uint32_t packed) noexcept {
    return packed == 0u || unpack_material_stencil(packed).compare == StencilCompare::Always;
}

rhi::StencilState unpack_stencil_state(std::uint32_t packed) noexcept {
    rhi::StencilState out;
    if (packed == 0u) return out;
    static constexpr rhi::CompareOp kCompare[] = {
        rhi::CompareOp::Always, rhi::CompareOp::Never, rhi::CompareOp::Less, rhi::CompareOp::Equal,
        rhi::CompareOp::LessEqual, rhi::CompareOp::Greater, rhi::CompareOp::NotEqual, rhi::CompareOp::GreaterEqual, rhi::CompareOp::Always
    };
    const std::uint32_t c = std::min(packed & 0xFu, 8u);
    if (c == 0u) return out;
    out.enabled = true;
    out.compare = kCompare[c];
    out.pass = static_cast<rhi::StencilOp>((packed >> 4) & 0x7u);
    out.fail = static_cast<rhi::StencilOp>((packed >> 7) & 0x7u);
    out.depth_fail = static_cast<rhi::StencilOp>((packed >> 10) & 0x7u);
    out.read_mask = static_cast<std::uint8_t>((packed >> 13) & 0xFFu);
    out.write_mask = static_cast<std::uint8_t>((packed >> 21) & 0xFFu);
    return out;
}

bool MaterialAsset::transparent() const noexcept {
    if (family() == MaterialFamily::Water) return (queue >= 0 ? queue : water_render_queue(water)) > static_cast<std::int32_t>(kOpaqueQueueCutoff);
    switch (family()) { case MaterialFamily::Particles: return particle.surface == SurfaceType::Transparent; case MaterialFamily::Terrain: case MaterialFamily::Decal: case MaterialFamily::Skybox: return false; default: return surface.surface == SurfaceType::Transparent || shader == kSpriteShader; }
}
bool MaterialAsset::double_sided() const noexcept {
    if (family() == MaterialFamily::Water) return true;
    switch (family()) { case MaterialFamily::Particles: return particle.cull == RenderFace::Both; case MaterialFamily::Terrain: case MaterialFamily::Decal: case MaterialFamily::Skybox: return false; default: return surface.cull == RenderFace::Both || shader == kSpriteShader; }
}
MaterialStencil MaterialAsset::stencil() const noexcept {
    if (family() != MaterialFamily::Surface) return {};
    return MaterialStencil{surface.stencil_compare, surface.stencil_ref, surface.stencil_read_mask, surface.stencil_write_mask, surface.stencil_pass, surface.stencil_fail, surface.stencil_depth_fail};
}

GpuMaterial MaterialAsset::record() const {
    GpuMaterial m;
    auto simple_smoothness = [&m](SmoothnessChannel channel, bool transparent) {
        // Transparency needs base alpha for coverage.
        const bool base = !transparent && channel == SmoothnessChannel::AlbedoAlpha;
        (base ? m.base_color : m.specular_color)[3] = m.smoothness;
    };
    auto color = [](const schema::Color& c, float* out) { out[0] = c.r; out[1] = c.g; out[2] = c.b; out[3] = c.a; };
    m.flags = shader_flags(shader);
    if (family() == MaterialFamily::Surface) {
        const SurfaceMaterialProperties& p = surface;
        color(p.base_color, m.base_color);
        color(p.emission_color, m.emission_color);
        m.emission_color[3] = 1;  // the shader's emission strength
        color(p.spec_color, m.specular_color);
        m.metallic = p.metallic; m.smoothness = p.smoothness; m.occlusion_strength = p.occlusion_strength; m.normal_scale = p.bump_scale; m.alpha_cutoff = p.cutoff;
        // a sprite material is always transparent and two-sided (manual 46)
        const bool sprite = shader == kSpriteShader;
        const bool transparent = p.surface == SurfaceType::Transparent || sprite;
        const bool preserve = p.preserve_specular && has_preserve_specular(shader);
        if (p.alpha_clip) m.flags |= kAlphaClip;
        if (p.workflow == WorkflowMode::Specular && (shader == "Lit" || shader == "ComplexLit")) m.flags |= kSpecularWorkflow;
        if (transparent) m.flags |= kTransparent;
        if (p.cull == RenderFace::Both || sprite) m.flags |= kDoubleSided;
        if (!p.flip_back_normals) m.features |= GpuMaterial::kFeatureKeepBackNormals;
        if (p.alpha_gradient) { m.features |= GpuMaterial::kFeatureAlphaGradient; m.alpha_gradient[0] = p.alpha_at_v0; m.alpha_gradient[1] = p.alpha_at_v1; m.alpha_gradient[2] = p.alpha_gradient_scale; }
        if (transparent && preserve && (p.blend == BlendMode::Alpha || p.blend == BlendMode::Additive)) m.flags |= kAlphaPremultiply;
        if (transparent && p.blend == BlendMode::Multiply) m.flags |= kAlphaModulate;
        if (p.smoothness_channel == SmoothnessChannel::AlbedoAlpha && !transparent) m.flags |= kSmoothnessAlbedoAlpha;
        if (!p.specular_highlights) m.flags |= kSpecularHighlightsOff;
        if (!p.environment_reflections) m.flags |= kEnvironmentReflectionsOff;
        if (!p.receive_shadows) m.flags |= kReceiveShadowsOff;
        if (p.vertex_tint) m.flags |= kVertexTint;
        if (p.user_value_fade) m.flags |= kUserValueFade;
        if (!p.depth_normals) m.features |= GpuMaterial::kFeatureNoDepthNormals;
        if (p.waterline_shadow) m.flags |= kWaterlineShadow;
        if (shader == "ComplexLit" && p.clear_coat) m.flags |= kClearCoat;
        if (shader == "SimpleLit") simple_smoothness(p.smoothness_channel, transparent);
        m.tiling_offset[0] = p.base_map_st.x; m.tiling_offset[1] = p.base_map_st.y; m.tiling_offset[2] = p.base_map_st.z; m.tiling_offset[3] = p.base_map_st.w;
        if (p.height_from_mask && (m.flags & (kSpecularWorkflow | kSimpleLit | kUnlit | kBakedLit)) == 0) m.features |= GpuMaterial::kFeatureParallaxMask;
        m.parallax = p.parallax; m.parallax_bias = p.parallax_bias; m.set_parallax_place(p.parallax_surface, p.parallax_ratio); m.detail_albedo_scale = p.detail_albedo_scale; m.detail_normal_scale = p.detail_normal_scale;
        m.detail_tiling_offset[0] = p.detail_albedo_map_st.x; m.detail_tiling_offset[1] = p.detail_albedo_map_st.y; m.detail_tiling_offset[2] = p.detail_albedo_map_st.z; m.detail_tiling_offset[3] = p.detail_albedo_map_st.w;
        m.clear_coat_mask = p.clear_coat_mask; m.clear_coat_smoothness = p.clear_coat_smoothness;
        m.stylised[0] = p.toon_steps; m.stylised[1] = p.outline_width;
        if (shader == "Toon") {
            m.variant |= kLitStylised;
            if (m.stylised[0] <= 0) m.stylised[0] = 3;
            if (m.stylised[1] > 0) m.flags |= kOutline;
        }
        if (shader == "Flat") m.stylised[3] = 1;
        if (std::isfinite(p.wind_sway) && p.wind_sway > 0) { m.wind[0] = p.wind_sway; m.wind[1] = std::max(p.wind_frequency, 0.0f); m.wind[2] = std::max(p.wind_height, 0.001f); }
        if (p.stochastic.enabled) { m.features |= GpuMaterial::kFeatureStochastic; m.stochastic[0] = stochastic_word(p.stochastic); m.stochastic_lean = stochastic_normal_word(kStochasticFlatNormal); }
        if (p.skin && !p.clear_coat && (shader == "Lit" || shader == "ComplexLit")) {
            m.features |= GpuMaterial::kFeatureSkin;
            GpuSkinOverlay ov;
            ov.lobe_sharp = p.skin_lobe_sharp;
            ov.lobe_broad = p.skin_lobe_broad;
            ov.lobe_mix = p.skin_lobe_mix;
            write_skin_overlay(m, ov);
        }
        RenderState state = urp_render_state(sprite ? SurfaceType::Transparent : p.surface, p.blend, preserve, sprite ? RenderFace::Both : p.cull);
        state.alpha_to_coverage = p.alpha_to_mask && p.alpha_clip && !transparent && shader != "Lit/GroundSplat";
        if (state.alpha_to_coverage) m.features |= GpuMaterial::kFeatureAlphaToCoverage;
        m.render_state = make_render_state(state);
    } else if (family() == MaterialFamily::Particles) {
        const ParticleMaterialProperties& p = particle;
        color(p.base_color, m.base_color);
        color(p.emission_color, m.emission_color);
        m.emission_color[3] = 1;
        color(p.spec_color, m.specular_color);
        m.metallic = p.metallic; m.smoothness = p.smoothness; m.normal_scale = p.bump_scale; m.alpha_cutoff = p.cutoff;
        const bool transparent = p.surface == SurfaceType::Transparent;
        const bool preserve = p.preserve_specular && has_preserve_specular(shader);
        if (p.alpha_clip) m.flags |= kAlphaClip;
        if (transparent) m.flags |= kTransparent;
        if (p.cull == RenderFace::Both) m.flags |= kDoubleSided;
        if (transparent && preserve && (p.blend == BlendMode::Alpha || p.blend == BlendMode::Additive)) m.flags |= kAlphaPremultiply;
        if (transparent && p.blend == BlendMode::Multiply) m.flags |= kAlphaModulate;
        if (!p.receive_shadows) m.flags |= kReceiveShadowsOff;
        if (shader == "ParticlesSimpleLit") {
            if (!p.specular_highlights) m.flags |= kSpecularHighlightsOff;
            else {
                m.flags |= kSpecularColor;
                if (p.smoothness_source == SmoothnessChannel::AlbedoAlpha && !transparent) m.flags |= kSmoothnessAlbedoAlpha;
            }
            simple_smoothness(p.smoothness_source, transparent);
        }
        // Three low bits hold ParticleColorMode. source: own, manual 15 "Particles"
        m.features = static_cast<std::uint32_t>(p.color_mode);
        if (transparent && p.blend == BlendMode::Additive) m.features |= GpuMaterial::kFeatureAdditiveBlend;
        if (p.flipbook_blending) m.flags |= kFlipbookBlending;
        auto fade_range = [](float near, float far, float* params) {
            near = std::max(near, 0.0f);
            if (!(far > near)) return false;
            const float slope = 1.0f / (far - near);
            if (!std::isfinite(slope)) return false;
            params[0] = near;
            params[1] = slope;
            return true;
        };
        if (transparent && p.soft_particles && fade_range(p.soft_particles_near, p.soft_particles_far, m.soft_particle_fade)) m.flags |= kSoftParticles;
        if (transparent && p.camera_fading && fade_range(p.camera_near, p.camera_far, m.camera_fade)) m.flags |= kCameraFading;
        if (transparent && p.distortion) {
            m.flags |= kDistortion;
            m.distortion_strength_scaled = p.distortion_strength;
            m.distortion_blend = std::clamp(p.distortion_blend, 0.0f, 1.0f);
        }
        if (shader == "ParticlesLit" && p.six_way) {
            m.features |= GpuMaterial::kFeatureSixWaySmoke;
            m.detail_albedo_scale = std::clamp(p.six_way_absorption, 0.0f, 1.0f);
            m.detail_normal_scale = std::clamp(p.six_way_ambient, 0.0f, 4.0f);
        }
        m.render_state = make_render_state(urp_render_state(p.surface, p.blend, preserve, p.cull));
    } else if (family() == MaterialFamily::Water) {
        m.render_state = make_render_state(water_render_state(water));
        m.variant = water_variant(water);
        m.queue = static_cast<std::uint32_t>(queue >= 0 ? queue : water_render_queue(water));
        if (m.queue > kOpaqueQueueCutoff) m.flags |= kTransparent;
        m.flags |= kDoubleSided;
    } else if (family() == MaterialFamily::Decal) {
        // a decal material draws through the renderer's decal store (decal_material_record, decals.hpp), not this record
        color(decal.base_color, m.base_color);
        m.render_state = make_render_state(RenderState{});
    } else if (family() == MaterialFamily::Skybox) {
        // a skybox material draws through Renderer::skyboxes_ (environment.hpp), not this record
        m.render_state = make_render_state(RenderState{});
    } else {
        const TerrainMaterialProperties& p = terrain;
        color(p.base_color, m.base_color);
        m.height_transition = p.height_transition;
        m.basemap_distance = p.basemap_distance;
        if (p.enable_height_blend) m.flags |= kHeightBlend;
        m.terrain_layer_count = static_cast<std::uint32_t>(p.layers.size());
        if (m.terrain_layer_count > 4u) m.variant |= kLitTerrainGroups;
        if (!p.layers.empty() && std::all_of(p.layers.begin(), p.layers.end(), [](const TerrainLayerProperties& l) { return l.specular_off; })) {
            m.features |= GpuMaterial::kFeatureSpecularOff;
        }
        if (p.stochastic.enabled) { m.variant |= kLitStochastic; m.stochastic[0] = stochastic_word(p.stochastic); }
        m.render_state = make_render_state(RenderState{});
    }
    if (queue >= 0) m.queue = static_cast<std::uint32_t>(queue);
    // the water owns its motion and gives a quarter of the history up for its waves, unless the file states a response or a scale below 1
    const bool waves = family() == MaterialFamily::Water;
    // the full-screen draws of a camera in the water own no motion: the medium keeps what lies behind it, the line covers it
    const auto view = waves ? static_cast<WaterView>(water.view) : WaterView::Surface;
    const TemporalResponse family_response = view == WaterView::Medium ? TemporalResponse::None : view == WaterView::Line ? TemporalResponse::Reactive : TemporalResponse::SurfaceReactive;
    const bool full_screen = view == WaterView::Medium || view == WaterView::Line;
    const TemporalResponse response = waves && (full_screen || temporal_response == TemporalResponse::Auto) ? family_response : temporal_response;
    const float scale = full_screen ? 1.0f : reactive_scale == 1.0f && waves && temporal_response == TemporalResponse::Auto ? 0.25f : reactive_scale;
    if (response != TemporalResponse::Auto || scale != 1.0f) set_temporal_response(m, response, scale);
    if (!lying_snow) m.features |= GpuMaterial::kFeatureNoSnow;
    set_rain_wetness(m, rain_wetness);
    return m;
}

// The complete file form: a rebind compares it to tell an unchanged material (Renderer::bind_material_asset).
Value MaterialAsset::to_json() const {
    if (family() == MaterialFamily::Skybox) {
        SkyboxMaterial out = skybox;
        if (!name.empty()) out.name = name;
        out.shader = shader;
        out.textures = textures;
        return out.to_json();
    }
    Object o;
    o.emplace_back("format", Value("jage-material"));
    o.emplace_back("version", Value(core::format_version("jage-material")));
    o.emplace_back("name", Value(name));
    o.emplace_back("shader", Value(shader));
    o.emplace_back("schema", Value(std::string(schema_type())));
    if (queue >= 0) o.emplace_back("render_queue", Value(static_cast<std::int64_t>(queue)));
    if (temporal_response != TemporalResponse::Auto) o.emplace_back("temporal_response", Value(std::string(temporal_response_name(temporal_response))));
    if (reactive_scale != 1.0f) o.emplace_back("reactive_scale", Value(static_cast<double>(reactive_scale)));
    if (!lying_snow) o.emplace_back("lying_snow", Value(false));
    if (rain_wetness != RainWetness::Full) o.emplace_back("rain_wetness", Value(std::string(rain_wetness_name(rain_wetness))));
    link_material_types();
    Value props_json(Object{});
    {
        const schema::ReadScope read("renderer");  // the material's schema fields only
        const schema::Type* t = schema::find_type(schema_type());
        if (t != nullptr) props_json = schema::to_json(*t, properties());
    }
    o.emplace_back("properties", std::move(props_json));
    Object tex;
    for (const auto& [k, v] : textures) tex.emplace_back(k, Value(v));
    o.emplace_back("textures", Value(std::move(tex)));
    return Value(std::move(o));
}

bool MaterialAsset::from_json(const Value& v, std::string& error) {
    const Value* f = v.find("format");
    if (f == nullptr || f->type() != core::json::Type::String || f->as_string() != "jage-material") { error = "not a jage-material"; return false; }
    if (core::newer_format(v, "jage-material", error)) return false;
    const MaterialAsset fresh;
    surface = fresh.surface; particle = fresh.particle; terrain = fresh.terrain; water = fresh.water; decal = fresh.decal; skybox = fresh.skybox; queue = -1;
    temporal_response = TemporalResponse::Auto; reactive_scale = 1.0f; lying_snow = true; rain_wetness = RainWetness::Full;
    textures.clear();
    if (const Value* n = v.find("name")) name = n->as_string();
    if (const Value* s = v.find("shader")) shader = s->as_string();
    if (const Value* q = v.find("render_queue"); q != nullptr && q->is_number() && q->as_int() >= 0) queue = static_cast<std::int32_t>(q->as_int());
    if (!read_temporal_response(v, temporal_response, reactive_scale, error)) return false;
    if (const Value* s = v.find("lying_snow"); s != nullptr) {
        if (s->type() != core::json::Type::Bool) { error = kLyingSnowTakes; return false; }
        lying_snow = s->as_bool();
    }
    if (const Value* s = v.find("rain_wetness"); s != nullptr) {
        const std::optional<RainWetness> w = s->type() == core::json::Type::String ? rain_wetness_from_name(s->as_string()) : std::nullopt;
        if (!w) { error = kRainWetnessTakes; return false; }
        rain_wetness = *w;
    }
    if (std::find(std::begin(kShaders), std::end(kShaders), shader) == std::end(kShaders)) { error = "unknown material shader \"" + shader + "\""; return false; }
    if (family() == MaterialFamily::Skybox) {
        if (!skybox.from_json(v, error)) return false;
        name = skybox.name;
        shader = skybox.shader;
        textures = skybox.textures;
        return true;
    }
    const Value* ver = v.find("version");
    const std::int64_t version = ver != nullptr && ver->is_number() ? ver->as_int() : 1;
    Value normalized;
    const Value* props = v.find("properties");
    if (props != nullptr && props->type() == core::json::Type::Object) {
        link_material_types();
        const schema::ReadScope read("renderer");  // the material's schema fields only
        const schema::Type* t = schema::find_type(schema_type());
        if (t == nullptr) { error = "material schema type missing"; return false; }
        if (const Value* mask = props->find("_AlphaToMask"); family() == MaterialFamily::Surface && mask != nullptr && mask->is_number()) {
            if (mask->as_double() != 0 && mask->as_double() != 1) { error = "_AlphaToMask takes true, false, 1 or 0"; return false; }
            normalized = *props;
            normalized.set("_AlphaToMask", Value(mask->as_double() == 1));
            props = &normalized;
        }
        void* data = properties();
        std::vector<schema::Issue> issues;
        if (!schema::from_json(*t, *props, data, issues)) {
            for (const schema::Issue& i : issues) if (i.error) { error = "material property " + i.field + ": " + i.message; return false; }
        }
    }
    if (version < kMatteDefaultMaterialVersion && (props == nullptr || props->type() != core::json::Type::Object || props->find("_Smoothness") == nullptr)) {
        switch (family()) {
            case MaterialFamily::Surface: surface.smoothness = kLegacyDefaultSmoothness; break;
            case MaterialFamily::Particles: particle.smoothness = kLegacyDefaultSmoothness; break;
            case MaterialFamily::Decal: decal.smoothness = kLegacyDefaultSmoothness; break;
            default: break;
        }
    }
    if (const Value* tex = v.find("textures"); tex != nullptr && tex->type() == core::json::Type::Object) for (const auto& [k, t] : tex->as_object()) textures[k] = t.as_string();
    return true;
}

void* MaterialAsset::properties() noexcept JAGE_LIFETIMEBOUND {
    switch (family()) {
        case MaterialFamily::Particles: return &particle;
        case MaterialFamily::Terrain: return &terrain;
        case MaterialFamily::Water: return &water;
        case MaterialFamily::Decal: return &decal;
        case MaterialFamily::Skybox: return nullptr;
        default: return &surface;
    }
}
const void* MaterialAsset::properties() const noexcept JAGE_LIFETIMEBOUND { return const_cast<MaterialAsset*>(this)->properties(); }
std::string_view MaterialAsset::schema_type() const noexcept { return material_schema_type(family()); }
std::vector<std::string> MaterialAsset::texture_slots() const {
    std::vector<std::string> out;
    const auto add = [&](std::string_view k) { if (std::find(out.begin(), out.end(), k) == out.end()) out.emplace_back(k); };
    const MaterialFamily own = family();
    const std::uint32_t flags = own == MaterialFamily::Surface || own == MaterialFamily::Particles ? record().flags : 0u;
    const std::size_t layers = own == MaterialFamily::Terrain ? terrain.layers.size() : 0;
    for (std::size_t i = 0; i < layers; ++i)
        for (const MaterialTextureSlot& s : kMaterialTextureSlots) if (s.family == own && s.count == SlotCount::PerLayer) add(slot_key(s, i));
    // the control maps are painted, not picked: a file that names them lists them below
    for (const MaterialTextureSlot& s : kMaterialTextureSlots) if (s.family == own && s.count == SlotCount::One && slot_in_use(s, *this, flags)) add(s.name);
    if (own == MaterialFamily::Skybox) for (const auto& [k, v] : skybox.textures) add(k);
    for (const auto& [k, v] : textures) add(k);
    return out;
}

std::int32_t MaterialAsset::render_queue() const noexcept {
    if (queue >= 0) return queue;
    return family() == MaterialFamily::Skybox ? 1000 : family() == MaterialFamily::Water ? water_render_queue(water) : transparent() ? 3000 : 2000;
}

namespace {
// The maps a model material's shader samples, in the order the first present one sets _BaseMap_ST: Unlit samples the base map alone.
std::vector<std::pair<const char*, const assets::TextureRef*>> sampled_model_maps(const assets::MaterialData& m) {
    std::vector<std::pair<const char*, const assets::TextureRef*>> maps{{"base", &m.base_color_texture}};
    if (!m.unlit) maps.insert(maps.end(), {{"metallic-roughness", &m.metallic_roughness_texture}, {"normal", &m.normal_texture}, {"occlusion", &m.occlusion_texture}, {"emissive", &m.emissive_texture}});
    std::erase_if(maps, [](const auto& e) { return e.second->image.empty(); });
    return maps;
}
}  // namespace

MaterialAsset MaterialAsset::from_model_material(const assets::MaterialData& m, std::string_view model_path) {
    MaterialAsset a;
    a.name = m.name;
    a.shader = m.unlit ? "Unlit" : "Lit";
    a.surface.base_color = {m.base_color.x, m.base_color.y, m.base_color.z, m.base_color.w};
    a.surface.cutoff = m.alpha_cutoff;
    a.surface.vertex_tint = m.vertex_colors;
    a.surface.alpha_clip = m.alpha == assets::MaterialData::Alpha::Mask;
    if (m.alpha == assets::MaterialData::Alpha::Blend) { a.surface.surface = SurfaceType::Transparent; a.surface.preserve_specular = false; }  // glTF BLEND is a plain alpha blend
    if (m.double_sided) a.surface.cull = RenderFace::Both;
    const auto maps = sampled_model_maps(m);
    // KHR_texture_transform without rotation from the first map present; _BaseMap_ST serves every map
    if (!maps.empty() && maps[0].second->uv_rotation == 0) { const assets::TextureRef& t = *maps[0].second; a.surface.base_map_st = {t.uv_scale.x, t.uv_scale.y, t.uv_offset.x, t.uv_offset.y}; }
    using assets::ModelTextureRole;
    const auto ref = [&](ModelTextureRole role, std::string_view image) { return assets::model_texture_reference(model_path, role, image); };
    if (!m.base_color_texture.image.empty()) a.textures["_BaseMap"] = ref(ModelTextureRole::Color, m.base_color_texture.image);
    // KHR_materials_unlit: the base colour alone, the PBR values and maps are the fallback of clients without it
    if (m.unlit) { a.surface.emission_color = {0, 0, 0, 1}; return a; }
    a.surface.metallic = m.metallic;
    a.surface.smoothness = 1 - m.roughness;
    a.surface.emission_color = {m.emissive.x, m.emissive.y, m.emissive.z, 1};
    a.surface.bump_scale = m.normal_scale;
    a.surface.occlusion_strength = m.occlusion_strength;
    // the map carries the factors (metallic in red, smoothness in alpha), so the smoothness scale is 1
    if (!m.metallic_roughness_texture.image.empty()) { a.textures["_MetallicGlossMap"] = ref(ModelTextureRole::MetallicRoughness, assets::metallic_roughness_source(m)); a.surface.smoothness = 1; }
    if (!m.normal_texture.image.empty()) a.textures["_BumpMap"] = ref(ModelTextureRole::Normal, m.normal_texture.image);
    if (!m.occlusion_texture.image.empty()) a.textures["_OcclusionMap"] = ref(ModelTextureRole::Occlusion, m.occlusion_texture.image);
    if (!m.emissive_texture.image.empty()) a.textures["_EmissionMap"] = ref(ModelTextureRole::Color, m.emissive_texture.image);
    return a;
}

std::vector<std::string> model_material_issues(const assets::MaterialData& m) {
    std::vector<std::string> issues;
    const auto maps = sampled_model_maps(m);
    for (const auto& [name, t] : maps) {
        if (t->texcoord != 0) issues.push_back(std::string(name) + " map reads UV set " + std::to_string(t->texcoord) + ", Lit samples UV set 0");
        if (t->uv_rotation != 0) issues.push_back(std::string(name) + " map has a texture rotation, Lit has no field for it");
        const assets::TextureRef& first = *maps[0].second;
        const bool same = t->uv_offset.x == first.uv_offset.x && t->uv_offset.y == first.uv_offset.y && t->uv_scale.x == first.uv_scale.x && t->uv_scale.y == first.uv_scale.y;
        if (!same) issues.push_back(std::string(name) + " map has its own texture transform, Lit applies the " + maps[0].first + " map's to every map");
    }
    return issues;
}

bool material_texture_is_color(std::string_view p) noexcept {
    if (p == "_MainTex") return true;
    const MaterialTextureSlot* slot = find_texture_slot(p);
    if (slot == nullptr) slot = find_texture_slot(MaterialFamily::Decal, p);
    return slot != nullptr && slot->srgb;
}

namespace {
struct UrpShaderName { std::string_view name, library; };
constexpr UrpShaderName kUrpShaders[] = {
    {"Universal Render Pipeline/Lit", "Lit"},
    {"Universal Render Pipeline/Complex Lit", "ComplexLit"},
    {"Universal Render Pipeline/Simple Lit", "SimpleLit"},
    {"Universal Render Pipeline/Baked Lit", "BakedLit"},
    {"Universal Render Pipeline/Unlit", "Unlit"},
    {"Universal Render Pipeline/Particles/Lit", "ParticlesLit"},
    {"Universal Render Pipeline/Particles/Simple Lit", "ParticlesSimpleLit"},
    {"Universal Render Pipeline/Particles/Unlit", "ParticlesUnlit"},
    {"Universal Render Pipeline/Terrain/Lit", "TerrainLit"},
};
}  // namespace

std::string_view urp_library_shader(std::string_view unity_name) noexcept {
    for (const UrpShaderName& s : kUrpShaders) if (s.name == unity_name) return s.library;
    return {};
}
std::string_view urp_unity_shader(std::string_view library_name) noexcept {
    for (const UrpShaderName& s : kUrpShaders) if (s.library == library_name) return s.name;
    return {};
}

bool unity_builtin_texture(std::string_view reference, assets::Image& out) {
    if (reference != "builtin:Default-Particle") return false;
    // a soft round particle: exp(-(r / 14.5)^1.8) about texel (32, 32)
    out = assets::Image{};
    out.width = out.height = 64;
    out.format = assets::PixelFormat::RGBA8;
    out.srgb = true;
    out.pixels.resize(64 * 64 * 4);
    for (std::uint32_t y = 0; y < 64; ++y) for (std::uint32_t x = 0; x < 64; ++x) {
        const double dx = static_cast<double>(x) - 32.0, dy = static_cast<double>(y) - 32.0;
        const double v = core::detmath::exp(-core::detmath::pow(std::sqrt(dx * dx + dy * dy) / 14.5, 1.8));
        const auto b = static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round(255.0 * v)));
        std::uint8_t* px = &out.pixels[(static_cast<std::size_t>(y) * 64 + x) * 4];
        px[0] = px[1] = px[2] = px[3] = b;
    }
    return true;
}

}  // namespace jage::renderer
