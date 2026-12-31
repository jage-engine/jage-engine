// source: own, manual 15 "Material shader library"

// Procedural textures exercise layered surfaces, particle blending and terrain masks.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/core/detmath.hpp"

namespace jage::renderer {
namespace {
using assets::Image;
std::uint32_t pack(float r, float g, float b, float a) { auto q = [](float v) { return static_cast<std::uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); }; return q(r) | (q(g) << 8) | (q(b) << 16) | (q(a) << 24); }
template <typename F> Image make_image(std::uint32_t w, std::uint32_t h, F f) {
    Image img;
    img.width = w; img.height = h;
    img.format = assets::PixelFormat::RGBA8;
    img.pixels.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::uint32_t y = 0; y < h; ++y) for (std::uint32_t x = 0; x < w; ++x) {
        float c[4] = {0, 0, 0, 1};
        f((static_cast<float>(x) + 0.5f) / static_cast<float>(w), (static_cast<float>(y) + 0.5f) / static_cast<float>(h), c);
        for (int k = 0; k < 4; ++k) img.pixels[(static_cast<std::size_t>(y) * w + x) * 4 + static_cast<std::size_t>(k)] = static_cast<std::uint8_t>(std::clamp(c[k], 0.0f, 1.0f) * 255.0f + 0.5f);
    }
    return img;
}
// a hash in [0, 1): deterministic value noise for the procedural textures
float hash2(int x, int y) { std::uint32_t h = static_cast<std::uint32_t>(x) * 374761393u + static_cast<std::uint32_t>(y) * 668265263u; h = (h ^ (h >> 13)) * 1274126177u; return static_cast<float>((h ^ (h >> 16)) & 0xFFFFu) / 65536.0f; }
float value_noise(float u, float v, float cells) {
    const float x = u * cells, y = v * cells;
    const int x0 = jage::core::saturate_cast<int>(std::floor(x)), y0 = jage::core::saturate_cast<int>(std::floor(y));
    const float fx = x - std::floor(x), fy = y - std::floor(y);
    const int wrap = static_cast<int>(cells);
    auto h = [&](int a, int b) { return hash2(((a % wrap) + wrap) % wrap, ((b % wrap) + wrap) % wrap); };
    const float sx = fx * fx * (3 - 2 * fx), sy = fy * fy * (3 - 2 * fy);
    return (h(x0, y0) * (1 - sx) + h(x0 + 1, y0) * sx) * (1 - sy) + (h(x0, y0 + 1) * (1 - sx) + h(x0 + 1, y0 + 1) * sx) * sy;
}
// a tangent-space normal map of a height function (central differences), packed 0..1
template <typename H> Image normal_map(std::uint32_t size, float strength, H height) {
    return make_image(size, size, [&](float u, float v, float* c) {
        const float e = 1.0f / static_cast<float>(size);
        const float dx = (height(u + e, v) - height(u - e, v)) * strength, dy = (height(u, v + e) - height(u, v - e)) * strength;
        const float l = std::sqrt(dx * dx + dy * dy + 1);
        c[0] = -dx / l * 0.5f + 0.5f; c[1] = -dy / l * 0.5f + 0.5f; c[2] = 1 / l * 0.5f + 0.5f; c[3] = 1;
    });
}
}  // namespace

ParticleQuad make_particle_quad(const schema::Vec3& centre, float width, float height, const float uv[4], const float uv2[4], float anim_blend, const float color[4]) {
    ParticleQuad q;
    const float hx = width / 2, hy = height / 2;
    const float px[4] = {-hx, hx, hx, -hx}, py[4] = {-hy, -hy, hy, hy};
    const float su[4] = {0, 1, 1, 0}, sv[4] = {1, 1, 0, 0};  // uv (0,0) top-left
    for (int i = 0; i < 4; ++i) {
        GpuVertex v{};
        v.px = centre.x + px[i]; v.py = centre.y + py[i]; v.pz = centre.z;
        v.nx = 0; v.ny = 0; v.nz = 1;
        v.tx = 1; v.ty = 0; v.tz = 0; v.tw = 1;
        v.u0 = uv[0] + su[i] * (uv[2] - uv[0]); v.v0 = uv[1] + sv[i] * (uv[3] - uv[1]);
        v.u1 = uv2[0] + su[i] * (uv2[2] - uv2[0]); v.v1 = uv2[1] + sv[i] * (uv2[3] - uv2[1]);
        v.color = pack(color[0], color[1], color[2], color[3]);
        v.anim_blend = anim_blend;
        q.vertices.push_back(v);
    }
    q.indices = {0, 1, 2, 0, 2, 3};
    return q;
}

assets::MeshPrimitive make_terrain_mesh(float size_x, float size_z, std::uint32_t cells, float amplitude) {
    assets::MeshPrimitive p;
    p.name = "terrain";
    auto height = [&](float u, float v) { return amplitude * (core::detmath::sinf(u * 6.2831853f * 1.5f) * 0.5f + core::detmath::cosf(v * 6.2831853f) * 0.5f); };
    for (std::uint32_t z = 0; z <= cells; ++z) for (std::uint32_t x = 0; x <= cells; ++x) {
        const float u = static_cast<float>(x) / static_cast<float>(cells), v = static_cast<float>(z) / static_cast<float>(cells);
        p.positions.push_back({(u - 0.5f) * size_x, height(u, v), (v - 0.5f) * size_z});
        const float e = 1.0f / static_cast<float>(cells);
        const float dhx = (height(u + e, v) - height(u - e, v)) / (2 * e * size_x), dhz = (height(u, v + e) - height(u, v - e)) / (2 * e * size_z);
        const float l = std::sqrt(dhx * dhx + 1 + dhz * dhz);
        p.normals.push_back({-dhx / l, 1 / l, -dhz / l});
        p.uv0.push_back({u, v});  // terrain uv: (0, 0) at the terrain's origin corner
        p.tangents.push_back({1, 0, 0, 1});
        p.colors.push_back({1, 1, 1, 1});
    }
    for (std::uint32_t z = 0; z < cells; ++z) for (std::uint32_t x = 0; x < cells; ++x) {
        const std::uint32_t a = z * (cells + 1) + x, b = a + cells + 1;
        const std::uint32_t idx[6] = {a, b, a + 1, a + 1, b, b + 1};
        p.indices.insert(p.indices.end(), idx, idx + 6);
    }
    p.bounds_min = p.bounds_max = p.positions[0];
    for (const assets::Vec3& v : p.positions) { p.bounds_min = {std::min(p.bounds_min.x, v.x), std::min(p.bounds_min.y, v.y), std::min(p.bounds_min.z, v.z)}; p.bounds_max = {std::max(p.bounds_max.x, v.x), std::max(p.bounds_max.y, v.y), std::max(p.bounds_max.z, v.z)}; }
    return p;
}

RenderSettings urp_shader_scene_settings() {
    RenderSettings s = test_scene_settings();
    s.requires_depth_texture = true;    // soft particles
    s.requires_opaque_texture = true;   // distortion
    s.opaque_downsampling = 1;          // 2x bilinear copy
    return s;
}

std::string urp_shader_scene_reference_name(rhi::Backend backend) { return "material-layers" + std::string(rhi::reference_suffix(backend)) + ".rgba"; }

std::string urp_shader_scene_reference_path(rhi::Backend backend) {
    const std::string p = test_scene_reference_path();
    return platform::join(std::string(platform::parent_path(p)), urp_shader_scene_reference_name(backend));
}

bool build_urp_shader_scene(Renderer& renderer, ecs::World& world, UrpShaderScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    std::uint64_t next_id = 5000;
    auto spawn = [&](const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::uint32_t mesh, std::uint32_t material) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = world.create(types);
        scene::Transform* t = world.get<scene::Transform>(e);
        t->position = pos; t->rotation = rot; t->scale = scale;
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, mesh);
        renderer.bind_material(mr->material.id, material);
        out.entities.push_back(e);
        return e;
    };
    // the procedural textures of the scene, by reference for add_material_asset
    std::map<std::string, Image> images;
    images["urp/checker"] = make_image(64, 64, [](float u, float v, float* c) { const bool on = (static_cast<int>(u * 8) + static_cast<int>(v * 8)) % 2 == 0; c[0] = c[1] = c[2] = on ? 0.9f : 0.15f; });
    images["urp/detail"] = make_image(64, 64, [](float u, float v, float* c) { const float n = value_noise(u, v, 8); c[0] = c[1] = c[2] = 0.25f + 0.5f * n; });
    images["urp/detail_normal"] = normal_map(64, 6, [](float u, float v) { return 0.5f + 0.5f * core::detmath::sinf(u * 6.2831853f * 4) * core::detmath::sinf(v * 6.2831853f * 4); });
    images["urp/height"] = make_image(64, 64, [](float u, float v, float* c) { const float r = std::sqrt((u - 0.5f) * (u - 0.5f) + (v - 0.5f) * (v - 0.5f)); c[0] = c[2] = 0; c[1] = 0.5f + 0.5f * core::detmath::cosf(r * 40); });
    images["urp/coat_mask"] = make_image(32, 32, [](float u, float, float* c) { c[0] = u < 0.5f ? 1.0f : 0.35f; c[1] = 1; c[2] = 0; });
    images["urp/flipbook"] = make_image(64, 64, [](float u, float v, float* c) {
        // a 2x2 flipbook: red, green (top row), blue, yellow; each frame a soft disc
        const int fx = u < 0.5f ? 0 : 1, fy = v < 0.5f ? 0 : 1;
        const float cu = std::fmod(u, 0.5f) * 2 - 0.5f, cv = std::fmod(v, 0.5f) * 2 - 0.5f;
        const float a = std::clamp(1.0f - std::sqrt(cu * cu + cv * cv) * 2.2f, 0.0f, 1.0f);
        const float colors[4][3] = {{1, 0.1f, 0.1f}, {0.1f, 1, 0.1f}, {0.1f, 0.2f, 1}, {1, 0.9f, 0.1f}};
        const float* col = colors[fy * 2 + fx];
        c[0] = col[0]; c[1] = col[1]; c[2] = col[2]; c[3] = a;
    });
    images["urp/glow"] = make_image(32, 32, [](float u, float v, float* c) { const float d = std::sqrt((u - 0.5f) * (u - 0.5f) + (v - 0.5f) * (v - 0.5f)) * 2; c[0] = c[1] = c[2] = 1; c[3] = std::clamp(1 - d, 0.0f, 1.0f); });
    images["urp/smoke"] = make_image(32, 32, [](float u, float v, float* c) { c[0] = 0.85f; c[1] = 0.85f; c[2] = 0.9f; c[3] = std::clamp(0.6f + 0.4f * value_noise(u, v, 4), 0.0f, 1.0f) * std::clamp(1.4f - std::fabs(u - 0.5f) * 2.8f, 0.0f, 1.0f); });
    images["urp/wave_normal"] = normal_map(64, 3, [](float u, float v) { return core::detmath::sinf(u * 6.2831853f * 3 + v * 6.2831853f * 2) * 0.5f + 0.5f; });
    // terrain layers: grass, earth stripes, stone, sand; masks with heights; a stone normal map
    images["urp/layer0"] = make_image(64, 64, [](float u, float v, float* c) { const float n = value_noise(u, v, 16); c[0] = 0.18f + 0.1f * n; c[1] = 0.42f + 0.2f * n; c[2] = 0.12f; c[3] = 0.3f; });
    images["urp/layer1"] = make_image(64, 64, [](float u, float v, float* c) { const float s = 0.5f + 0.5f * core::detmath::sinf((u + v * 0.3f) * 6.2831853f * 6); c[0] = 0.38f + 0.12f * s; c[1] = 0.26f + 0.08f * s; c[2] = 0.14f; c[3] = 0.2f; });
    images["urp/layer2"] = make_image(64, 64, [](float u, float v, float* c) { const float n = value_noise(u, v, 8); c[0] = c[1] = c[2] = 0.45f + 0.25f * n; c[3] = 0.6f; });
    images["urp/layer3"] = make_image(64, 64, [](float u, float v, float* c) { const float n = value_noise(u, v, 32); c[0] = 0.78f + 0.1f * n; c[1] = 0.68f + 0.1f * n; c[2] = 0.45f; c[3] = 0.5f; });
    images["urp/mask0"] = make_image(64, 64, [](float u, float v, float* c) { c[0] = 0; c[1] = 1; c[2] = value_noise(u, v, 8); c[3] = 0.25f; });          // metallic, occlusion, height, smoothness
    images["urp/mask1"] = make_image(64, 64, [](float u, float v, float* c) { c[0] = 0; c[1] = 0.8f; c[2] = 0.5f + 0.5f * core::detmath::sinf(u * 6.2831853f * 4) * core::detmath::sinf(v * 6.2831853f * 4); c[3] = 0.1f; });
    images["urp/normal2"] = normal_map(64, 4, [](float u, float v) { return value_noise(u, v, 8); });
    images["urp/control"] = make_image(32, 32, [](float u, float v, float* c) {
        // four bands across the terrain (layer 0 left to layer 3 right), the far half sandier
        const float x = u * 3;
        float w[4] = {std::clamp(1 - std::fabs(x - 0), 0.0f, 1.0f), std::clamp(1 - std::fabs(x - 1), 0.0f, 1.0f), std::clamp(1 - std::fabs(x - 2), 0.0f, 1.0f), std::clamp(1 - std::fabs(x - 3), 0.0f, 1.0f)};
        const float sand = std::clamp((v - 0.6f) * 2.5f, 0.0f, 1.0f);
        for (int k = 0; k < 3; ++k) w[k] *= 1 - sand;
        w[3] = w[3] * (1 - sand) + sand;
        const float sum = w[0] + w[1] + w[2] + w[3];
        for (int k = 0; k < 4; ++k) c[k] = w[k] / sum;
    });
    images["urp/holes"] = make_image(32, 32, [](float u, float v, float* c) { const float d = std::sqrt((u - 0.62f) * (u - 0.62f) + (v - 0.22f) * (v - 0.22f)); c[0] = d < 0.07f ? 0.0f : 1.0f; c[1] = c[2] = c[0]; });
    const MaterialTextureLoader load = [&images](const std::string& ref, Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    std::vector<std::string> issues;
    auto add = [&](const std::string& key, const MaterialAsset& a) { const std::uint32_t m = add_material_asset(renderer.materials(), renderer.textures(), key, a, load, issues); out.materials.push_back(m); return m; };
    // meshes
    out.mesh_sphere = renderer.meshes().add_primitive("urp/sphere", make_sphere(0.5f, 32, 16));
    out.mesh_cube = renderer.meshes().add_primitive("urp/cube", make_cube(1));
    out.mesh_plane = renderer.meshes().add_primitive("urp/plane", make_plane(12, 4));
    out.mesh_terrain = renderer.meshes().add_primitive("urp/terrain", make_terrain_mesh(16, 12, 48, 0.6f));
    // materials
    MaterialAsset ground;
    ground.shader = "Lit";
    ground.surface.base_color = {0.35f, 0.36f, 0.38f, 1};
    ground.surface.smoothness = 0.25f;
    ground.surface.base_map_st = {2, 2, 0, 0};
    ground.textures["_BaseMap"] = "urp/checker";
    const std::uint32_t m_ground = add("urp/ground", ground);
    MaterialAsset coat;
    coat.shader = "ComplexLit";
    coat.surface.base_color = {0.7f, 0.08f, 0.05f, 1};
    coat.surface.smoothness = 0.35f;
    coat.surface.clear_coat = true;
    coat.surface.clear_coat_mask = 1;
    coat.surface.clear_coat_smoothness = 0.95f;
    coat.textures["_ClearCoatMap"] = "urp/coat_mask";
    const std::uint32_t m_coat = add("urp/complex-lit", coat);
    MaterialAsset detail;
    detail.shader = "Lit";
    detail.surface.base_color = {0.85f, 0.75f, 0.6f, 1};
    detail.surface.smoothness = 0.4f;
    detail.surface.detail_albedo_scale = 1.5f;  // _DETAIL_SCALED
    detail.surface.detail_normal_scale = 1;
    detail.surface.detail_albedo_map_st = {3, 3, 0, 0};
    detail.surface.parallax = 0.06f;
    detail.textures["_DetailAlbedoMap"] = "urp/detail";
    detail.textures["_DetailNormalMap"] = "urp/detail_normal";
    detail.textures["_ParallaxMap"] = "urp/height";
    detail.textures["_BaseMap"] = "urp/checker";
    const std::uint32_t m_detail = add("urp/lit-detail", detail);
    MaterialAsset glass;
    glass.shader = "Lit";
    glass.surface.base_color = {0.15f, 0.35f, 0.9f, 0.3f};
    glass.surface.smoothness = 0.92f;
    glass.surface.surface = SurfaceType::Transparent;  // alpha blend that keeps the highlight (_BlendModePreserveSpecular, on by default): _ALPHAPREMULTIPLY_ON
    const std::uint32_t m_glass = add("urp/lit-preserve-specular", glass);
    MaterialAsset flip;
    flip.shader = "ParticlesUnlit";
    flip.particle.surface = SurfaceType::Transparent;
    flip.particle.flipbook_blending = true;
    flip.textures["_BaseMap"] = "urp/flipbook";
    const std::uint32_t m_flip = add("urp/particles-flipbook", flip);
    MaterialAsset glow;
    glow.shader = "ParticlesLit";
    glow.particle.surface = SurfaceType::Transparent;
    glow.particle.blend = BlendMode::Additive;
    glow.particle.preserve_specular = false;
    glow.particle.base_color = {1, 0.45f, 0.1f, 1};
    glow.particle.smoothness = 0.5f;
    glow.particle.emission_color = {0.6f, 0.25f, 0.05f, 1};
    glow.textures["_BaseMap"] = "urp/glow";
    glow.textures["_EmissionMap"] = "urp/glow";
    const std::uint32_t m_glow = add("urp/particles-additive", glow);
    MaterialAsset soft;
    soft.shader = "ParticlesUnlit";
    soft.particle.surface = SurfaceType::Transparent;
    soft.particle.soft_particles = true;
    soft.particle.soft_particles_near = 0;
    soft.particle.soft_particles_far = 0.8f;
    soft.particle.color_mode = ParticleColorMode::Overlay;
    soft.textures["_BaseMap"] = "urp/smoke";
    const std::uint32_t m_soft = add("urp/particles-soft", soft);
    MaterialAsset mult;
    mult.shader = "ParticlesUnlit";
    mult.particle.surface = SurfaceType::Transparent;
    mult.particle.blend = BlendMode::Multiply;
    mult.particle.base_color = {0.3f, 0.6f, 1, 1};
    mult.textures["_BaseMap"] = "urp/glow";
    const std::uint32_t m_mult = add("urp/particles-multiply", mult);
    MaterialAsset dist;
    dist.shader = "ParticlesSimpleLit";
    dist.particle.surface = SurfaceType::Transparent;
    dist.particle.distortion = true;
    dist.particle.distortion_strength = 1.5f;
    dist.particle.distortion_blend = 0.6f;
    dist.particle.base_color = {0.8f, 0.9f, 1, 0.7f};
    dist.particle.specular_highlights = true;
    dist.particle.spec_color = {0.6f, 0.6f, 0.6f, 1};
    dist.particle.smoothness = 0.8f;
    dist.textures["_BumpMap"] = "urp/wave_normal";
    const std::uint32_t m_dist = add("urp/particles-distortion", dist);
    MaterialAsset terrain;
    terrain.shader = "TerrainLit";
    terrain.terrain.enable_height_blend = true;
    terrain.terrain.height_transition = 0.2f;
    terrain.terrain.terrain_size = {16, 12};
    terrain.terrain.basemap_distance = 19;
    terrain.terrain.basemap_resolution = 256;
    for (int i = 0; i < 4; ++i) {
        TerrainLayerProperties l;
        l.tile_size = {2.5f + static_cast<float>(i), 2.5f + static_cast<float>(i)};
        l.smoothness = 0.2f + 0.1f * static_cast<float>(i);
        l.metallic = i == 2 ? 0.1f : 0.0f;
        l.normal_scale = 1;
        l.smoothness_source = i == 1 ? TerrainSmoothnessSource::DiffuseAlpha : TerrainSmoothnessSource::Constant;
        terrain.terrain.layers.push_back(l);
        terrain.textures["_Splat" + std::to_string(i)] = "urp/layer" + std::to_string(i);
    }
    terrain.textures["_Mask0"] = "urp/mask0";
    terrain.textures["_Mask1"] = "urp/mask1";
    terrain.textures["_Normal2"] = "urp/normal2";
    terrain.textures["_Control"] = "urp/control";
    terrain.textures["_TerrainHolesTexture"] = "urp/holes";
    const std::uint32_t m_terrain = add("urp/terrain-lit", terrain);
    MaterialAsset checker_lit;
    checker_lit.shader = "Lit";
    checker_lit.textures["_BaseMap"] = "urp/checker";
    checker_lit.surface.smoothness = 0.3f;
    const std::uint32_t m_checker = add("urp/checker", checker_lit);
    if (!issues.empty()) { error = issues.front(); return false; }
    // particle quads (URP's particle vertex streams)
    const float full[4] = {0, 0, 1, 1}, white[4] = {1, 1, 1, 1};
    const float frame0[4] = {0, 0, 0.5f, 0.5f}, frame1[4] = {0.5f, 0, 1, 0.5f};
    const ParticleQuad q_flip = make_particle_quad({0, 0, 0}, 0.9f, 0.9f, frame0, frame1, 0.35f, white);
    const ParticleQuad q_full = make_particle_quad({0, 0, 0}, 1.1f, 1.1f, full, full, 0, white);
    const float tint[4] = {0.9f, 0.6f, 0.3f, 0.85f};
    const ParticleQuad q_soft = make_particle_quad({0, 0, 0}, 1.6f, 1.4f, full, full, 0, tint);
    out.mesh_particle_flip = renderer.meshes().add_vertices("urp/quad-flipbook", q_flip.vertices, q_flip.indices);
    out.mesh_particle = renderer.meshes().add_vertices("urp/quad", q_full.vertices, q_full.indices);
    out.mesh_particle_soft = renderer.meshes().add_vertices("urp/quad-soft", q_soft.vertices, q_soft.indices);
    // a particle renderer casts no shadow by default: of the particle quads only the flipbook one casts
    (void)spawn({0, 0, 3}, {}, {1, 1, 1}, out.mesh_plane, m_ground);
    (void)spawn({0, 0, -9}, {}, {1, 1, 1}, out.mesh_terrain, m_terrain);
    (void)spawn({-3.6f, 0.55f, 0.5f}, {}, {1.1f, 1.1f, 1.1f}, out.mesh_sphere, m_coat);
    (void)spawn({-2.0f, 0.5f, 0.3f}, quat_from_euler_degrees(0, 30, 0), {1, 1, 1}, out.mesh_cube, m_detail);
    (void)spawn({-0.5f, 0.55f, 0.6f}, {}, {1.1f, 1.1f, 1.1f}, out.mesh_sphere, m_glass);
    (void)spawn({1.0f, 1.55f, 1.6f}, {}, {1, 1, 1}, out.mesh_particle_flip, m_flip);  // the one particle quad that casts: pins ParticlesShadowCasterPass's flipbook-blended clip
    world.get<MeshRenderer>(spawn({2.1f, 1.0f, 1.0f}, {}, {1, 1, 1}, out.mesh_particle, m_glow))->shadow_casting_mode = ShadowCastingMode::Off;
    world.get<MeshRenderer>(spawn({0.9f, 0.35f, -0.8f}, {}, {1, 1, 1}, out.mesh_particle_soft, m_soft))->shadow_casting_mode = ShadowCastingMode::Off;  // stands in the ground: the soft fade
    world.get<MeshRenderer>(spawn({-1.3f, 1.45f, 1.0f}, {}, {0.8f, 0.8f, 0.8f}, out.mesh_particle, m_mult))->shadow_casting_mode = ShadowCastingMode::Off;
    (void)spawn({3.5f, 0.55f, -0.6f}, quat_from_euler_degrees(0, 20, 0), {1.1f, 1.1f, 1.1f}, out.mesh_cube, m_checker);
    world.get<MeshRenderer>(spawn({3.4f, 0.75f, 0.6f}, {}, {1.4f, 1.4f, 1.4f}, out.mesh_particle, m_dist))->shadow_casting_mode = ShadowCastingMode::Off;
    {
        const ecs::TypeId extra[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Light>()};
        out.sun = world.create(extra);
        scene::Transform* t = world.get<scene::Transform>(out.sun);
        t->position = {0, 10, 0}; t->rotation = quat_from_euler_degrees(-40, 55, 0);
        Light* sun = world.get<Light>(out.sun);
        sun->kind = LightKind::Directional; set_reference_intensity(*sun, 2.2f); sun->color = {1, 0.95f, 0.88f, 1}; sun->shadows = true;
        const ecs::Entity lamp = world.create(extra);
        world.get<scene::Transform>(lamp)->position = {-2.5f, 1.6f, 2.0f};
        Light* l = world.get<Light>(lamp);
        l->kind = LightKind::Point; set_reference_intensity(*l, 5); l->range = 6; l->color = {1, 0.7f, 0.4f, 1}; l->shadows = false;
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
        out.camera = world.create(extra);
        scene::Transform* t = world.get<scene::Transform>(out.camera);
        t->position = {0, 3.6f, 8.5f}; t->rotation = quat_from_euler_degrees(-20, 0, 0);
        Camera* cam = world.get<Camera>(out.camera);
        cam->fov = 55; cam->clear_color = {0.09f, 0.1f, 0.13f, 1}; cam->msaa = 4; cam->clear_flags = CameraClearFlags::SolidColor;
    }
    world.advance_tick();
    return true;
}

RenderSettings stencil_queue_scene_settings(std::uint32_t msaa) {
    RenderSettings s = test_scene_settings();
    s.shadows = false;
    s.msaa = msaa == 4 ? 4u : 1u;
    s.requires_depth_texture = true;
    s.requires_opaque_texture = true;
    s.opaque_downsampling = 0;
    s.stencil = true;
    return s;
}

std::string stencil_queue_scene_reference_name(std::uint32_t msaa, rhi::Backend backend) {
    return (msaa == 4 ? "stencil-queue-4x" : "stencil-queue-1x") + std::string(rhi::reference_suffix(backend)) + ".rgba";
}

std::string stencil_queue_scene_reference_path(std::uint32_t msaa, rhi::Backend backend) {
    const std::string p = test_scene_reference_path();
    return platform::join(std::string(platform::parent_path(p)), stencil_queue_scene_reference_name(msaa, backend));
}

bool build_stencil_queue_scene(Renderer& renderer, ecs::World& world, StencilQueueScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    renderer.configure_stencil(true);
    std::uint64_t next_id = 6000;
    auto spawn = [&](const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::uint32_t mesh, std::uint32_t material, std::uint64_t& mat_id) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = world.create(types);
        scene::Transform* t = world.get<scene::Transform>(e);
        t->position = pos; t->rotation = rot; t->scale = scale;
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++;
        mat_id = next_id++;
        mr->material.id = mat_id;
        mr->shadow_casting_mode = ShadowCastingMode::Off;
        renderer.bind_mesh(mr->mesh.id, mesh);
        renderer.bind_material(mr->material.id, material);
        return e;
    };
    const std::uint32_t mesh_cube = renderer.meshes().add_primitive("sq/cube", make_cube(1.2f));
    const std::uint32_t mesh_plane = renderer.meshes().add_primitive("sq/plane", make_plane(18.0f, 1));
    std::vector<std::string> issues;
    const MaterialTextureLoader no_tex = [](const std::string&, Image&) { return false; };
    auto add = [&](const std::string& key, const MaterialAsset& a) { return add_material_asset(renderer.materials(), renderer.textures(), key, a, no_tex, issues); };

    MaterialAsset floor_mat;
    floor_mat.shader = "Lit";
    floor_mat.surface.base_color = {0.14f, 0.15f, 0.18f, 1.0f};
    floor_mat.surface.smoothness = 0.15f;
    const std::uint32_t m_floor = add("sq/floor", floor_mat);

    MaterialAsset left_mat;
    left_mat.shader = "Lit";
    left_mat.queue = 2000;
    left_mat.surface.base_color = {0.92f, 0.45f, 0.12f, 1.0f};
    left_mat.surface.smoothness = 0.25f;
    const std::uint32_t m_left = add("sq/left-cube", left_mat);

    MaterialAsset right_mat;
    right_mat.shader = "Lit";
    right_mat.queue = 2990;
    right_mat.surface.base_color = {0.92f, 0.45f, 0.12f, 1.0f};
    right_mat.surface.smoothness = 0.25f;
    right_mat.surface.stencil_compare = StencilCompare::Always;
    right_mat.surface.stencil_pass = StencilOp::Replace;
    right_mat.surface.stencil_ref = 8;
    const std::uint32_t m_right = add("sq/right-cube", right_mat);

    MaterialAsset water_mat;
    water_mat.shader = std::string(kJageWater);
    water_mat.water.kind = WaterSurfaceKind::Lake;
    water_mat.water.deep_color = {0.02f, 0.06f, 0.22f, 1.0f};
    water_mat.water.scatter_color = {0.02f, 0.12f, 0.20f, 1.0f};
    water_mat.water.shallow_color = {0.12f, 0.72f, 0.68f, 1.0f};
    water_mat.water.clarity = 2.0f;
    water_mat.water.shore_fade = 0.75f;
    water_mat.water.refraction = 0.04f;
    water_mat.water.foam = 0.0f;
    water_mat.water.normal_strength = 0.0f;
    water_mat.water.render_queue = 3000;
    const std::uint32_t m_water = add("sq/water", water_mat);

    MaterialAsset overlay_mat;
    overlay_mat.shader = "Unlit";
    overlay_mat.queue = 3010;
    overlay_mat.surface.surface = SurfaceType::Transparent;
    overlay_mat.surface.base_color = {0.12f, 0.95f, 0.25f, 0.55f};
    overlay_mat.surface.stencil_compare = StencilCompare::Equal;
    overlay_mat.surface.stencil_ref = 8;
    overlay_mat.surface.stencil_read_mask = 255;
    overlay_mat.surface.stencil_write_mask = 0;
    const std::uint32_t m_overlay = add("sq/overlay", overlay_mat);
    if (!issues.empty()) { error = issues.front(); return false; }

    out.floor = spawn({0, -3.0f, 0}, {}, {1, 1, 1}, mesh_plane, m_floor, out.mat_floor);
    out.left_cube = spawn({-1.5f, -0.75f, 0}, {}, {1, 1, 1}, mesh_cube, m_left, out.mat_left);
    out.right_cube = spawn({1.5f, -0.75f, 0}, {}, {1, 1, 1}, mesh_cube, m_right, out.mat_right);
    out.water = spawn({0, 0.0f, 0}, {}, {1, 1, 1}, mesh_plane, m_water, out.mat_water);
    out.overlay = spawn({0, 0.05f, 0}, {}, {1, 1, 1}, mesh_plane, m_overlay, out.mat_overlay);

    {
        const ecs::TypeId extra[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Light>()};
        out.sun = world.create(extra);
        scene::Transform* t = world.get<scene::Transform>(out.sun);
        t->position = {0, 10, 0}; t->rotation = quat_from_euler_degrees(-45, 35, 0);
        Light* sun = world.get<Light>(out.sun);
        sun->kind = LightKind::Directional; set_reference_intensity(*sun, 2.2f); sun->color = {1, 0.96f, 0.9f, 1}; sun->shadows = false;
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
        out.camera = world.create(extra);
        scene::Transform* t = world.get<scene::Transform>(out.camera);
        t->position = {0, 4.0f, 5.2f}; t->rotation = quat_from_euler_degrees(-38, 0, 0);
        Camera* cam = world.get<Camera>(out.camera);
        cam->fov = 45; cam->clear_color = {0.09f, 0.1f, 0.13f, 1}; cam->msaa = 1; cam->clear_flags = CameraClearFlags::SolidColor;
    }
    world.advance_tick();
    return true;
}

}  // namespace jage::renderer
