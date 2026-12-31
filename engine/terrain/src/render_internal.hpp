#pragma once
#include <array>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/texture.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/streaming/far_terrain.hpp"
#include "jage/terrain/render.hpp"

namespace jage::terrain::detail {

// The layer arrays of a material at a tier's size, encoded on the material's workers; `remap` takes a world layer to its array layer.
struct LayerArrays {
    std::vector<assets::TextureBlob> albedo, normal, mask;  // mask: the layers with a mask map, in layer order
    std::vector<std::uint8_t> remap;
    std::array<std::uint8_t, 256> layer_present{};
    std::vector<renderer::GpuTerrainLayer> records;
    std::uint32_t size = 0;
    std::uint64_t bytes = 0, mask_bytes = 0;
    double ms = 0;
};
// The mask array's format: BC7Unorm, or RGBA8Unorm uncompressed (BC1 holds no fourth channel, so a bc1 table's masks take BC7).
[[nodiscard]] inline rhi::Format mask_format(LayerCompression c) noexcept { return c == LayerCompression::None ? rhi::Format::RGBA8Unorm : rhi::Format::BC7Unorm; }
// A layer's mask map fields in its record: the slice, its mean (the fade past the last level and the cells' centre), its heights' span.
void set_mask_record(renderer::GpuTerrainLayer& r, std::uint32_t slice, const std::array<float, 4>& mean, float depth = 0, float level = -1, float span = 1) noexcept;
[[nodiscard]] bool build_layer_arrays(const TerrainMaterial& m, std::uint32_t max_size, bool normals, LayerArrays& out, std::string& error, bool masks = true);
struct EncodedTerrainMaterial { LayerArrays layers; assets::TextureBlob colour; };
// What the arrays are laid out for: the device's binding, the shaders' profile and the store's mip limit, read on the frame thread.
struct TerrainStagePlan {
    bool slot_device = false, low_profile = false;
    std::uint32_t mip_limit = 0;
    bool operator==(const TerrainStagePlan&) const = default;
};
[[nodiscard]] TerrainStagePlan terrain_stage_plan(renderer::Renderer& r);
// The two texture arrays of a terrain's slots, the heights and the surface maps with their one-quad apron; made on any thread but for texture slots.
struct TerrainPool {
    TerrainPool(rhi::Device& d, bool slot_device, std::uint32_t tile_samples, std::uint32_t asked_slots);
    ~TerrainPool();
    TerrainPool(const TerrainPool&) = delete;
    TerrainPool& operator=(const TerrainPool&) = delete;
    [[nodiscard]] static std::uint32_t slot_count(std::uint32_t asked) noexcept;

    rhi::Device& device;
    std::uint32_t samples = 0, slots = 0;
    rhi::TextureHandle heights, surface;  // invalid: refused, or a terrain has them
};
// The arrays and the colour map a terrain samples, in upload buffers: `layers` holds the records and sizes, none of the texels.
struct StagedTerrainMaterial {
    TerrainStagePlan plan;
    bool taken = false;  // a terrain has its buffers: the next one lays them out again
    LayerArrays layers;
    bool has_normal = false, has_colour = false;
    std::uint32_t mask_layers = 0;
    std::uint64_t colour_bytes = 0;
    std::shared_ptr<renderer::TextureStore::StagedArray> albedo, normal, mask, colour;
    assets::TextureBlob clipmap_colour;  // the colour map's one mip the scene clipmap reads, as encoded
    bool clipmap_colour_srgb = true;
    bool has_graph = false;                // the surface material's asset and folder, its graph generated for Terrain and for TerrainHoles
    core::json::Value surface;
    std::string surface_assets_dir;
    std::shared_ptr<const std::array<renderer::PreparedTerrainGraph, 2>> graphs;
    std::shared_ptr<TerrainPool> pool;     // null: the terrain makes it
};
// The mip of a colour map JageTerrainClipmap::colour_map keeps, alone in a blob of its format.
[[nodiscard]] assets::TextureBlob clipmap_colour_blob(const assets::TextureBlob& blob);
// Any thread; `keywords`: MaterialStore::global_keywords as the frame thread read them.
[[nodiscard]] bool stage_terrain_material(const TerrainMaterial& m, const TerrainStagePlan& plan, const std::map<std::string, int, std::less<>>& keywords, const renderer::TextureStore& textures,
                                          StagedTerrainMaterial& out, std::string& error);
// The records, remap and sizes of a prebaked table's layers, in build_layer_arrays' layout; the texels stay in `pre`.
void build_prebaked_layer_arrays(const PrebakedTerrainLayers& pre, LayerArrays& out, bool material_specular_off = false);
// Initializes near/far terrain descriptors and far grid from a far-terrain header.
void init_far_geometry(const streaming::FarTerrainHead& h, scene::WorldTerrain& near_t, scene::WorldTerrain& far_t, scene::WorldGrid& far_grid);
// Bakes the world colour map image from a FarTerrain over its far grid.
[[nodiscard]] bool bake_far_colour_map_image(const streaming::FarTerrain& far, const scene::WorldTerrain& far_t, const scene::WorldGrid& far_grid, const TerrainMaterial& m,
                                             std::uint32_t colour_texels, assets::Image& out, std::string& error);
// Encodes a world colour map image to BC3Srgb (4x4 minimum) or RGBA8Unorm (1x1 minimum).
[[nodiscard]] bool encode_colour_map_blob(const assets::Image& cmap, assets::MipBuildCause cause, assets::TextureBlob& out, std::string& error, bool srgb = true);
// Decodes an external 8-bit colour map image; fills alpha with smoothness when the source has no alpha channel.
[[nodiscard]] bool load_colour_map_image(std::string_view path, float smoothness_fill, assets::Image& out, std::string& error);
// A layer's mean colour (linear light when albedo_srgb, stored byte otherwise), optional mean alpha, and smoothness.
[[nodiscard]] std::array<float, 4> layer_mean(const TerrainLayer& l, bool albedo_srgb = true, float* mean_alpha_out = nullptr);

inline constexpr schema::Color kClearColor{1, 0, 1, 1};

// A camera and a sun in a world of their own: what the checks, the probes and the captures draw the terrain with.
struct Stage {
    ecs::World world;
    ecs::Entity camera, sun;
};
inline schema::Vec3 unit(const schema::Vec3& v) { const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); return {v.x / l, v.y / l, v.z / l}; }
inline schema::Vec3 cross(const schema::Vec3& a, const schema::Vec3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
// The rotation whose -z is `forward` and whose y lies toward `up`.
inline schema::Quat look(const schema::Vec3& forward, const schema::Vec3& up) {
    const schema::Vec3 z = unit({-forward.x, -forward.y, -forward.z});
    const schema::Vec3 x = unit(cross(up, z)), y = cross(z, x);
    const float m00 = x.x, m11 = y.y, m22 = z.z, trace = m00 + m11 + m22;
    schema::Quat q;
    if (trace > 0) {
        const float s = std::sqrt(trace + 1.0f) * 2.0f;
        q = {(y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25f * s};
    } else if (m00 > m11 && m00 > m22) {
        const float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
        q = {0.25f * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s};
    } else if (m11 > m22) {
        const float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
        q = {(y.x + x.y) / s, 0.25f * s, (z.y + y.z) / s, (z.x - x.z) / s};
    } else {
        const float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
        q = {(z.x + x.z) / s, (z.y + y.z) / s, 0.25f * s, (x.y - y.x) / s};
    }
    return q;
}
inline void stage_view(Stage& s, const schema::Color& clear, float fov, float far_plane, const schema::Vec3& sun_direction = {-0.45f, -0.75f, -0.48f}) {
    s.camera = s.world.create<scene::Transform, renderer::Camera>();
    renderer::Camera* c = s.world.get<renderer::Camera>(s.camera);
    c->fov = fov; c->near_plane = 0.5f; c->far_plane = far_plane; c->msaa = 1; c->main = true;
    c->clear_flags = renderer::CameraClearFlags::SolidColor;
    c->clear_color = clear;
    s.sun = s.world.create<scene::Transform, renderer::Light>();
    renderer::Light* l = s.world.get<renderer::Light>(s.sun);
    l->kind = renderer::LightKind::Directional;
    l->color = {1.0f, 0.96f, 0.9f, 1};
    renderer::set_reference_intensity(*l, 1.3f);
    l->shadows = true;
    s.world.get<scene::Transform>(s.sun)->rotation = look(unit(sun_direction), std::fabs(sun_direction.y) > 0.99f ? schema::Vec3{1, 0, 0} : schema::Vec3{0, 1, 0});
}
inline void aim(Stage& s, const schema::Vec3& eye, const schema::Vec3& target, const schema::Vec3& up = {0, 1, 0}) {
    scene::Transform* t = s.world.get<scene::Transform>(s.camera);
    t->position = eye;
    t->rotation = look(unit({target.x - eye.x, target.y - eye.y, target.z - eye.z}), up);
}
inline renderer::RenderSettings check_settings(std::uint32_t width, std::uint32_t height) {
    renderer::RenderSettings s;
    s.specular_aa = false;  // the filter has its own scene (manual 15, "Specular anti-aliasing")
    s.width = width; s.height = height;
    s.msaa = 1;
    s.post = false;
    s.shadow_distance = 600;
    s.scene_clipmap = renderer::SceneClipmapTier::Off;  // the isolated terrain shading, as test_scene_settings
    return s;
}

}  // namespace jage::terrain::detail
