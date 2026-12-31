// source: own, manual 15 "The decal scene and its references"

// The decals' test scene: one projector per decal rule on procedural textures, so it builds anywhere.
#include <algorithm>
#include <cmath>
#include <map>

#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/core/detmath.hpp"

namespace jage::renderer {
namespace {
using assets::Image;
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
// a tangent-space normal map of a height function (u right, v down in the image; green up the image)
template <typename H> Image normal_map(std::uint32_t size, float strength, H height) {
    return make_image(size, size, [&](float u, float v, float* c) {
        const float e = 1.0f / static_cast<float>(size);
        const float dx = (height(u + e, v) - height(u - e, v)) * strength, dy = (height(u, v - e) - height(u, v + e)) * strength;
        const float l = std::sqrt(dx * dx + dy * dy + 1);
        c[0] = -dx / l * 0.5f + 0.5f; c[1] = -dy / l * 0.5f + 0.5f; c[2] = 1 / l * 0.5f + 0.5f; c[3] = 1;
    });
}
float smooth_edge(float d, float w) { return std::clamp(0.5f - d / w, 0.0f, 1.0f); }
// a unit quad facing +y with uv 0 to 1 (JAGE's top-down uv: v = 0 at -z), the decal mesh
assets::MeshPrimitive make_decal_quad() {
    assets::MeshPrimitive p;
    p.name = "decal-quad";
    for (int k = 0; k < 4; ++k) {
        const float u = static_cast<float>(k & 1), v = static_cast<float>(k >> 1);
        p.positions.push_back({u - 0.5f, 0, v - 0.5f});
        p.normals.push_back({0, 1, 0});
        p.tangents.push_back({1, 0, 0, 1});
        p.uv0.push_back({u, v});
        p.colors.push_back({1, 1, 1, 1});
    }
    p.indices = {0, 2, 1, 1, 2, 3};
    p.bounds_min = {-0.5f, 0, -0.5f};
    p.bounds_max = {0.5f, 0, 0.5f};
    return p;
}
}  // namespace

RenderSettings decal_scene_settings(std::string_view profile) { return profile.empty() ? test_scene_settings() : test_scene_settings(profile); }

std::string decal_scene_reference_name(DecalTechnique technique, rhi::Backend backend, std::string_view profile) {
    std::string name = std::string("decals-") + (technique == DecalTechnique::DBuffer ? "dbuffer" : "screen-space");
    if (!profile.empty()) name += "-" + std::string(profile);
    return name + std::string(rhi::reference_suffix(backend)) + ".rgba";
}

std::string decal_scene_reference_path(DecalTechnique technique, rhi::Backend backend, std::string_view profile) {
    const std::string p = test_scene_reference_path();
    return platform::join(std::string(platform::parent_path(p)), decal_scene_reference_name(technique, backend, profile));
}

bool build_decal_scene(Renderer& renderer, ecs::World& world, DecalScene& out, DecalSettings::Technique technique, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    std::uint64_t next_id = 9000;
    std::vector<std::string> issues;
    // the surfaces
    std::map<std::string, Image> images;
    images["decals/checker"] = make_image(64, 64, [](float u, float v, float* c) { const bool on = (static_cast<int>(u * 8) + static_cast<int>(v * 8)) % 2 == 0; c[0] = c[1] = c[2] = on ? 0.82f : 0.32f; });
    images["decals/arrow"] = make_image(64, 64, [](float u, float v, float* c) {
        // an orange arrow pointing up the image (its tip at the top), transparent around it
        const float shaft = std::max(std::fabs(u - 0.5f) - 0.1f, std::max(0.42f - v, v - 0.92f));
        const float head = std::max(std::fabs(u - 0.5f) - (v - 0.08f) * 1.0f, std::max(0.08f - v, v - 0.45f));
        c[0] = 1; c[1] = 0.45f; c[2] = 0.05f; c[3] = smooth_edge(std::min(shaft, head), 0.03f);
    });
    images["decals/plate"] = make_image(64, 64, [](float u, float v, float* c) {
        const float rx = std::fmod(u * 4, 1.0f) - 0.5f, ry = std::fmod(v * 4, 1.0f) - 0.5f;
        const bool rivet = rx * rx + ry * ry < 0.04f;
        c[0] = rivet ? 0.8f : 0.25f; c[1] = rivet ? 0.8f : 0.32f; c[2] = rivet ? 0.85f : 0.45f;
        c[3] = smooth_edge(std::max(std::fabs(u - 0.5f), std::fabs(v - 0.5f)) - 0.46f, 0.02f);
    });
    images["decals/plate_normal"] = normal_map(64, 3, [](float u, float v) { const float rx = std::fmod(u * 4, 1.0f) - 0.5f, ry = std::fmod(v * 4, 1.0f) - 0.5f; return std::clamp(0.2f - std::sqrt(rx * rx + ry * ry), 0.0f, 1.0f); });
    images["decals/plate_mask"] = make_image(32, 32, [](float u, float, float* c) { c[0] = u < 0.5f ? 1.0f : 0.0f; c[1] = 1; c[2] = 0; c[3] = u < 0.5f ? 0.85f : 0.2f; });  // metallic r, occlusion g, smoothness a
    images["decals/plate_emission"] = make_image(32, 32, [](float, float v, float* c) { const float s = std::fabs(v - 0.5f) < 0.06f ? 1.0f : 0.0f; c[0] = 0.1f * s; c[1] = 0.9f * s; c[2] = 1.0f * s; });
    images["decals/ring"] = make_image(64, 64, [](float u, float v, float* c) { const float d = std::sqrt((u - 0.5f) * (u - 0.5f) + (v - 0.5f) * (v - 0.5f)); c[0] = 0.15f; c[1] = 0.75f; c[2] = 0.3f; c[3] = smooth_edge(std::fabs(d - 0.3f) - 0.12f, 0.03f); });
    images["decals/ring_normal"] = normal_map(64, 4, [](float u, float v) { const float d = std::sqrt((u - 0.5f) * (u - 0.5f) + (v - 0.5f) * (v - 0.5f)); return 0.5f + 0.5f * core::detmath::cosf(d * 40); });
    images["decals/dots"] = make_image(64, 64, [](float u, float v, float* c) { const float rx = std::fmod(u * 3, 1.0f) - 0.5f, ry = std::fmod(v * 3, 1.0f) - 0.5f; c[0] = 0.9f; c[1] = 0.1f; c[2] = 0.7f; c[3] = smooth_edge(std::sqrt(rx * rx + ry * ry) - 0.3f, 0.05f); });
    images["decals/atlas"] = make_image(64, 64, [](float u, float v, float* c) {
        // With v up the bottom cells are red and green, the top blue and yellow.
        const bool right = u >= 0.5f, top = v < 0.5f;
        const float colors[4][3] = {{0.95f, 0.1f, 0.1f}, {0.1f, 0.85f, 0.15f}, {0.15f, 0.25f, 0.95f}, {0.95f, 0.85f, 0.1f}};
        const float* col = colors[(top ? 2 : 0) + (right ? 1 : 0)];
        const float cu = std::fmod(u, 0.5f) * 2 - 0.5f, cv = std::fmod(v, 0.5f) * 2 - 0.5f;
        c[0] = col[0]; c[1] = col[1]; c[2] = col[2]; c[3] = smooth_edge(std::sqrt(cu * cu + cv * cv) - 0.4f, 0.04f);
    });
    images["decals/star"] = make_image(64, 64, [](float u, float v, float* c) {
        const float x = u - 0.5f, y = v - 0.5f, a = core::detmath::atan2f(y, x), r = std::sqrt(x * x + y * y);
        const float star = r - (0.22f + 0.12f * core::detmath::cosf(a * 5));
        c[0] = star < 0 ? 1.0f : 0.85f; c[1] = star < 0 ? 0.95f : 0.1f; c[2] = star < 0 ? 0.3f : 0.1f; c[3] = smooth_edge(std::max(std::fabs(x), std::fabs(y)) - 0.45f, 0.02f);
    });
    images["decals/square_red"] = make_image(16, 16, [](float, float, float* c) { c[0] = 0.9f; c[1] = 0.12f; c[2] = 0.1f; c[3] = 1; });
    images["decals/square_blue"] = make_image(16, 16, [](float, float, float* c) { c[0] = 0.1f; c[1] = 0.25f; c[2] = 0.95f; c[3] = 1; });
    const MaterialTextureLoader load = [&images](const std::string& ref, Image& img) { const auto it = images.find(ref); if (it == images.end()) return false; img = it->second; return true; };
    auto surface = [&](const std::string& key, const MaterialAsset& a) { return add_material_asset(renderer.materials(), renderer.textures(), key, a, load, issues); };
    auto decal = [&](const std::string& key, const MaterialAsset& a) { const std::uint32_t m = add_decal_material_asset(renderer.decal_materials(), renderer.textures(), key, a, load, issues); out.decal_materials[key] = m; return m; };
    const std::uint32_t mesh_plane = renderer.meshes().add_primitive("decals/plane", make_plane(12, 4));
    const std::uint32_t mesh_cube = renderer.meshes().add_primitive("decals/cube", make_cube(1));
    const std::uint32_t mesh_sphere = renderer.meshes().add_primitive("decals/sphere", make_sphere(0.5f, 32, 16));
    const std::uint32_t mesh_quad = renderer.meshes().add_primitive("decals/quad", make_decal_quad());
    MaterialAsset ground;
    ground.shader = "Lit";
    ground.surface.base_color = {0.6f, 0.6f, 0.62f, 1};
    ground.surface.smoothness = 0.2f;
    ground.surface.base_map_st = {3, 3, 0, 0};
    ground.textures["_BaseMap"] = "decals/checker";
    const std::uint32_t m_ground = surface("decals/ground", ground);
    MaterialAsset wall;
    wall.shader = "Lit";
    wall.surface.base_color = {0.72f, 0.7f, 0.66f, 1};
    wall.surface.smoothness = 0.35f;
    const std::uint32_t m_wall = surface("decals/wall", wall);
    MaterialAsset sphere;
    sphere.shader = "Lit";
    sphere.surface.base_color = {0.85f, 0.85f, 0.88f, 1};
    sphere.surface.smoothness = 0.6f;
    const std::uint32_t m_sphere = surface("decals/sphere", sphere);
    MaterialAsset simple;
    simple.shader = "SimpleLit";
    simple.surface.base_color = {0.55f, 0.75f, 0.6f, 1};
    simple.surface.smoothness = 0.5f;
    const std::uint32_t m_simple = surface("decals/simple-lit", simple);
    MaterialAsset unlit;
    unlit.shader = "Unlit";
    unlit.surface.base_color = {0.8f, 0.8f, 0.5f, 1};
    const std::uint32_t m_unlit = surface("decals/unlit", unlit);
    MaterialAsset glass;
    glass.shader = "Lit";
    glass.surface.base_color = {0.5f, 0.75f, 0.95f, 0.45f};
    glass.surface.smoothness = 0.9f;
    glass.surface.surface = SurfaceType::Transparent;
    const std::uint32_t m_glass = surface("decals/glass", glass);
    // the decal materials
    MaterialAsset arrow;
    arrow.shader = "Decal";
    arrow.decal.affects_normal = false;
    arrow.textures["Base_Map"] = "decals/arrow";
    const std::uint32_t d_arrow = decal("decals/arrow", arrow);
    MaterialAsset plate;
    plate.shader = "Decal";
    plate.decal.normal_blend = 1;
    plate.decal.affects_maos = true;
    plate.decal.metallic = 1; plate.decal.ambient_occlusion = 1; plate.decal.smoothness = 1;
    plate.decal.affects_emission = true;
    plate.decal.emission_color = {2, 2, 2, 1};
    plate.textures["Base_Map"] = "decals/plate"; plate.textures["Normal_Map"] = "decals/plate_normal"; plate.textures["Mask_Map"] = "decals/plate_mask"; plate.textures["Emission_Map"] = "decals/plate_emission";
    const std::uint32_t d_plate = decal("decals/plate", plate);
    MaterialAsset ring;
    ring.shader = "Decal";
    ring.decal.angle_fade = true;
    ring.decal.normal_blend = 0.8f;
    ring.textures["Base_Map"] = "decals/ring"; ring.textures["Normal_Map"] = "decals/ring_normal";
    const std::uint32_t d_ring = decal("decals/ring", ring);
    MaterialAsset dots;
    dots.shader = "Decal";
    dots.decal.affects_normal_blend = false;  // overrides the normal wherever it projects
    dots.textures["Base_Map"] = "decals/dots";
    const std::uint32_t d_dots = decal("decals/dots", dots);
    MaterialAsset atlas;
    atlas.shader = "Decal";
    atlas.textures["Base_Map"] = "decals/atlas";
    const std::uint32_t d_atlas = decal("decals/atlas", atlas);
    MaterialAsset red;
    red.shader = "Decal";
    red.decal.draw_order = 1;  // on top of the blue one by its draw order alone: at equal orders the blue key ("order-b") sorts after it and would draw on top
    red.textures["Base_Map"] = "decals/square_red";
    const std::uint32_t d_red = decal("decals/order-a-red", red);
    MaterialAsset blue;
    blue.shader = "Decal";
    blue.textures["Base_Map"] = "decals/square_blue";
    const std::uint32_t d_blue = decal("decals/order-b-blue", blue);
    MaterialAsset sticker;
    sticker.shader = "Decal";
    sticker.decal.mesh_bias_type = DecalMeshBiasType::ViewBias;
    sticker.decal.mesh_view_bias = 0.02f;
    sticker.textures["Base_Map"] = "decals/star";
    const std::uint32_t d_sticker = decal("decals/sticker", sticker);
    if (!issues.empty()) { error = issues.front(); return false; }
    auto renderer_entity = [&](const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::uint32_t mesh, std::uint32_t material, std::uint32_t layers, bool decal_material) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = world.create(types);
        scene::Transform* t = world.get<scene::Transform>(e);
        t->position = pos; t->rotation = rot; t->scale = scale;
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++; mr->layers = layers;
        renderer.bind_mesh(mr->mesh.id, mesh);
        if (decal_material) renderer.bind_decal_material(mr->material.id, material); else renderer.bind_material(mr->material.id, material);
        out.entities.push_back(e);
        return e;
    };
    (void)renderer_entity({0, 0, 0}, {}, {1, 1, 1}, mesh_plane, m_ground, 1, false);
    (void)renderer_entity({0, 1.5f, -2.5f}, {}, {9, 3, 0.2f}, mesh_cube, m_wall, 1, false);
    (void)renderer_entity({2.4f, 0.6f, -0.2f}, {}, {1.2f, 1.2f, 1.2f}, mesh_sphere, m_sphere, 2, false);  // off the layers decal's layer
    (void)renderer_entity({-2.3f, 0.5f, 0.2f}, quat_from_euler_degrees(0, 20, 0), {1, 1, 1}, mesh_cube, m_simple, 1, false);
    (void)renderer_entity({-0.6f, 0.35f, -1.2f}, {}, {0.7f, 0.7f, 0.7f}, mesh_cube, m_unlit, 1, false);
    (void)renderer_entity({0.95f, 0.45f, 1.7f}, {}, {0.9f, 0.9f, 0.9f}, mesh_sphere, m_glass, 1, false);  // transparent: no decal reaches it
    // A decal mesh on the box's top (a quad facing +y).
    (void)renderer_entity({-2.3f, 1.0f, 0.2f}, quat_from_euler_degrees(0, 20, 0), {0.8f, 1, 0.8f}, mesh_quad, d_sticker, 1, true);
    // the projectors: JAGE projects along the entity's -z, a pitch of -90 looks straight down
    auto projector = [&](const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::uint32_t material, const DecalProjector& p) {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<DecalProjector>()};
        const ecs::Entity e = world.create(types);
        scene::Transform* t = world.get<scene::Transform>(e);
        t->position = pos; t->rotation = rot; t->scale = scale;
        DecalProjector* d = world.get<DecalProjector>(e);
        *d = p;
        d->material.id = next_id++;
        renderer.bind_decal_material(d->material.id, material);
        out.projectors.push_back(e);
        return e;
    };
    const schema::Quat down = quat_from_euler_degrees(-90, 0, 0);
    DecalProjector p;
    p.size = {1.6f, 1.6f, 1};
    (void)projector({0, 0.5f, 1.4f}, down, {1, 1, 1}, d_arrow, p);                  // alpha shape on the ground
    p = DecalProjector{};
    p.size = {1.5f, 1.1f, 1.2f};
    (void)projector({-1.4f, 1.55f, -1.7f}, {}, {1, 1, 1}, d_plate, p);              // the panel on the wall: normal, MAOS, emission
    p = DecalProjector{};
    p.size = {1.8f, 1.8f, 3};
    p.pivot = {0, 0, -1.5f};
    p.start_angle_fade = 0; p.end_angle_fade = 90;  // the ground and wall fall at one and two thirds
    (void)projector({1.2f, 1.6f, -1.55f}, quat_from_euler_degrees(-60, 0, 0), {1, 1, 1}, d_ring, p);  // across the corner: the angle fade (ground 30, wall 60 degrees from the decal's backward)
    p = DecalProjector{};
    p.size = {1.5f, 1.5f, 1};
    p.draw_distance = 8.5f; p.start_fade = 0.5f;
    (void)projector({-3.4f, 0.5f, -1.0f}, down, {1, 1, 1}, d_dots, p);               // the distance fade
    p = DecalProjector{};
    p.size = {0.9f, 0.9f, 1};
    (void)projector({1.0f, 0.5f, 2.4f}, down, {1, 1, 1}, d_red, p);                 // draw order: red (1) over blue (0)
    (void)projector({1.4f, 0.5f, 2.7f}, down, {1, 1, 1}, d_blue, p);
    p = DecalProjector{};
    p.size = {2.6f, 2.6f, 2.5f};
    p.rendering_layers = 1;
    (void)projector({2.4f, 1.6f, -0.2f}, down, {1, 1, 1}, d_dots, p);                // decal layers: the sphere (layer 2) keeps its look
    p = DecalProjector{};
    p.size = {1.1f, 1.1f, 1};
    p.uv_scale = {0.5f, 0.5f}; p.uv_bias = {0.5f, 0.5f};
    (void)projector({-1.2f, 0.5f, 2.5f}, down, {1, 1, 1}, d_atlas, p);              // the atlas's top right cell (yellow)
    p = DecalProjector{};
    p.size = {0.5f, 0.5f, 1};
    p.scale_mode = DecalScaleMode::InheritFromHierarchy;
    (void)projector({-2.6f, 0.5f, 1.9f}, down, {2, 1, 1}, d_atlas, p);              // the transform's scale: one metre wide
    p = DecalProjector{};
    p.size = {1.0f, 1.0f, 2};
    p.opacity = 0.6f;
    (void)projector({0.95f, 1.5f, 1.7f}, down, {1, 1, 1}, d_dots, p);                // over the glass sphere: only the ground under it
    p = DecalProjector{};
    p.size = {0.9f, 0.9f, 1.5f};
    (void)projector({-0.6f, 1.2f, -1.2f}, down, {1, 1, 1}, d_ring, p);               // the Unlit cube's top
    // the feature, the lights, the camera
    DecalSettings settings;
    settings.technique = technique;
    settings.decal_layers = true;
    renderer.add_feature(std::make_unique<DecalFeature>(settings));
    {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Light>()};
        out.sun = world.create(types);
        world.get<scene::Transform>(out.sun)->rotation = quat_from_euler_degrees(-50, 30, 0);
        Light* sun = world.get<Light>(out.sun);
        sun->kind = LightKind::Directional; set_reference_intensity(*sun, 2.2f); sun->color = {1, 0.96f, 0.88f, 1}; sun->shadows = true;
        out.lamp = world.create(types);
        world.get<scene::Transform>(out.lamp)->position = {-1.0f, 1.6f, -1.2f};
        Light* lamp = world.get<Light>(out.lamp);
        lamp->kind = LightKind::Point; set_reference_intensity(*lamp, 4); lamp->range = 4; lamp->color = {1, 0.65f, 0.35f, 1}; lamp->shadows = false;
    }
    {
        const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
        out.camera = world.create(types);
        scene::Transform* t = world.get<scene::Transform>(out.camera);
        t->position = {0, 2.4f, 6.2f};
        t->rotation = quat_from_euler_degrees(-18, 0, 0);
        Camera* cam = world.get<Camera>(out.camera);
        cam->fov = 55; cam->layers = 0xFFFFFFFFu; cam->clear_color = {0.09f, 0.1f, 0.13f, 1}; cam->msaa = 4;
    }
    world.advance_tick();
    return true;
}

}  // namespace jage::renderer
