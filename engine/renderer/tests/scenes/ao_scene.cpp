#include "jage/renderer/ambient_occlusion_scene.hpp"
// source: li2023, reed2013, w3c2026, own, manual 15 "Ambient occlusion scenes"

// The ambient occlusion's acceptance scenes, their CPU reference, `jage ao` and the test-scene probe (manual 15, "Ambient occlusion scenes").
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/core/detmath.hpp"
#include "probe_failure.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
constexpr double kPi = 3.14159265358979323846;

ecs::Entity place(ecs::World& w, const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::span<const ecs::TypeId> extra) {
    std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>()};
    types.insert(types.end(), extra.begin(), extra.end());
    const ecs::Entity e = w.create(types);
    scene::Transform* t = w.get<scene::Transform>(e);
    t->position = pos; t->rotation = rot; t->scale = scale;
    return e;
}

std::uint32_t next_random(std::uint32_t& state) { state = state * 1664525u + 1013904223u; return state >> 8; }
float unit_random(std::uint32_t& state) { return static_cast<float>(next_random(state) & 0xFFFFu) / 65535.0f; }

std::vector<std::uint8_t> leaf_texture(std::uint32_t size) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(size) * size * 4);
    for (std::uint32_t y = 0; y < size; ++y) for (std::uint32_t x = 0; x < size; ++x) {
        const double u = (static_cast<double>(x) + 0.5) / size, v = (static_cast<double>(y) + 0.5) / size;
        std::uint8_t* p = &px[(static_cast<std::size_t>(y) * size + x) * 4];
        p[0] = 60; p[1] = 105; p[2] = 35; p[3] = ao_leaf_opaque(u, v) ? 255 : 0;
    }
    return px;
}

struct TraceRay { schema::Vec3 o, d; };
struct TraceHit { double t = 1e30; schema::Vec3 n{}; std::uint32_t shape = 0; };

schema::Vec3 mul_point(const Mat4& m, const schema::Vec3& p) { return {m.at(0, 0) * p.x + m.at(0, 1) * p.y + m.at(0, 2) * p.z + m.at(0, 3), m.at(1, 0) * p.x + m.at(1, 1) * p.y + m.at(1, 2) * p.z + m.at(1, 3), m.at(2, 0) * p.x + m.at(2, 1) * p.y + m.at(2, 2) * p.z + m.at(2, 3)}; }
schema::Vec3 mul_dir(const Mat4& m, const schema::Vec3& d) { return {m.at(0, 0) * d.x + m.at(0, 1) * d.y + m.at(0, 2) * d.z, m.at(1, 0) * d.x + m.at(1, 1) * d.y + m.at(1, 2) * d.z, m.at(2, 0) * d.x + m.at(2, 1) * d.y + m.at(2, 2) * d.z}; }
schema::Vec3 normal_to_world(const Mat4& inv, const schema::Vec3& n) { return normalize(schema::Vec3{inv.at(0, 0) * n.x + inv.at(1, 0) * n.y + inv.at(2, 0) * n.z, inv.at(0, 1) * n.x + inv.at(1, 1) * n.y + inv.at(2, 1) * n.z, inv.at(0, 2) * n.x + inv.at(1, 2) * n.y + inv.at(2, 2) * n.z}); }

struct Traced { Mat4 inv; bool card = false; std::uint32_t id = 0; };

void trace(const std::vector<Traced>& shapes, const TraceRay& ray, double max_t, TraceHit& hit) {
    for (const Traced& s : shapes) {
        const schema::Vec3 o = mul_point(s.inv, ray.o), d = mul_dir(s.inv, ray.d);
        if (s.card) {
            if (std::fabs(d.y) < 1e-9f) continue;
            const double t = -static_cast<double>(o.y) / static_cast<double>(d.y);
            if (t <= 1e-6 || t >= std::min(max_t, hit.t)) continue;
            const double x = static_cast<double>(o.x) + t * static_cast<double>(d.x), z = static_cast<double>(o.z) + t * static_cast<double>(d.z);
            if (std::fabs(x) > 1.0 || std::fabs(z) > 1.0) continue;
            if (!ao_leaf_opaque((x + 1.0) * 2.0, (z + 1.0) * 2.0)) continue;
            schema::Vec3 n = normal_to_world(s.inv, {0, 1, 0});
            if (dot(n, ray.d) > 0) n = {-n.x, -n.y, -n.z};
            hit.t = t; hit.n = n; hit.shape = s.id;
            continue;
        }
        double t0 = 1e-6, t1 = std::min(max_t, hit.t);
        int axis = -1;
        float sign = 1;
        const float oo[3] = {o.x, o.y, o.z}, dd[3] = {d.x, d.y, d.z};
        bool miss = false;
        for (int k = 0; k < 3 && !miss; ++k) {
            if (std::fabs(dd[k]) < 1e-12f) { if (std::fabs(oo[k]) > 0.5f) miss = true; continue; }
            double a = (-0.5 - static_cast<double>(oo[k])) / static_cast<double>(dd[k]), b = (0.5 - static_cast<double>(oo[k])) / static_cast<double>(dd[k]);
            float face = -1;
            if (a > b) { std::swap(a, b); face = 1; }
            if (a > t0) { t0 = a; axis = k; sign = face; }
            t1 = std::min(t1, b);
            if (t0 > t1) miss = true;
        }
        if (miss || axis < 0) continue;
        schema::Vec3 ln{0, 0, 0};
        (axis == 0 ? ln.x : axis == 1 ? ln.y : ln.z) = sign;
        hit.t = t0; hit.n = normal_to_world(s.inv, ln); hit.shape = s.id;
    }
}

}  // namespace

bool parse_ao_scene_kind(std::string_view name, AoSceneKind& out) noexcept {
    if (name == "room") out = AoSceneKind::Room;
    else if (name == "corner") out = AoSceneKind::Corner;
    else if (name == "contact") out = AoSceneKind::Contact;
    else if (name == "foliage") out = AoSceneKind::Foliage;
    else if (name == "ledge") out = AoSceneKind::Ledge;
    else if (name == "thin") out = AoSceneKind::Thin;
    else return false;
    return true;
}
std::string_view ao_scene_kind_name(AoSceneKind kind) noexcept {
    switch (kind) {
        case AoSceneKind::Room: return "room";
        case AoSceneKind::Corner: return "corner";
        case AoSceneKind::Contact: return "contact";
        case AoSceneKind::Foliage: return "foliage";
        case AoSceneKind::Ledge: return "ledge";
        case AoSceneKind::Thin: return "thin";
    }
    return "room";
}

bool ao_leaf_opaque(double u, double v) noexcept {
    u -= std::floor(u);  // the texture repeats
    v -= std::floor(v);
    const double fu = u * 4.0 - std::floor(u * 4.0) - 0.5, fv = v * 4.0 - std::floor(v * 4.0) - 0.5;
    const double cell = std::floor(u * 4.0) * 3.1 + std::floor(v * 4.0) * 1.7;
    return fu * fu + fv * fv < 0.16 + 0.04 * core::detmath::sin(cell);
}

bool build_ao_scene(Renderer& renderer, ecs::World& world, AoSceneKind kind, AoScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    out = AoScene{};
    out.kind = kind;
    const std::uint32_t cube = renderer.meshes().add_primitive("ao/cube", make_cube(1));
    const std::uint32_t card = renderer.meshes().add_primitive("ao/card", make_plane(2, 1));
    if (cube == 0 || card == 0) { error = "ao scene meshes did not upload"; return false; }
    const std::uint32_t leaf_tex = renderer.textures().add_rgba8("ao/leaves", 64, 64, leaf_texture(64), true);
    auto material = [&](const char* key, float r_, float g_, float b_, float smoothness, std::uint32_t flags, std::uint32_t map) {
        GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        m.base_color[0] = r_; m.base_color[1] = g_; m.base_color[2] = b_;
        m.smoothness = smoothness; m.flags = flags; m.base_map = map;
        return renderer.materials().add(key, m, "Lit", false, (flags & kDoubleSided) != 0);
    };
    const std::uint32_t wood = material("ao/wood", 0.30f, 0.19f, 0.11f, 0.35f, 0, 0);
    const std::uint32_t dark_wood = material("ao/dark-wood", 0.16f, 0.10f, 0.06f, 0.4f, 0, 0);
    const std::uint32_t plaster = material("ao/plaster", 0.62f, 0.60f, 0.55f, 0.1f, 0, 0);
    const std::uint32_t grass = material("ao/grass", 0.24f, 0.30f, 0.14f, 0.15f, 0, 0);
    const std::uint32_t stone = material("ao/stone", 0.45f, 0.43f, 0.40f, 0.2f, 0, 0);
    const std::uint32_t bark = material("ao/bark", 0.12f, 0.09f, 0.06f, 0.1f, 0, 0);
    const std::uint32_t leaf = material("ao/leaf", 1, 1, 1, 0.25f, kAlphaClip | kDoubleSided, leaf_tex);
    std::uint64_t next_id = 583000;
    auto shape = [&](const schema::Vec3& pos, const schema::Vec3& scale, std::uint32_t mat, const schema::Quat& rot = {}, bool is_card = false) {
        const ecs::TypeId extra[] = {ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = place(world, pos, rot, scale, extra);
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, is_card ? card : cube);
        renderer.bind_material(mr->material.id, mat);
        out.shapes.push_back(AoShape{Mat4::trs(pos, rot, scale), is_card, static_cast<std::uint32_t>(out.shapes.size() + 1)});
        return out.shapes.back().id;
    };
    const ecs::TypeId light_types[] = {ecs::type_id<Light>()};
    auto lamp = [&](const schema::Vec3& pos, float lumen) {
        const ecs::Entity e = place(world, pos, {}, {1, 1, 1}, light_types);
        Light* l = world.get<Light>(e);
        l->kind = LightKind::Point; l->unit = LightUnit::Lumen; l->intensity = lumen; l->range = 6; l->color_temperature = 2700; l->shadows = false;
    };
    auto sun = [&](float pitch, float yaw) {
        const ecs::Entity e = place(world, {0, 20, 0}, quat_from_euler_degrees(pitch, yaw, 0), {1, 1, 1}, light_types);
        Light* l = world.get<Light>(e);
        l->kind = LightKind::Directional; l->intensity = 100000; l->color = {1, 0.96f, 0.9f, 1}; l->shadows = true;
        return e;
    };
    ecs::Entity sun_entity;
    float ev100 = 5;
    bool sky = false;
    auto pose = [&](const schema::Vec3& e, float pitch, float yaw) { out.eye = e; out.pitch = pitch; out.yaw = yaw; };
    switch (kind) {
        case AoSceneKind::Room: {
            // 8 x 6 x 3 m, closed, wood panels, furniture-like boxes and 16 lamps of 200 lm under the ceiling
            (void)shape({0, -0.1f, 0}, {8.6f, 0.2f, 6.6f}, wood);
            (void)shape({0, 3.1f, 0}, {8.6f, 0.2f, 6.6f}, plaster);
            (void)shape({0, 1.5f, -3.15f}, {8.6f, 3, 0.3f}, dark_wood);
            (void)shape({0, 1.5f, 3.15f}, {8.6f, 3, 0.3f}, dark_wood);
            (void)shape({-4.15f, 1.5f, 0}, {0.3f, 3, 6.6f}, dark_wood);
            (void)shape({4.15f, 1.5f, 0}, {0.3f, 3, 6.6f}, dark_wood);
            (void)shape({0, 0.75f, -1}, {1.6f, 0.06f, 0.9f}, wood);
            for (int i = 0; i < 4; ++i) (void)shape({(i % 2 == 0 ? -0.72f : 0.72f), 0.36f, -1 + (i / 2 == 0 ? -0.37f : 0.37f)}, {0.08f, 0.72f, 0.08f}, wood);
            for (int i = 0; i < 2; ++i) {
                const float x = i == 0 ? -1.3f : 1.3f;
                (void)shape({x, 0.45f, -1}, {0.45f, 0.05f, 0.45f}, wood);
                (void)shape({x + (i == 0 ? -0.2f : 0.2f), 0.75f, -1}, {0.05f, 0.6f, 0.45f}, wood);
                (void)shape({x, 0.21f, -1}, {0.4f, 0.42f, 0.4f}, dark_wood);
            }
            (void)shape({-3.2f, 1.0f, -2.6f}, {1.4f, 2.0f, 0.6f}, dark_wood);
            for (int i = 0; i < 4; ++i) (void)shape({2.6f, 0.3f + 0.55f * static_cast<float>(i), -2.75f}, {1.8f, 0.04f, 0.5f}, wood);
            (void)shape({1.75f, 1.1f, -2.75f}, {0.04f, 2.2f, 0.5f}, wood);
            (void)shape({3.45f, 1.1f, -2.75f}, {0.04f, 2.2f, 0.5f}, wood);
            (void)shape({3.3f, 0.3f, 1.8f}, {0.6f, 0.6f, 0.6f}, wood);
            (void)shape({3.3f, 0.8f, 1.8f}, {0.4f, 0.4f, 0.4f}, dark_wood);
            for (int i = 0; i < 16; ++i) lamp({-3.0f + 2.0f * static_cast<float>(i % 4), 2.75f, -2.2f + 1.45f * static_cast<float>(i / 4)}, 200);
            pose({0.4f, 1.6f, 2.6f}, -14, 8); ev100 = 4.5f;
            break;
        }
        case AoSceneKind::Corner: {
            (void)shape({0, -0.1f, 0}, {8, 0.2f, 8}, stone);
            out.background = shape({0, 1.5f, -4.1f}, {8, 3, 0.2f}, plaster);
            (void)shape({-4.1f, 1.5f, 0}, {0.2f, 3, 8}, plaster);
            (void)shape({-3.4f, 0.4f, -3.4f}, {0.8f, 0.8f, 0.8f}, wood);
            (void)shape({-1.5f, 0.25f, -3.75f}, {1.2f, 0.5f, 0.5f}, dark_wood);
            lamp({-1.5f, 2.6f, -1.5f}, 400);
            pose({1.2f, 1.7f, 1.2f}, -18, -45); ev100 = 4.5f;
            break;
        }
        case AoSceneKind::Contact: {
            (void)shape({0, -0.1f, 0}, {20, 0.2f, 20}, stone);
            out.background = shape({0, 2, -4}, {10, 4, 0.2f}, plaster);
            (void)shape({-2.2f, 0.5f, 0}, {1, 1, 1}, wood);
            (void)shape({-0.6f, 0.15f, 0.6f}, {1.6f, 0.3f, 0.8f}, dark_wood);
            (void)shape({1.2f, 0.4f, -0.2f}, {0.8f, 0.8f, 0.8f}, wood, quat_from_euler_degrees(0, 45, 0));
            (void)shape({1.2f, 1.05f, -0.2f}, {0.5f, 0.5f, 0.5f}, dark_wood, quat_from_euler_degrees(0, 20, 0));
            out.foreground = shape({0.2f, 2.0f, -1.0f}, {0.25f, 1.6f, 0.25f}, wood);
            sun_entity = out.sun = sun(-50, 30);
            pose({0, 1.8f, 5.5f}, -10, 0); ev100 = 14;
            sky = true;
            break;
        }
        case AoSceneKind::Foliage: {
            (void)shape({0, -0.1f, 0}, {60, 0.2f, 60}, grass);
            std::uint32_t seed = 583u;
            for (int i = 0; i < 8; ++i) {
                const float x = (unit_random(seed) - 0.5f) * 14.0f, z = -2.0f - unit_random(seed) * 12.0f;
                (void)shape({x, 3.0f, z}, {0.35f, 6, 0.35f}, bark);
            }
            for (int i = 0; i < 140; ++i) {
                const float x = (unit_random(seed) - 0.5f) * 12.0f, z = -1.0f - unit_random(seed) * 11.0f;
                const float y = i < 70 ? 0.25f + unit_random(seed) * 0.8f : 3.0f + unit_random(seed) * 2.5f;
                const float pitch = (unit_random(seed) - 0.5f) * 70.0f, yaw = unit_random(seed) * 360.0f;
                (void)shape({x, y, z}, {0.6f, 1, 0.6f}, leaf, quat_from_euler_degrees(pitch, yaw, 0), true);
            }
            sun_entity = out.sun = sun(-55, 35);
            pose({0, 1.7f, 2}, -16, 0); ev100 = 13.5f;
            sky = true;
            break;
        }
        case AoSceneKind::Thin: {
            const auto ground = shape({0, -0.1f, 0}, {24, 0.2f, 24}, stone);
            const auto wall = shape({0, 0.77f, -0.1f}, {8, 1.54f, 0.2f}, plaster);
            const auto mark = [&](std::uint32_t id, std::string_view subject, std::uint32_t receiver) {
                out.shapes[id - 1].subject = subject;
                out.shapes[id - 1].receiver = receiver;
            };
            const auto bar = [&](std::string_view name, float x, float width, float gap, float height) {
                mark(shape({x, height * 0.5f, gap + width * 0.5f}, {width, height, width}, wood), name, wall);
            };
            bar("bar-5mm-5cm", -1.84f, 0.005f, 0.05f, 1.05f);
            bar("bar-10mm-5cm", -1.56f, 0.010f, 0.05f, 1.05f);
            bar("bar-30mm-5cm", -1.28f, 0.030f, 0.05f, 1.05f);
            bar("bar-5mm-1m", -0.60f, 0.005f, 1, 1.05f);
            bar("bar-10mm-1m", -0.38f, 0.010f, 1, 1.05f);
            bar("bar-30mm-1m", -0.16f, 0.030f, 1, 1.05f);
            bar("bar-5mm-20cm", 0.90f, 0.005f, 0.20f, 0.82f);
            bar("bar-10mm-20cm", 1.18f, 0.010f, 0.20f, 0.82f);
            bar("bar-30mm-20cm", 1.46f, 0.030f, 0.20f, 0.82f);
            mark(shape({1.18f, 0.835f, 0.215f}, {0.96f, 0.03f, 0.03f}, dark_wood), "rail-30mm-20cm", wall);
            mark(shape({0, 1.42f, 0.355f}, {3.54f, 0.01f, 0.01f}, dark_wood), "cable-10mm-35cm", wall);
            const auto blade = [&](std::string_view name, float x, float width) {
                mark(shape({x, 0.14f, 0.83f}, {width, 0.4f, 0.003f}, grass, quat_from_euler_degrees(45, 0, 0)), name, ground);
            };
            blade("blade-5mm", 0.14f, 0.005f);
            blade("blade-10mm", 0.34f, 0.010f);
            blade("blade-30mm", 0.54f, 0.030f);
            pose({0, 1.15f, 2.4f}, -12, 0);
            const float tree_z = out.eye.z - std::sqrt(100.0f - 2.4f * 2.4f);
            (void)shape({0, 1.65f, tree_z - 0.1f}, {0.13f, 3.3f, 0.13f}, bark);
            mark(shape({0, 3.55f, tree_z}, {1.2f, 1, 0.6f}, leaf, quat_from_euler_degrees(90, 0, 0), true), "leaves-10m", 0);
            sun_entity = out.sun = sun(-50, 30);
            ev100 = 14;
            sky = true;
            break;
        }
        case AoSceneKind::Ledge: {
            // a low wall and a crate whose tops are one to three pixels high at 384 x 216, a step close to the ground behind them
            (void)shape({0, -0.1f, 0}, {20, 0.2f, 20}, stone);
            (void)shape({-0.4f, 0.225f, -1.2f}, {4.2f, 0.45f, 0.25f}, plaster, quat_from_euler_degrees(0, 5, 0));
            (void)shape({2.4f, 0.3f, 0.2f}, {0.6f, 0.6f, 0.6f}, wood, quat_from_euler_degrees(0, 24, 0));
            (void)shape({0.3f, 0.06f, 1.4f}, {2.6f, 0.12f, 0.3f}, dark_wood, quat_from_euler_degrees(0, -4, 0));
            sun_entity = out.sun = sun(-50, 30);
            pose({0, 1.6f, 5.5f}, -9, 0); ev100 = 14;
            sky = true;
            break;
        }
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<Environment>()};
        out.environment = place(world, {}, {}, {1, 1, 1}, extra);
        Environment* env = world.get<Environment>(out.environment);
        if (sky) {
            const std::uint64_t sky_id = next_id++;
            renderer.bind_skybox(sky_id, default_sky());
            env->skybox.id = sky_id;
            env->sun.id = sun_entity.id();
            env->ambient_mode = AmbientMode::Skybox;
            env->reflection_intensity = 0.5f;
        } else {
            env->ambient_mode = AmbientMode::Flat;
            const float a = 0.0003f;
            env->ambient_sky_color = {a, a * 1.02f, a * 1.08f, 1};
            env->reflection_intensity = 0.05f;
        }
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<Camera>()};
        out.camera = place(world, out.eye, quat_from_euler_degrees(out.pitch, out.yaw, 0), {1, 1, 1}, extra);
        Camera* cam = world.get<Camera>(out.camera);
        cam->fov = 60; cam->near_plane = 0.1f; cam->far_plane = 300; cam->msaa = 1; cam->main = true;
        cam->post_processing = true;
        cam->exposure_mode = ExposureMode::Fixed;
        cam->ev100 = ev100;
    }
    world.advance_tick();
    return true;
}

void place_ao_camera(ecs::World& world, const AoScene& scene, std::uint32_t frame) {
    scene::Transform* tr = world.get<scene::Transform>(scene.camera);
    if (tr == nullptr) return;
    const float f = static_cast<float>(frame);
    tr->position = scene.eye;
    if (scene.kind != AoSceneKind::Thin) tr->position.x += 0.02f * f;
    tr->rotation = quat_from_euler_degrees(scene.pitch, scene.yaw + 0.1f * f, 0);
}

AoReference ao_reference(const AoScene& scene, const Camera& camera, const Mat4& camera_world, std::uint32_t width, std::uint32_t height, const AmbientOcclusionSettings& settings, std::uint32_t rays,
                         std::uint32_t stride) {
    AoReference out;
    stride = std::max(stride, 1u);
    out.width = width / stride; out.height = height / stride;
    out.visibility.assign(static_cast<std::size_t>(out.width) * out.height, 1.0f);
    out.shape.assign(out.visibility.size(), 0);
    out.normal.assign(out.visibility.size(), {});
    if (scene.kind == AoSceneKind::Thin) out.footprint.assign(out.visibility.size(), 0);
    std::vector<Traced> shapes;
    for (const AoShape& s : scene.shapes) shapes.push_back(Traced{s.world.inverse(), s.card, s.id});
    const Mat4 proj = camera_projection(camera, static_cast<float>(width) / static_cast<float>(height));
    const Mat4 inv_vp = (proj * camera_world.inverse_rigid()).inverse();
    const schema::Vec3 eye{camera_world.at(0, 3), camera_world.at(1, 3), camera_world.at(2, 3)};
    const double radius = static_cast<double>(settings.radius), from = radius * (1.0 - static_cast<double>(settings.falloff));
    for (std::uint32_t sy = 0; sy < out.height; ++sy) for (std::uint32_t sx = 0; sx < out.width; ++sx) {
        const double u = (sx * stride + 0.5) / width, v = (sy * stride + 0.5) / height;
        const schema::Vec4 far_point = inv_vp.transform({static_cast<float>(2 * u - 1), static_cast<float>(1 - 2 * v), 1, 1});
        const schema::Vec3 target{far_point.x / far_point.w, far_point.y / far_point.w, far_point.z / far_point.w};
        TraceRay ray{eye, normalize(schema::Vec3{target.x - eye.x, target.y - eye.y, target.z - eye.z})};
        TraceHit hit;
        trace(shapes, ray, 1e6, hit);
        const std::size_t at = static_cast<std::size_t>(sy) * out.width + sx;
        if (hit.shape == 0) continue;
        out.shape[at] = hit.shape;
        schema::Vec3 n = hit.n;
        if (dot(n, ray.d) > 0) n = {-n.x, -n.y, -n.z};
        out.normal[at] = n;
        const schema::Vec3 p{ray.o.x + ray.d.x * static_cast<float>(hit.t), ray.o.y + ray.d.y * static_cast<float>(hit.t), ray.o.z + ray.d.z * static_cast<float>(hit.t)};
        const schema::Vec3 start{p.x + n.x * 1e-3f, p.y + n.y * 1e-3f, p.z + n.z * 1e-3f};
        if (!out.footprint.empty()) {
            TraceHit above;
            trace(shapes, {start, n}, 1e6, above);
            out.footprint[at] = above.shape;
        }
        const schema::Vec3 helper = std::fabs(n.y) < 0.9f ? schema::Vec3{0, 1, 0} : schema::Vec3{1, 0, 0};
        const schema::Vec3 tx = normalize(cross(helper, n)), ty = cross(n, tx);
        const double shift_a = halton(sx * 7919u + sy * 104729u + 1u, 5), shift_b = halton(sx * 15485863u + sy * 32452843u + 1u, 7);
        double occluded = 0;
        for (std::uint32_t k = 0; k < rays; ++k) {
            const double a = std::fmod(halton(k + 1, 2) + shift_a, 1.0), b = std::fmod(halton(k + 1, 3) + shift_b, 1.0);
            const double rr = std::sqrt(a), phi = 2.0 * kPi * b;
            const float lx = static_cast<float>(rr * std::cos(phi)), ly = static_cast<float>(rr * std::sin(phi)), lz = static_cast<float>(std::sqrt(std::max(0.0, 1.0 - a)));
            const schema::Vec3 d{tx.x * lx + ty.x * ly + n.x * lz, tx.y * lx + ty.y * ly + n.y * lz, tx.z * lx + ty.z * ly + n.z * lz};
            TraceHit h;
            trace(shapes, {start, d}, radius, h);
            if (h.shape != 0) occluded += std::clamp((radius - h.t) / std::max(radius - from, 1e-6), 0.0, 1.0);
        }
        const double vis = 1.0 - occluded / rays;
        out.visibility[at] = static_cast<float>(std::pow(std::max(vis, 0.0), static_cast<double>(settings.intensity)));
    }
    return out;
}

namespace {


double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, static_cast<std::size_t>(p * static_cast<double>(v.size())))];
}

// interior: the pixel and its neighbours one stride out see the same shape
bool interior(const AoReference& ref, std::uint32_t x, std::uint32_t y) {
    const std::uint32_t s = ref.shape[static_cast<std::size_t>(y) * ref.width + x];
    if (s == 0 || x == 0 || y == 0 || x + 1 >= ref.width || y + 1 >= ref.height) return false;
    for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx)
        if (ref.shape[static_cast<std::size_t>(static_cast<int>(y) + dy) * ref.width + static_cast<std::size_t>(static_cast<int>(x) + dx)] != s) return false;
    return true;
}

void measure_thin(const AoScene& scene, const AoReference& ref, const std::vector<float>& buffer, std::uint32_t width,
                  std::uint32_t stride, std::uint32_t frame, AoMeasure& out) {
    const auto index = [&](std::uint32_t x, std::uint32_t y) { return static_cast<std::size_t>(y) * ref.width + x; };
    const std::uint32_t reach = std::max(1u, 8u / stride);
    for (const AoShape& object : scene.shapes) {
        if (object.subject.empty()) continue;
        const bool leaves = object.card;
        AoThinRegion behind{object.subject, leaves ? "on" : "behind", frame}, beside{object.subject, "beside", frame};
        std::vector<bool> band(ref.shape.size());
        if (!leaves) {
            for (std::uint32_t y = 0; y < ref.height; ++y) for (std::uint32_t x = 0; x < ref.width; ++x) {
                if (ref.shape[index(x, y)] != object.id) continue;
                for (std::uint32_t j = y - std::min(y, reach); j <= std::min(y + reach, ref.height - 1); ++j)
                    for (std::uint32_t i = x - std::min(x, reach); i <= std::min(x + reach, ref.width - 1); ++i) band[index(i, j)] = true;
            }
        }
        for (std::uint32_t y = 0; y < ref.height; ++y) for (std::uint32_t x = 0; x < ref.width; ++x) {
            const std::size_t i = index(x, y);
            if (ref.shape[i] != (leaves ? object.id : object.receiver)) continue;
            const std::size_t p = (static_cast<std::size_t>(y * stride) * width + x * stride) * 4;
            if (leaves) {
                if (buffer[p] != buffer[p + 1] || buffer[p] != buffer[p + 2]) continue;  // skip sky through alpha holes
            } else if (!interior(ref, x, y)) continue;
            const double error = static_cast<double>(ref.visibility[i]) - static_cast<double>(buffer[p]);
            const auto add = [&](AoThinRegion& r) {
                if (!r.pixels || error > r.peak) { r.peak = error; r.peak_x = x * stride; r.peak_y = y * stride; }
                ++r.pixels;
                r.mean += error;
            };
            if (leaves || ref.footprint[i] == object.id) add(behind);
            if (band[i]) add(beside);
        }
        const auto record = [&](AoThinRegion& r) {
            if (r.pixels) r.mean /= static_cast<double>(r.pixels);
            out.thin.push_back(r);
        };
        record(behind);
        if (!leaves) record(beside);
    }
}

bool render_float(Renderer& renderer, ecs::World& world, const AoScene& scene, RenderSettings s, bool post, std::vector<float>& px, std::string& error) {
    Camera* cam = world.get<Camera>(scene.camera);
    cam->post_processing = post;
    world.advance_tick();
    return renderer.render_to_float(world, s, px, error);
}

std::vector<std::uint8_t> to_rgba(const std::vector<float>& px, bool encode) {
    std::vector<std::uint8_t> out(px.size());
    for (std::size_t i = 0; i < px.size(); ++i) {
        if (i % 4 == 3) { out[i] = 255; continue; }
        float v = std::clamp(px[i], 0.0f, 1.0f);
        if (encode) v = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
        out[i] = static_cast<std::uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
    }
    return out;
}

double median_of(std::vector<double> v) { return percentile(std::move(v), 0.5); }

// The pixels of a face the reference leaves open within three pixels, and of them those the buffer darkens by over 0.1.
std::size_t dashes_of(const AoReference& ref, const std::vector<float>& buffer, std::size_t& open) {
    const int w = static_cast<int>(ref.width), h = static_cast<int>(ref.height);
    std::size_t n = 0;
    open = 0;
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        const std::size_t i = static_cast<std::size_t>(y) * ref.width + static_cast<std::size_t>(x);
        if (ref.shape[i] == 0) continue;
        bool all = true;
        for (int yy = std::max(y - 3, 0); yy <= std::min(y + 3, h - 1) && all; ++yy) for (int xx = std::max(x - 3, 0); xx <= std::min(x + 3, w - 1) && all; ++xx) {
            const std::size_t k = static_cast<std::size_t>(yy) * ref.width + static_cast<std::size_t>(xx);
            all = ref.shape[k] != ref.shape[i] || dot(ref.normal[k], ref.normal[i]) < 0.99f || ref.visibility[k] >= 0.98f;
        }
        if (!all) continue;
        ++open;
        if (buffer[i * 4] < 0.88f) ++n;
    }
    return n;
}

}  // namespace

bool measure_ao_scene(Renderer& renderer, ecs::World& world, const AoScene& scene, AmbientOcclusionFeature& f, const RenderSettings& s, std::uint32_t rays, std::uint32_t stride, std::uint32_t frames,
                      AoMeasure& out, std::vector<float>& buffer, std::string& error) {
    stride = std::max(stride, 1u);
    f.reset_history();
    place_ao_camera(world, scene, 0);
    RenderSettings view9 = s;
    view9.debug_view = 9;
    out = AoMeasure{};
    AoMeasure& m = out;
    for (std::uint32_t k = 0; k < f.still_frames(); ++k) if (!render_float(renderer, world, scene, view9, false, buffer, error)) return false;
    const Camera cam = *world.get<Camera>(scene.camera);
    const scene::Transform* tr = world.get<scene::Transform>(scene.camera);
    const Mat4 cam_world = Mat4::trs(tr->position, tr->rotation, {1, 1, 1});
    const AoReference ref = ao_reference(scene, cam, cam_world, s.width, s.height, f.settings(), rays, stride);
    double sum = 0, none = 0, occluded_sum = 0, occluded_none = 0, occluded_signed = 0;
    m.form = renderer.stats().ambient_occlusion;
    for (std::uint32_t y = 0; y < ref.height; ++y) for (std::uint32_t x = 0; x < ref.width; ++x) {
        if (!interior(ref, x, y)) continue;
        const float g = buffer[(static_cast<std::size_t>(y * stride) * s.width + x * stride) * 4];
        sum += std::fabs(static_cast<double>(g - ref.visibility[static_cast<std::size_t>(y) * ref.width + x]));
        const double rv = static_cast<double>(ref.visibility[static_cast<std::size_t>(y) * ref.width + x]);
        none += 1.0 - rv;
        if (rv < 0.9) { occluded_sum += std::fabs(static_cast<double>(g) - rv); occluded_signed += static_cast<double>(g) - rv; occluded_none += 1.0 - rv; ++m.occluded; }
        ++m.compared;
    }
    m.mae = m.compared > 0 ? sum / static_cast<double>(m.compared) : 0;
    m.mae_without = m.compared > 0 ? none / static_cast<double>(m.compared) : 0;
    m.mae_occluded = m.occluded > 0 ? occluded_sum / static_cast<double>(m.occluded) : 0;
    m.mae_occluded_without = m.occluded > 0 ? occluded_none / static_cast<double>(m.occluded) : 0;
    m.bias_occluded = m.occluded > 0 ? occluded_signed / static_cast<double>(m.occluded) : 0;
    if (stride == 1) m.dashes = dashes_of(ref, buffer, m.open);
    if (scene.kind == AoSceneKind::Thin) measure_thin(scene, ref, buffer, s.width, stride, 0, m);
    if (scene.foreground != 0) {
        // the wall beside the post's silhouette against the reference: a halo darkens it beyond what the rays find
        double near_sum = 0, far_sum = 0;
        std::size_t near_n = 0, far_n = 0;
        const int reach = static_cast<int>(std::max(1u, 8u / stride));
        for (std::uint32_t y = 0; y < ref.height; ++y) for (std::uint32_t x = 0; x < ref.width; ++x) {
            if (ref.shape[static_cast<std::size_t>(y) * ref.width + x] != scene.background || !interior(ref, x, y)) continue;
            bool beside = false;
            for (int dy = -reach; dy <= reach && !beside; ++dy) for (int dx = -reach; dx <= reach && !beside; ++dx) {
                const int xx = static_cast<int>(x) + dx, yy = static_cast<int>(y) + dy;
                if (xx >= 0 && yy >= 0 && xx < static_cast<int>(ref.width) && yy < static_cast<int>(ref.height) && ref.shape[static_cast<std::size_t>(yy) * ref.width + static_cast<std::size_t>(xx)] == scene.foreground) beside = true;
            }
            const double d = static_cast<double>(ref.visibility[static_cast<std::size_t>(y) * ref.width + x] - buffer[(static_cast<std::size_t>(y * stride) * s.width + x * stride) * 4]);
            if (beside) { near_sum += d; ++near_n; } else { far_sum += d; ++far_n; }
        }
        m.halo_pixels = near_n;
        m.halo = near_n > 0 ? near_sum / static_cast<double>(near_n) : 0;
        m.halo_reference = far_n > 0 ? far_sum / static_cast<double>(far_n) : 0;
    }
    if (frames > 0) {
        // the slow camera path: each pixel's change from frame to frame, the sky (not grey in view 9) left out
        auto grey = [](const std::vector<float>& px, std::size_t i) { return px[i] == px[i + 1] && px[i + 1] == px[i + 2]; };
        std::vector<float> prev = buffer, cur;
        std::vector<double> changes;
        for (std::uint32_t k = 1; k <= frames; ++k) {
            place_ao_camera(world, scene, k);
            if (!render_float(renderer, world, scene, view9, false, cur, error)) return false;
            const bool thin_view = scene.kind == AoSceneKind::Thin && (k == frames / 2 || k == frames);
            if (thin_view || (stride == 1 && k == frames)) {
                const scene::Transform* now = world.get<scene::Transform>(scene.camera);
                const Mat4 pose = Mat4::trs(now->position, now->rotation, {1, 1, 1});
                const AoReference moving = ao_reference(scene, cam, pose, s.width, s.height, f.settings(), rays, stride);
                if (thin_view) measure_thin(scene, moving, cur, s.width, stride, k, m);
                if (stride == 1 && k == frames) {
                    std::size_t open = 0;
                    m.dashes_moving = dashes_of(moving, cur, open);
                }
            }
            for (std::size_t i = 0; i < cur.size(); i += 4) if (grey(cur, i) && grey(prev, i)) changes.push_back(std::fabs(static_cast<double>(cur[i] - prev[i])));
            prev.swap(cur);
        }
        double total = 0;
        for (const double c : changes) total += c;
        m.frame_change_mean = changes.empty() ? 0 : total / static_cast<double>(changes.size());
        m.frame_change_p95 = percentile(changes, 0.95);
        place_ao_camera(world, scene, 0);
        f.reset_history();
    }
    return true;
}

namespace {

int cmd_ao(std::span<const std::string_view> args) {
    if (args.empty()) {
        std::printf("usage: jage ao room|corner|contact|foliage|ledge|thin|pyramid [--size WxH] [--form off|half|full] [--radius M] [--frames N] [--rays N] [--stride N] [--no-temporal] [--timing] [--sheet <png>]\n");
        return 2;
    }
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("ao: a native graphics device is required\n"); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    std::string error;
    RenderSettings s = test_scene_settings();
    s.width = 320; s.height = 180; s.msaa = 1;
    AmbientOcclusionSettings ao;
    ao.radius = 0.6f;
    std::uint32_t frames = 32, rays = 128, stride = 2;
    bool timing = false;
    std::string sheet;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (args[i] == "--size" && has) { unsigned w = 0, h = 0; if (std::sscanf(next.c_str(), "%ux%u", &w, &h) == 2 && w > 0 && h > 0 && w <= 16384 && h <= 16384) { s.width = w; s.height = h; } else { std::printf("--size takes WxH up to 16384x16384\n"); return 2; } ++i; }
        else if (args[i] == "--form" && has) { if (!parse_ambient_occlusion_form(next, s.ambient_occlusion)) { std::printf("unknown form %s\n", next.c_str()); return 2; } ++i; }
        else if (args[i] == "--radius" && has) { ao.radius = static_cast<float>(std::max(0.01, std::atof(next.c_str()))); ++i; }
        else if (args[i] == "--frames" && has) { frames = std::max(2u, static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10))); ++i; }
        else if (args[i] == "--rays" && has) { rays = std::max(8u, static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10))); ++i; }
        else if (args[i] == "--stride" && has) { stride = std::max(1u, static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10))); ++i; }
        else if (args[i] == "--no-temporal") ao.temporal = false;
        else if (args[i] == "--timing") timing = true;
        else if (args[i] == "--sheet" && has) { sheet = next; ++i; }
        else { std::printf("unknown option %s\n", std::string(args[i]).c_str()); return 2; }
    }
    Renderer renderer(*dev);
    if (!renderer.init(error)) { std::printf("ao: %s\n", error.c_str()); return 1; }
    if (args[0] == "pyramid") {
        std::vector<float> depth(static_cast<std::size_t>(s.width) * s.height), gpu;
        std::uint32_t seed = 7;
        for (float& z : depth) z = 0.1f + unit_random(seed) * 100.0f;
        if (renderer.depth_pyramid_uses_texture()) {
            DepthPyramidLayout layout;
            if (!renderer.read_depth_pyramid_texture(depth, s.width, s.height, gpu, layout, error)) { std::printf("ao: %s\n", error.c_str()); return 1; }
            const std::vector<float> cpu = depth_pyramid_texture_cpu(depth, s.width, s.height);
            const bool half = renderer.depth_pyramid_texture_format() == r::Format::R16Float;
            const double bound = half ? 2e-3 : 1e-5;
            double worst = 0;
            for (std::size_t k = 0; k < cpu.size() && k < gpu.size(); ++k) worst = std::max(worst, std::fabs(static_cast<double>(gpu[k]) - static_cast<double>(cpu[k])) / std::max(std::fabs(static_cast<double>(cpu[k])), 1e-6));
            std::printf("pyramid %ux%u: %u levels, %llu bytes in a %s mip chain, largest relative error against the CPU build %.3g (bound %.3g)\n", s.width, s.height, layout.levels,
                        static_cast<unsigned long long>(layout.floats * (half ? 2ull : 4ull)), half ? "R16Float" : "R32Float", worst, bound);
            return gpu.size() == cpu.size() && worst < bound ? 0 : 1;
        }
        if (!renderer.read_depth_pyramid(depth, s.width, s.height, gpu, error)) { std::printf("ao: %s\n", error.c_str()); return 1; }
        const std::vector<float> cpu = depth_pyramid_cpu(depth, s.width, s.height);
        std::size_t differ = 0;
        for (std::size_t k = 0; k < cpu.size(); ++k) if (cpu[k] != gpu[k]) ++differ;
        const DepthPyramidLayout layout = depth_pyramid_layout(s.width, s.height);
        std::printf("pyramid %ux%u: %u levels, %llu bytes, %zu floats differ from the CPU build\n", s.width, s.height, layout.levels, static_cast<unsigned long long>(layout.floats * 4), differ);
        return differ == 0 ? 0 : 1;
    }
    AoSceneKind kind;
    if (!parse_ao_scene_kind(args[0], kind)) { std::printf("unknown scene %s\n", std::string(args[0]).c_str()); return 2; }
    ecs::World world;
    AoScene scene;
    if (!build_ao_scene(renderer, world, kind, scene, error)) { std::printf("ao: %s\n", error.c_str()); return 1; }
    auto feature = std::make_unique<AmbientOcclusionFeature>(ao);
    AmbientOcclusionFeature* f = feature.get();
    renderer.add_feature(std::move(feature));
    if (timing) {
        r::TextureDesc td;
        td.width = s.width; td.height = s.height;
        td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = "ao-timing-target";
        const r::TextureHandle target = dev->create_texture(td);
        rg::Graph graph(*dev);
        graph.set_gpu_timing(rg::GpuTiming::On);
        std::vector<double> pyramid, horizon, filter, prepass, frame;
        for (std::uint32_t k = 0; k < frames; ++k) {
            place_ao_camera(world, scene, k);
            world.advance_tick();
            dev->begin_frame();
            graph.begin();
            const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "ao-timing-target");
            renderer.render(world, graph, id, s);
            graph.export_resource(id, r::ResourceState::Common);
            if (!graph.compile()) { std::printf("ao: render graph did not compile\n"); dev->end_frame(); return 1; }
            graph.execute();
            dev->end_frame();
            std::uint64_t py = 0, hz = 0, fl = 0, pp = 0, all = 0;
            for (const rg::PassStats& p : graph.frame_data().passes) {
                all += p.gpu_ns;
                if (p.name.starts_with("depth-pyramid")) py += p.gpu_ns;
                else if (p.name == "ao-horizon") hz += p.gpu_ns;
                else if (p.name.starts_with("ao-")) fl += p.gpu_ns;
                else if (p.name == "depth-normals") pp += p.gpu_ns;
            }
            if (k >= 8) { pyramid.push_back(static_cast<double>(py) / 1e6); horizon.push_back(static_cast<double>(hz) / 1e6); filter.push_back(static_cast<double>(fl) / 1e6); prepass.push_back(static_cast<double>(pp) / 1e6); frame.push_back(static_cast<double>(all) / 1e6); }
        }
        dev->wait_idle();
        graph.release();
        dev->destroy(target);
        std::printf("ao %s %ux%u form %s: median over %zu frames GPU ms: depth pyramid %.4f, horizon search %.4f, filters %.4f, depth-normals prepass %.4f, frame %.4f; pyramid %llu bytes\n",
                    std::string(args[0]).c_str(), s.width, s.height, std::string(ambient_occlusion_form_name(s.ambient_occlusion)).c_str(), frame.size(), median_of(pyramid), median_of(horizon), median_of(filter),
                    median_of(prepass), median_of(frame), static_cast<unsigned long long>(renderer.stats().depth_pyramid_bytes));
        return 0;
    }
    RenderSettings view9 = s;
    view9.debug_view = 9;
    std::vector<float> buffer, lit_on, lit_off;
    AoMeasure m;
    const auto t0 = std::chrono::steady_clock::now();
    if (!measure_ao_scene(renderer, world, scene, *f, s, rays, stride, frames, m, buffer, error)) { std::printf("ao: %s\n", error.c_str()); return 1; }
    const double took = static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()) / 1000.0;
    std::printf("ao %s %ux%u form %s radius %.2f: mean absolute error %.4f (without occlusion %.4f) over %zu pixels against %u rays per pixel (%.1f s, form drawn %s)\n", std::string(args[0]).c_str(), s.width, s.height,
                std::string(ambient_occlusion_form_name(s.ambient_occlusion)).c_str(), static_cast<double>(ao.radius), m.mae, m.mae_without, m.compared, rays, took, std::string(ambient_occlusion_form_name(m.form)).c_str());
    std::printf("where the reference occludes by more than 0.1: mean absolute error %.4f (without occlusion %.4f), mean signed error %.4f, over %zu pixels\n", m.mae_occluded, m.mae_occluded_without, m.bias_occluded, m.occluded);
    if (scene.foreground != 0) std::printf("halo: the wall beside the post is darker than the reference by %.4f over %zu pixels, elsewhere by %.4f\n", m.halo, m.halo_pixels, m.halo_reference);
    for (const AoThinRegion& row : m.thin) {
        std::printf("thin frame %u %s %s: %zu pixels", row.frame, std::string(row.subject).c_str(), std::string(row.region).c_str(), row.pixels);
        if (row.pixels) std::printf(", reference minus drawn mean %+.5f peak %+.5f at %u,%u\n", row.mean, row.peak, row.peak_x, row.peak_y);
        else std::printf(", no measurement\n");
    }
    const char* motion = kind == AoSceneKind::Thin ? "0.1 degrees" : "2 cm and 0.1 degrees";
    std::printf("stability over %u frames (%s each, temporal %s): frame-to-frame change mean %.4f, p95 %.4f\n", frames, motion, ao.temporal ? "on" : "off", m.frame_change_mean, m.frame_change_p95);
    if (stride == 1) std::printf("pixels of open faces darkened by more than 0.1: %zu of %zu in the still frame, %zu at the end of the path\n", m.dashes, m.open, m.dashes_moving);
    if (!sheet.empty()) {
        RenderSettings lit = s;
        for (std::uint32_t k = 0; k < f->still_frames(); ++k) if (!render_float(renderer, world, scene, lit, true, lit_on, error)) { std::printf("ao: %s\n", error.c_str()); return 1; }
        lit.ambient_occlusion = AmbientOcclusionForm::Off;
        if (!render_float(renderer, world, scene, lit, true, lit_off, error)) { std::printf("ao: %s\n", error.c_str()); return 1; }
        const std::vector<std::uint8_t> a = to_rgba(lit_off, true), b = to_rgba(lit_on, true), c = to_rgba(buffer, false);
        assets::Image img;
        img.width = s.width * 3; img.height = s.height;
        img.pixels.assign(static_cast<std::size_t>(img.width) * img.height * 4, 0);
        const std::vector<std::uint8_t>* panels[3] = {&a, &b, &c};
        for (std::uint32_t p = 0; p < 3; ++p) for (std::uint32_t y = 0; y < s.height; ++y)
            std::copy_n(panels[p]->data() + static_cast<std::size_t>(y) * s.width * 4, s.width * 4, img.pixels.data() + (static_cast<std::size_t>(y) * img.width + p * s.width) * 4);
        if (!platform::write_file(sheet, assets::encode_png(img))) { std::printf("cannot write %s\n", sheet.c_str()); return 1; }
        std::printf("sheet %s: AO off, AO on, the AO buffer\n", sheet.c_str());
    }
    return 0;
}

// The contact scene at 160x90: the occlusion darkens the contacts and a frame with the form off records no prepass and no pyramid.
bool probe_ambient_occlusion() {
    constexpr std::string_view kProbe = "ambient-occlusion";
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == r::Backend::Null) return true;
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    AoScene scene;
    if (!build_ao_scene(renderer, world, AoSceneKind::Contact, scene, error)) return probe_failed(kProbe, "scene: " + error);
    AmbientOcclusionSettings ao;
    ao.temporal = false;
    renderer.add_feature(std::make_unique<AmbientOcclusionFeature>(ao));
    RenderSettings s = test_scene_settings();
    s.width = 160; s.height = 90; s.msaa = 1; s.debug_view = 9;
    std::vector<float> px;
    if (!render_float(renderer, world, scene, s, false, px, error)) return probe_failed(kProbe, "frame with AO: " + error);
    float darkest = 1;
    for (std::size_t i = 0; i < px.size(); i += 4) darkest = std::min(darkest, px[i]);
    const bool on = renderer.stats().depth_pyramid && renderer.stats().ambient_occlusion == AmbientOcclusionForm::Full;
    s.ambient_occlusion = AmbientOcclusionForm::Off;
    if (!render_float(renderer, world, scene, s, false, px, error)) return probe_failed(kProbe, "frame without AO: " + error);
    const RenderStats& st = renderer.stats();
    if (!on) return probe_failed(kProbe, "the frame with AO ran no depth pyramid or no full-form AO");
    if (darkest >= 0.6f) return probe_failed(kProbe, "the darkest AO value is " + std::to_string(darkest) + ", below 0.6 expected at the contacts");
    if (st.depth_normals || st.depth_pyramid || st.ambient_occlusion != AmbientOcclusionForm::Off) return probe_failed(kProbe, "the frame with AO off still ran depth normals, the depth pyramid or AO");
    return true;
}

}  // namespace
}  // namespace jage::renderer

JAGE_COMMAND("ao", "renderer", "the ambient occlusion's acceptance scenes (a room with furniture and 16 lamps, a corner, floor contacts with a post before a wall, alpha-tested foliage over ground, ledges a pixel high, thin bars and blades with leaves against the sky): the AO buffer against a CPU ray-traced reference, the passes' GPU time, a sheet with AO off, on and the buffer; `pyramid` checks the depth pyramid's GPU build against the CPU", "room|corner|contact|foliage|ledge|thin|pyramid [--size WxH] [--form off|half|full] [--radius M] [--frames N] [--rays N] [--stride N] [--no-temporal] [--timing] [--sheet <png>]", &jage::renderer::cmd_ao, None,
             {.values = "size form radius frames rays stride", .paths = "sheet", .flags = "no-temporal timing"});
JAGE_TEST_SCENE_PROBE("ambient-occlusion", "renderer", &jage::renderer::probe_ambient_occlusion);
