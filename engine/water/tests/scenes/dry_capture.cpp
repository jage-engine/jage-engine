// The dry volumes' stills, their cost and probes (manual 37, "Dry volumes"): `jage ocean dry`, four places a rough sea stays out of.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "dry_capture.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/dynamic_mesh.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/water/dry.hpp"
#include "jage/water/capture.hpp"
#include "jage/weather/render.hpp"
#include "jage/weather/weather.hpp"

namespace jage::water::detail {
namespace {
namespace rn = renderer;
namespace r = rhi;
namespace rg = rendergraph;
using core::json::Array;
using core::json::Object;
using core::json::Value;
using schema::Vec3;

constexpr double kPi = 3.14159265358979323846;
constexpr double kStillSeconds = 120;
constexpr std::uint32_t kHz = 30;
constexpr std::uint64_t kCaissonAsset = 0x7D21C0AA01ull, kBasinAsset = 0x7D21C0AA02ull;
// the hall's window in its +z wall: x, y, and the wall's inner face
constexpr double kWindow[5] = {-7, 7, 0.6, 3.6, 12};

}  // namespace
schema::Quat look_rotation(double fx, double fy, double fz) {
    const double len = std::sqrt(fx * fx + fy * fy + fz * fz);
    const double yaw = std::atan2(-fx / len, -fz / len), pitch = std::asin(std::clamp(fy / len, -1.0, 1.0));
    const double cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
    return {static_cast<float>(cy * sp), static_cast<float>(sy * cp), static_cast<float>(-sy * sp), static_cast<float>(cy * cp)};
}
namespace {

// triangles with one normal each, wound so that it is the right hand's
struct Solid {
    std::vector<Vec3> p, n;
    std::vector<std::uint32_t> i;
    void face(std::initializer_list<Vec3> corners) {
        const std::vector<Vec3> c(corners);
        const Vec3 a{c[1].x - c[0].x, c[1].y - c[0].y, c[1].z - c[0].z}, b{c[2].x - c[0].x, c[2].y - c[0].y, c[2].z - c[0].z};
        Vec3 q{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
        const float len = std::max(std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z), 1e-20f);
        q = {q.x / len, q.y / len, q.z / len};
        const auto base = static_cast<std::uint32_t>(p.size());
        for (const Vec3& v : c) { p.push_back(v); n.push_back(q); }
        for (std::uint32_t k = 1; k + 1 < c.size(); ++k) i.insert(i.end(), {base, base + k, base + k + 1});
    }
};
}  // namespace
std::uint64_t upload_faces(rn::Renderer& rnd, const char* name, const std::vector<Vec3>& p, const std::vector<Vec3>& n, const std::vector<std::uint32_t>& i, std::vector<schema::Vec2> uv) {
    const std::uint64_t mesh = rnd.create_mesh(name);
    rn::DynamicMesh* dm = rnd.dynamic_mesh(mesh);
    if (dm == nullptr) return mesh;
    uv.reserve(p.size());
    if (uv.empty()) for (const Vec3& v : p) uv.push_back({(v.x + v.y) / 8, (v.z + v.y) / 8});
    dm->clear();
    (void)dm->set_index_format(rn::IndexFormat::UInt32);
    (void)dm->set_positions(p);
    (void)dm->set_normals(n);
    (void)dm->set_tangents(std::vector<schema::Vec4>(p.size(), {1, 0, 0, 1}));
    (void)dm->set_uvs(0, uv);
    dm->set_submesh_count(1);
    (void)dm->set_indices(i, 0);
    return mesh;
}
namespace {

struct Builder {
    ecs::World& w;
    rn::Renderer& rnd;
    DryScene& scene;
    std::uint64_t cube = 0;
    std::uint64_t material(const char* name, schema::Color color, float smooth) {
        rn::RuntimeMaterial m("Lit");
        (void)m.set_color("_BaseColor", color);
        (void)m.set_float("_Smoothness", smooth);
        scene.materials.push_back(rnd.create_material(name, m));
        return scene.materials.back();
    }
    std::uint64_t mesh(const char* name, const Solid& s) {
        scene.meshes.push_back(upload_faces(rnd, name, s.p, s.n, s.i));
        return scene.meshes.back();
    }
    ecs::Entity draw(std::uint64_t id, std::uint64_t mat, Vec3 at = {}, Vec3 scale = {1, 1, 1}) {
        const ecs::Entity e = w.create<scene::Transform, rn::MeshRenderer>();
        scene::Transform& t = *w.get<scene::Transform>(e);
        t.position = at;
        t.scale = scale;
        rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(e);
        mr.mesh.id = rn::Renderer::submesh_id(id, 0);
        mr.material.id = mat;
        return e;
    }
    // a block between two corners
    ecs::Entity block(std::uint64_t mat, Vec3 lo, Vec3 hi) {
        if (cube == 0) {
            Solid s;
            constexpr float h = 0.5f;
            s.face({{h, -h, -h}, {h, h, -h}, {h, h, h}, {h, -h, h}});
            s.face({{-h, -h, -h}, {-h, -h, h}, {-h, h, h}, {-h, h, -h}});
            s.face({{-h, h, -h}, {-h, h, h}, {h, h, h}, {h, h, -h}});
            s.face({{-h, -h, -h}, {h, -h, -h}, {h, -h, h}, {-h, -h, h}});
            s.face({{-h, -h, h}, {h, -h, h}, {h, h, h}, {-h, h, h}});
            s.face({{-h, -h, -h}, {-h, h, -h}, {h, h, -h}, {h, -h, -h}});
            cube = mesh("dry-block", s);
        }
        return draw(cube, mat, {(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2}, {hi.x - lo.x, hi.y - lo.y, hi.z - lo.z});
    }
    ecs::Entity volume(ExcluderShape shape, Vec3 lo, Vec3 hi) {
        const ecs::Entity e = w.create<scene::Transform, WaterExcluder>();
        w.get<scene::Transform>(e)->position = {(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2};
        WaterExcluder& x = *w.get<WaterExcluder>(e);
        x.shape = shape;
        x.size = {hi.x - lo.x, hi.y - lo.y, hi.z - lo.z};
        scene.volumes.push_back(e);
        return e;
    }
    void lamp(Vec3 at, float candela, float range) {
        const ecs::Entity e = w.create<scene::Transform, rn::Light>();
        w.get<scene::Transform>(e)->position = at;
        rn::Light& l = *w.get<rn::Light>(e);
        l.kind = rn::LightKind::Point;
        rn::set_reference_intensity(l, candela);
        l.color = {1, 0.86f, 0.66f, 1};
        l.range = range;
        l.shadows = false;
    }
};

void pit(Builder& b) {
    const std::uint64_t concrete = b.material("dry-concrete", {0.44f, 0.43f, 0.40f, 1}, 0.2f), crate = b.material("dry-crate", {0.42f, 0.20f, 0.07f, 1}, 0.25f);
    b.block(concrete, {-21.5f, -9.5f, -13.5f}, {21.5f, -8, 13.5f});
    b.block(concrete, {-21.5f, -9.5f, -13.5f}, {21.5f, 1.2f, -12});
    b.block(concrete, {-21.5f, -9.5f, 12}, {21.5f, 1.2f, 13.5f});
    b.block(concrete, {-21.5f, -9.5f, -12}, {-20, 1.2f, 12});
    b.block(concrete, {20, -9.5f, -12}, {21.5f, 1.2f, 12});
    for (int k = 0; k < 7; ++k) {
        const float x = -15.0f + 4.6f * static_cast<float>(k), z = (k & 1) != 0 ? -5.0f : 3.0f, h = 1.0f + 0.4f * static_cast<float>(k % 3);
        b.block(crate, {x, -8, z}, {x + h, -8 + h, z + h});
    }
    // up to the middle of the walls, the two touching over the pit's middle
    (void)b.volume(ExcluderShape::Box, {-20.75f, -9, -12.75f}, {0, 5, 12.75f});
    (void)b.volume(ExcluderShape::Box, {0, -9, -12.75f}, {20.75f, 5, 12.75f});
}

void caisson(Builder& b) {
    const std::uint64_t steel = b.material("dry-steel", {0.30f, 0.12f, 0.06f, 1}, 0.35f), crate = b.material("dry-crate", {0.40f, 0.38f, 0.12f, 1}, 0.25f);
    constexpr int n = 64;
    const auto at = [](double radius, int k, float y) {
        const double a = 2 * kPi * static_cast<double>(k % n) / n;
        return Vec3{static_cast<float>(radius * std::cos(a)), y, static_cast<float>(radius * std::sin(a))};
    };
    Solid wall, fill;
    for (int k = 0; k < n; ++k) {
        wall.face({at(13, k, -10), at(13, k, 1.6f), at(13, k + 1, 1.6f), at(13, k + 1, -10)});
        wall.face({at(12, k + 1, -10), at(12, k + 1, 1.6f), at(12, k, 1.6f), at(12, k, -10)});
        wall.face({at(12, k + 1, 1.6f), at(13, k + 1, 1.6f), at(13, k, 1.6f), at(12, k, 1.6f)});
        wall.face({{0, -9, 0}, at(12, k + 1, -9), at(12, k, -9)});
        // the volume: a cylinder up to the middle of the wall
        fill.face({at(12.5, k, -9.5f), at(12.5, k, 6), at(12.5, k + 1, 6), at(12.5, k + 1, -9.5f)});
        fill.face({{0, 6, 0}, at(12.5, k + 1, 6), at(12.5, k, 6)});
        fill.face({{0, -9.5f, 0}, at(12.5, k, -9.5f), at(12.5, k + 1, -9.5f)});
    }
    b.draw(b.mesh("dry-caisson", wall), steel);
    b.block(crate, {-3, -9, -2}, {1, -6.5f, 2});
    b.block(crate, {4, -9, 1}, {5.5f, -7.5f, 2.5f});
    if (bind_dry_mesh(kCaissonAsset, fill.p, fill.i)) b.scene.assets.push_back(kCaissonAsset);
    const ecs::Entity e = b.volume(ExcluderShape::Mesh, {0, 0, 0}, {0, 0, 0});
    b.w.get<WaterExcluder>(e)->mesh.id = kCaissonAsset;
}

void hall(Builder& b) {
    const std::uint64_t concrete = b.material("dry-concrete", {0.44f, 0.43f, 0.40f, 1}, 0.2f), crate = b.material("dry-crate", {0.36f, 0.18f, 0.08f, 1}, 0.25f);
    const float wx0 = static_cast<float>(kWindow[0]), wx1 = static_cast<float>(kWindow[1]), wy0 = static_cast<float>(kWindow[2]), wy1 = static_cast<float>(kWindow[3]);
    b.block(concrete, {-21, -11, -13}, {21, -10, 13});
    b.block(concrete, {-21, 4.5f, -13}, {21, 5.5f, 13});
    b.block(concrete, {-21, -10, -13}, {21, 4.5f, -12});
    b.block(concrete, {20, -10, -12}, {21, 4.5f, 12});
    // the seaward wall around its window
    b.block(concrete, {-21, -10, 12}, {21, wy0, 13});
    b.block(concrete, {-21, wy1, 12}, {21, 4.5f, 13});
    b.block(concrete, {-21, wy0, 12}, {wx0, wy1, 13});
    b.block(concrete, {wx1, wy0, 12}, {21, wy1, 13});
    // the wall around the tunnel's mouth, the tunnel and its end
    b.block(concrete, {-21, -10, -12}, {-20, 4.5f, -2});
    b.block(concrete, {-21, -10, 2}, {-20, 4.5f, 12});
    b.block(concrete, {-21, -6.5f, -2}, {-20, 4.5f, 2});
    b.block(concrete, {-43, -11, -3}, {-21, -10, 3});
    b.block(concrete, {-43, -6.5f, -3}, {-21, -5.5f, 3});
    b.block(concrete, {-43, -10, -3}, {-21, -6.5f, -2});
    b.block(concrete, {-43, -10, 2}, {-21, -6.5f, 3});
    b.block(concrete, {-43, -10, -2}, {-42, -6.5f, 2});
    // a gallery under the window, crates on the floor
    b.block(concrete, {-10, 0, 9}, {10, 0.2f, 12});
    for (int k = 0; k < 5; ++k) {
        const float x = -14.0f + 6.0f * static_cast<float>(k), z = (k & 1) != 0 ? -6.0f : 1.0f, h = 1.5f + 0.7f * static_cast<float>(k % 3);
        b.block(crate, {x, -10, z}, {x + h, -10 + h, z + h});
    }
    b.lamp({-9, 1, -3}, 26, 40);
    b.lamp({9, 1, -3}, 26, 40);
    b.lamp({-32, -7.2f, 0}, 6, 18);
    (void)b.volume(ExcluderShape::Box, {-20.5f, -10.5f, -12.5f}, {20.5f, 5, 12.5f});
    (void)b.volume(ExcluderShape::Box, {-42.5f, -10.5f, -2.5f}, {-20.5f, -6, 2.5f});
}

double smooth(double a, double b, double x) { const double t = std::clamp((x - a) / (b - a), 0.0, 1.0); return t * t * (3 - 2 * t); }
// the ground of the basin's coast: land 4 m over the sea, a beach to the sea along +x, a hollow 11 m under the sea of a wavy outline
double ground_at(double x, double z) {
    double h = 4 + 0.9 * std::sin(x * 0.061 + 1) * std::cos(z * 0.047) + 0.4 * std::sin(z * 0.13 + x * 0.09);
    const double shore = 78 + 9 * std::sin(z * 0.031) + 4 * std::sin(z * 0.083 + 2);
    h += (-9 - h) * smooth(shore - 26, shore + 48, x);
    const double a = std::atan2(z, x + 18), d = std::hypot(x + 18, z), rim = 44 + 9 * std::sin(3 * a) + 5 * std::sin(5 * a + 1);
    return h + (-11 - h) * smooth(rim + 9, rim - 20, d);
}
constexpr std::uint32_t kGroundSide = 161;
constexpr double kGroundStep = 2, kGroundHalf = (kGroundSide - 1) * kGroundStep / 2;

void basin(Builder& b) {
    const std::uint64_t sand = b.material("dry-sand", {0.46f, 0.40f, 0.29f, 1}, 0.12f), hut = b.material("dry-hut", {0.40f, 0.14f, 0.08f, 1}, 0.25f);
    GroundGrid g;
    g.width = g.depth = kGroundSide;
    g.x = g.z = -kGroundHalf;
    g.spacing = kGroundStep;
    std::vector<Vec3> p, n;
    std::vector<std::uint32_t> idx;
    for (std::uint32_t z = 0; z < kGroundSide; ++z)
        for (std::uint32_t x = 0; x < kGroundSide; ++x) {
            const double wx = g.x + x * kGroundStep, wz = g.z + z * kGroundStep, dx = ground_at(wx + 1, wz) - ground_at(wx - 1, wz), dz = ground_at(wx, wz + 1) - ground_at(wx, wz - 1);
            const double len = std::sqrt(dx * dx + dz * dz + 4);
            g.heights.push_back(static_cast<float>(ground_at(wx, wz)));
            p.push_back({static_cast<float>(wx), g.heights.back(), static_cast<float>(wz)});
            n.push_back({static_cast<float>(-dx / len), static_cast<float>(2 / len), static_cast<float>(-dz / len)});
        }
    for (std::uint32_t z = 0; z + 1 < kGroundSide; ++z)
        for (std::uint32_t x = 0; x + 1 < kGroundSide; ++x) { const std::uint32_t a = z * kGroundSide + x, c = a + kGroundSide; idx.insert(idx.end(), {a, c, a + 1, a + 1, c, c + 1}); }
    b.scene.meshes.push_back(upload_faces(b.rnd, "dry-ground", p, n, idx));
    b.draw(b.scene.meshes.back(), sand);
    for (int k = 0; k < 6; ++k) {
        const float x = -34.0f + 9.0f * static_cast<float>(k % 3), z = k < 3 ? -9.0f : 8.0f;
        b.block(hut, {x, -12, z}, {x + 4, -8.2f, z + 5});
    }
    std::vector<Basin> found;
    std::string error;
    if (!find_basins(g, BasinOptions{}, found, error) || found.empty()) { core::emit(core::Severity::Error, "water", "the dry place has no basin: " + error); return; }
    const Basin& f = found.front();
    if (bind_dry_mask(kBasinAsset, f.width, f.height, f.mask)) b.scene.assets.push_back(kBasinAsset);
    const ecs::Entity e = b.volume(ExcluderShape::Mask, {static_cast<float>(f.min_x), f.bottom, static_cast<float>(f.min_z)}, {static_cast<float>(f.max_x), f.top, static_cast<float>(f.max_z)});
    b.w.get<WaterExcluder>(e)->mask.id = kBasinAsset;
}

rn::RenderSettings with_time(rn::RenderSettings s, double seconds) { s.time_seconds = seconds; return s; }

void update_transforms(ecs::World& w) {
    scene::TransformSystem transforms;
    (void)transforms.update(w);
}
}  // namespace
// the third frame of one moment: the ground reads the shore field of the frame before it
bool settle_frames(ecs::World& w, rn::Renderer& rnd, const rn::RenderSettings& s, std::vector<std::uint8_t>& px, std::string& error) {
    rnd.reset_history();
    for (int k = 0; k < 3; ++k) {
        update_transforms(w);
        if (!rnd.render_to_image(w, s, px, error)) return false;
    }
    return true;
}
namespace {
std::uint32_t apart(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, std::size_t pixel) {
    int most = 0;
    for (std::size_t c = 0; c < 3; ++c) most = std::max(most, std::abs(static_cast<int>(a[pixel * 4 + c]) - static_cast<int>(b[pixel * 4 + c])));
    return static_cast<std::uint32_t>(most);
}
// a pixel's ray per metre of view depth
struct Rays {
    double right[3], up[3], ahead[3], tx, ty;
    std::uint32_t width, height;
    Rays(const DryEye& e, const rn::RenderSettings& s) : width(s.width), height(s.height) {
        double f[3] = {e.look[0] - e.at[0], e.look[1] - e.at[1], e.look[2] - e.at[2]};
        const double len = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]), flat = std::hypot(f[0], f[2]);
        for (int k = 0; k < 3; ++k) ahead[k] = f[k] / len;
        right[0] = -f[2] / flat; right[1] = 0; right[2] = f[0] / flat;
        up[0] = right[1] * ahead[2] - right[2] * ahead[1]; up[1] = right[2] * ahead[0] - right[0] * ahead[2]; up[2] = right[0] * ahead[1] - right[1] * ahead[0];
        ty = std::tan(static_cast<double>(e.fov) * kPi / 360);
        tx = ty * static_cast<double>(s.width) / static_cast<double>(s.height);
    }
    void at(std::uint32_t col, std::uint32_t row, double (&d)[3]) const {
        const double x = ((static_cast<double>(col) + 0.5) / width * 2 - 1) * tx, y = (1 - (static_cast<double>(row) + 0.5) / height * 2) * ty;
        for (int k = 0; k < 3; ++k) d[k] = ahead[k] + right[k] * x + up[k] * y;
    }
};
}  // namespace

std::vector<DryEye> dry_eyes() {
    return {{"pit", DryPlace::Pit, {-34, 13, 30}, {2, -5, -2}, 55},
            {"pit-floor", DryPlace::Pit, {-17, -5.4, 9.5}, {12, -1.5, -11}, 70},
            {"pit-joint", DryPlace::Pit, {0.5, 6, 24}, {0, -2, 0}, 45},
            {"caisson", DryPlace::Caisson, {-22, 11, 20}, {0, -3, 0}, 55},
            {"caisson-wall", DryPlace::Caisson, {-9, 3.4, 9}, {9, 0.6, -6}, 55},
            {"hall", DryPlace::Hall, {15, -7.6, -9}, {-6, -1.5, 12}, 70},
            {"hall-window", DryPlace::Hall, {-2.5, 2.3, 7.5}, {2.5, 1.7, 20}, 60},
            {"hall-tunnel", DryPlace::Hall, {-3, -7.5, 1}, {-30, -8.4, 0}, 60},
            {"hall-outside", DryPlace::Hall, {16, 7, 38}, {0, 1.5, 12}, 50},
            {"basin", DryPlace::Basin, {92, 42, 92}, {4, -3, -8}, 60},
            {"basin-ridge", DryPlace::Basin, {36, 12, 40}, {52, 0, -30}, 65},
            {"basin-floor", DryPlace::Basin, {-44, -7.6, 16}, {40, -1, -10}, 65}};
}

ecs::Entity add_stage(ecs::World& w, OceanTier tier, bool sky, float hour, float turned) {
    Vec3 to_sun{0.45f, 0.62f, 0.64f};
    Vec3 color{1, 0.95f, 0.88f};
    float strength = 3;
    ecs::Entity sky_entity;
    if (sky) {
        const ecs::Entity we = w.create<weather::Weather>();
        weather::Weather& wt = *w.get<weather::Weather>(we);
        wt.preset = weather::WeatherPreset::Custom;
        wt.wind_speed = 6;
        wt.wind_direction = 30;
        wt.cloud_coverage = 0.35f;
        wt.cloud_density = 0.4f;
        wt.cirrus = 0.5f;
        wt.cloud_altitude = 2600;
        wt.cloud_thickness = 500;
        wt.seed = 11;
        wt.tier = static_cast<weather::WaterWeatherTier>(tier);
        sky_entity = w.create<weather::Sky>();
        w.get<weather::Sky>(sky_entity)->time_of_day = hour;
        w.get<weather::Sky>(sky_entity)->sun_azimuth = turned;
        const weather::Frame f = weather::frame(w, core::saturate_cast<std::uint64_t>(kStillSeconds * kHz), kHz, kStillSeconds);
        to_sun = f.sun;
        color = f.sun_color;
        strength = std::max({color.x, color.y, color.z, 1e-4f});
        color = {color.x / strength, color.y / strength, color.z / strength};
    }
    const ecs::Entity sun = w.create<scene::Transform, rn::Light>();
    w.get<scene::Transform>(sun)->rotation = look_rotation(-static_cast<double>(to_sun.x), -static_cast<double>(to_sun.y), -static_cast<double>(to_sun.z));
    rn::Light& l = *w.get<rn::Light>(sun);
    l.kind = rn::LightKind::Directional;
    rn::set_reference_intensity(l, strength);
    l.color = {color.x, color.y, color.z, 1};
    l.shadows = true;
    if (sky) w.get<weather::Sky>(sky_entity)->sun = schema::EntityRef{sun.id()};
    const ecs::Entity env = w.create<rn::Environment>();
    rn::Environment& e = *w.get<rn::Environment>(env);
    e.sun = schema::EntityRef{sun.id()};
    e.ambient_mode = rn::AmbientMode::Trilight;
    e.ambient_sky_color = {0.24f, 0.32f, 0.44f, 1};
    e.ambient_equator_color = {0.17f, 0.20f, 0.23f, 1};
    e.ambient_ground_color = {0.07f, 0.07f, 0.07f, 1};
    const ecs::Entity camera = w.create<scene::Transform, rn::Camera>();
    rn::Camera& c = *w.get<rn::Camera>(camera);
    c.near_plane = 0.1f;
    c.far_plane = 6000;
    c.main = true;
    c.clear_color = {0.45f, 0.58f, 0.72f, 1};
    if (sky) c.exposure_mode = rn::ExposureMode::Auto;
    return camera;
}

DryScene build_dry_place(ecs::World& w, rn::Renderer& rnd, DryPlace place, OceanTier tier, bool sky) {
    link_water_components();
    rn::link_renderer_components();
    DryScene sc;
    Builder b{w, rnd, sc};
    sc.ocean = w.create<scene::Transform, Ocean>();
    Ocean& o = *w.get<Ocean>(sc.ocean);
    o.weather = WeatherLink::Manual;
    o.tier = tier;
    o.preset = place == DryPlace::Basin ? OceanPreset::Tropical : OceanPreset::Swell;
    if (place == DryPlace::Basin) {
        o.surf_height = 0.8f;
        o.surf_wavelength = 22;
        o.surf_speed = 4;
        o.surf_band = 14;
        o.surf_reach = 9;
    }
    sc.camera = add_stage(w, tier, sky);
    if (place == DryPlace::Pit) pit(b);
    if (place == DryPlace::Caisson) caisson(b);
    if (place == DryPlace::Hall) hall(b);
    if (place == DryPlace::Basin) basin(b);
    return sc;
}
void release_dry_place(rn::Renderer& rnd, const DryScene& sc) {
    for (const std::uint64_t m : sc.meshes) (void)rnd.destroy_mesh(m);
    for (const std::uint64_t m : sc.materials) (void)rnd.destroy_material(m);
    for (const std::uint64_t a : sc.assets) forget_dry_asset(a);
}
void look_from(ecs::World& w, const DryScene& sc, const DryEye& eye) {
    scene::Transform& t = *w.get<scene::Transform>(sc.camera);
    t.position = {static_cast<float>(eye.at[0]), static_cast<float>(eye.at[1]), static_cast<float>(eye.at[2])};
    t.rotation = look_rotation(eye.look[0] - eye.at[0], eye.look[1] - eye.at[1], eye.look[2] - eye.at[2]);
    rn::Camera& c = *w.get<rn::Camera>(sc.camera);
    c.fov = eye.fov;
    c.orthographic = false;
}
void look_down(ecs::World& w, const DryScene& sc, double x, double z, double half) {
    scene::Transform& t = *w.get<scene::Transform>(sc.camera);
    t.position = {static_cast<float>(x), 80, static_cast<float>(z)};
    t.rotation = {-0.70710678f, 0, 0, 0.70710678f};
    rn::Camera& c = *w.get<rn::Camera>(sc.camera);
    c.orthographic = true;
    c.ortho_size = static_cast<float>(half);
}
void enable_volumes(ecs::World& w, const DryScene& sc, bool on) {
    for (const ecs::Entity e : sc.volumes) w.set_enabled(e, on);
}
rn::RenderSettings dry_settings(std::uint32_t width, std::uint32_t height, OceanTier tier) {
    rn::RenderSettings s;
    s.width = width;
    s.height = height;
    s.msaa = 4;
    s.shadow_distance = 160;
    s.time_seconds = kStillSeconds;
    s.post = false;
    s.water_weather_tier = static_cast<rn::WaterWeatherTier>(tier);
    return s;
}

bool check_dry_view(ecs::World& w, rn::Renderer& rnd, const DryScene& sc, const DryEye& eye, const rn::RenderSettings& s, DryCheck& out, std::string& error) {
    look_from(w, sc, eye);
    std::vector<std::uint8_t> px;
    std::vector<float> without, with;
    std::uint32_t dw = 0, dh = 0;
    enable_volumes(w, sc, false);
    bool ok = settle_frames(w, rnd, s, px, error) && read_front_depth(rnd, without, dw, dh);
    enable_volumes(w, sc, true);
    ok = ok && settle_frames(w, rnd, s, px, error) && read_front_depth(rnd, with, dw, dh);
    if (!ok || without.size() != with.size() || without.size() != std::size_t{dw} * dh) { if (error.empty()) error = "no water depth to read"; return false; }
    const auto dry = dry_volumes(w);
    if (dry == nullptr) { error = "the place has no dry volume"; return false; }
    rn::RenderSettings read = s;
    read.width = dw;
    read.height = dh;
    const Rays rays(eye, read);
    out = {};
    for (std::uint32_t y = 0; y < dh; ++y)
        for (std::uint32_t x = 0; x < dw; ++x) {
            const std::size_t i = std::size_t{y} * dw + x;
            if (without[i] > 1e29f) { out.wrong += with[i] > 1e29f ? 0u : 1u; continue; }
            double d[3];
            rays.at(x, y, d);
            // 1 dry, 0 sea, 2 within the margin of the border, which a depth in 32 bits blurs with the distance
            const auto place = [&](float depth) {
                const double z = static_cast<double>(depth), margin = 0.02 + 2e-4 * z;
                std::uint32_t in = 0;
                for (int k = 0; k < 7; ++k) {
                    double q[3];
                    for (int a = 0; a < 3; ++a) q[a] = eye.at[static_cast<std::size_t>(a)] + d[a] * z + (k == 2 * a + 1 ? margin : k == 2 * a + 2 ? -margin : 0);
                    in += dry->sea_dry({static_cast<float>(q[0]), static_cast<float>(q[1]), static_cast<float>(q[2])}, 0) ? 1u : 0u;
                }
                return in == 7 ? 1 : in == 0 ? 0 : 2;
            };
            const int before = place(without[i]), after = with[i] > 1e29f ? 0 : place(with[i]);
            if (before == 2 || after == 2) { ++out.border; continue; }
            if (before == 0) { ++out.kept; out.wrong += with[i] == without[i] ? 0u : 1u; }
            else { ++out.gone; out.wrong += with[i] > without[i] && after == 0 ? 0u : 1u; }
        }
    return true;
}

bool check_dry_ground(ecs::World& w, rn::Renderer& rnd, const DryScene& sc, DryPlace place, const rn::RenderSettings& s, DryGround& out, std::string& error) {
    const double half = place == DryPlace::Basin ? 100 : 26, x0 = place == DryPlace::Basin ? 10 : 0;
    look_down(w, sc, x0, 0, half);
    std::vector<std::uint8_t> with, none;
    enable_volumes(w, sc, true);
    bool ok = settle_frames(w, rnd, s, with, error);
    w.set_enabled(sc.ocean, false);
    ok = ok && settle_frames(w, rnd, s, none, error);
    w.set_enabled(sc.ocean, true);
    const auto dry = dry_volumes(w);
    if (!ok || dry == nullptr || with.size() != none.size()) return false;
    out = {};
    const double step = 2 * half / s.height, margin = 2 * step;
    for (std::uint32_t row = 0; row < s.height; ++row)
        for (std::uint32_t col = 0; col < s.width; ++col) {
            const double x = x0 + (static_cast<double>(col) + 0.5 - s.width / 2.0) * step, z = (static_cast<double>(row) + 0.5 - s.height / 2.0) * step;
            std::uint32_t in = 0;
            for (int k = 0; k < 5; ++k) in += dry->sea_dry({static_cast<float>(x + (k == 1 ? margin : k == 2 ? -margin : 0)), 0, static_cast<float>(z + (k == 3 ? margin : k == 4 ? -margin : 0))}, 0) ? 1u : 0u;
            const std::uint32_t step255 = apart(with, none, std::size_t{row} * s.width + col);
            if (in == 5) { ++out.dry; out.changed += step255 > 1 ? 1u : 0u; }
            else if (in == 0) out.sea += step255 > 1 ? 1u : 0u;
        }
    return true;
}

bool check_dry_window(ecs::World& w, rn::Renderer& rnd, const DryScene& sc, const DryEye& eye, const rn::RenderSettings& s, DryWindow& out, std::string& error) {
    look_from(w, sc, eye);
    std::vector<std::uint8_t> with, none;
    enable_volumes(w, sc, true);
    bool ok = settle_frames(w, rnd, s, with, error);
    w.set_enabled(sc.ocean, false);
    ok = ok && settle_frames(w, rnd, s, none, error);
    w.set_enabled(sc.ocean, true);
    if (!ok || with.size() != none.size()) return false;
    const Rays rays(eye, s);
    out = {};
    // a pixel beyond the window's edge still holds samples of it
    const double edge = 2.0 * (kWindow[4] + 1 - eye.at[2]) * rays.ty / s.height * 2;
    for (std::uint32_t row = 0; row < s.height; ++row)
        for (std::uint32_t col = 0; col < s.width; ++col) {
            if (apart(with, none, std::size_t{row} * s.width + col) <= 1) continue;
            double d[3];
            rays.at(col, row, d);
            const double t = (kWindow[4] - eye.at[2]) / d[2], x = eye.at[0] + d[0] * t, y = eye.at[1] + d[1] * t;
            const bool window = t > 0 && x > kWindow[0] - edge && x < kWindow[1] + edge && y > kWindow[2] - edge && y < kWindow[3] + edge;
            (window ? out.through : out.inside) += 1;
        }
    return true;
}

DryScene build_quay(ecs::World& world, rn::Renderer& rnd, OceanTier tier, bool fleet, bool sky, std::string& error) {
    link_water_components();
    rn::link_renderer_components();
    DryScene sc;
    sc.camera = add_stage(world, tier, sky);
    const auto lake = world.create<scene::Transform, Water>();
    world.get<scene::Transform>(lake)->position.y = -4;
    world.get<Water>(lake)->size = {600, 8, 600};
    Builder b{world, rnd, sc};
    const auto wood = b.material("quay-wood", {0.37f, 0.19f, 0.08f, 1}, 0.25f);
    const auto paint = b.material("quay-paint", {0.12f, 0.24f, 0.28f, 1}, 0.34f);
    const auto stone = b.material("quay-stone", {0.28f, 0.26f, 0.24f, 1}, 0.12f);
    const auto trim = b.material("quay-trim", {0.79f, 0.66f, 0.39f, 1}, 0.31f);
    constexpr Vec3 rim[] = {{-5, 0.84f, -1.1f}, {-2, 0.78f, -1.65f}, {2, 0.78f, -1.65f}, {4, 0.9f, -1.1f}, {5.6f, 1.2f, 0},
                            {4, 0.9f, 1.1f}, {2, 0.78f, 1.65f}, {-2, 0.78f, 1.65f}, {-5, 0.84f, 1.1f}};
    const auto keel = [](Vec3 p) -> Vec3 { return {p.x * 0.9f, -0.72f, p.z * 0.64f}; };
    const auto inner = [](Vec3 p) -> Vec3 { return {p.x * 0.98f, p.y, p.z * 0.94f}; };
    Solid hull, floor, rail;
    for (std::size_t k = 0; k < std::size(rim); ++k) {
        const auto p = rim[k], q = rim[(k + 1) % std::size(rim)], a = keel(p), c = keel(q);
        hull.face({a, p, q, c});
        hull.face({{0, a.y, 0}, a, c});
        floor.face({inner(c), inner(q), inner(p), inner(a)});
        floor.face({{0, a.y, 0}, inner(c), inner(a)});
        rail.face({p, inner(p), inner(q), q});
    }
    HullMesh closed;
    constexpr std::uint64_t kBoat = 0x7D21C0AA04ull;
    if (!close_hull({hull.p, hull.i}, closed, error)) return sc;
    if (!bind_dry_mesh(kBoat, closed.positions, closed.indices)) { error = "quay hull field failed"; return sc; }
    sc.assets.push_back(kBoat);
    const auto shell = b.mesh("quay-hull", hull), boards = b.mesh("quay-floor", floor), lip = b.mesh("quay-rail", rail);
    const int rows = fleet ? 4 : 1, columns = fleet ? 8 : 1;
    for (int j = 0; j < rows; ++j) {
        const float z = static_cast<float>(2 * j - rows + 1) * 5;
        b.block(stone, {-65, -3, z - 5}, {65, 0.45f, z - 3});
        for (int k = 0; k < columns; ++k) {
            const float x = static_cast<float>(2 * k - columns + 1) * 7;
            b.block(wood, {x - 4, -2, z - 3.5f}, {x - 3.6f, 1.1f, z - 3.1f});
            const Vec3 at{x, 0, z};
            sc.boat_parts.push_back(b.draw(shell, paint, at));
            sc.boat_parts.push_back(b.draw(boards, wood, at));
            sc.boat_parts.push_back(b.draw(lip, trim, at));
            for (float seat : {-2.6f, 0.0f, 2.6f})
                sc.boat_parts.push_back(b.block(wood, {x + seat - 0.25f, 0.3f, z - 1.35f}, {x + seat + 0.25f, 0.41f, z + 1.35f}));
            const auto v = world.create<scene::Transform, WaterExcluder>();
            world.get<scene::Transform>(v)->position = at;
            auto& dry = *world.get<WaterExcluder>(v);
            dry.shape = ExcluderShape::Mesh;
            dry.mesh.id = kBoat;
            dry.waters = ExcluderWaters::All;
            sc.volumes.push_back(v);
        }
    }
    const double dist = fleet ? 170 : 20, height = fleet ? 54 : 7;
    look_from(world, sc, {"quay", DryPlace::Pit, {0, height, std::sqrt(dist * dist - height * height)}, {0, 0, 0}, fleet ? 38.0f : 48.0f});
    return sc;
}

namespace {
struct Stills {
    std::string out_dir;
    OceanTier tier = OceanTier::High;
    std::uint32_t width = 1920, height = 1080;
    std::vector<std::string> cameras;
    std::uint32_t timing_frames = 0, boats = 0;
    std::vector<std::uint32_t> volumes{0, 10, 300};
    double seconds = kStillSeconds;
};
struct Shot { std::string camera, before, after; };
struct Cost {
    std::uint32_t volumes = 0, in_view = 0, frames = 0;
    double cpu_ms = 0, gpu_ms = 0, prepass_gpu_ms = 0, water_gpu_ms = 0, shading_gpu_ms = 0, wall_ms = 0, index_ms = 0, sample_ns = 0;
    std::uint64_t bytes = 0;
};

}  // namespace
bool write_still(const std::string& path, std::uint32_t w, std::uint32_t h, std::vector<std::uint8_t> px, std::string& error) {
    assets::Image img;
    img.width = w;
    img.height = h;
    img.pixels = std::move(px);
    if (platform::write_file(path, assets::encode_png(img))) return true;
    error = "cannot write " + path;
    return false;
}
namespace {
double median(std::vector<double> v) {
    if (v.empty()) return 0;
    const auto at = v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2);
    std::nth_element(v.begin(), at, v.end());
    return *at;
}

}  // namespace
// one converged still as the captures of chapter 37 take theirs: the clipmap, the exposure, then the clouds
bool capture_still(r::Device& dev, rn::Renderer& rnd, ecs::World& w, const rn::RenderSettings& s, std::vector<std::uint8_t>& px, std::string& error) {
    update_transforms(w);
    if (!rn::start_still(rnd, w, s, error) || !rnd.render_to_image(w, s, px, error) || !past_early_frames(rnd, w, s, px, error)) return false;
    update_transforms(w);
    for (std::uint32_t f = 0; f < dev.frames_in_flight() + 2u; ++f) if (!rnd.render_to_image(w, s, px, error)) return false;
    weather::reset_cloud_history(rnd);
    for (std::uint32_t f = 0; f < weather::kCloudConvergedFrames; ++f) if (!rnd.render_to_image(w, s, px, error)) return false;
    return true;
}
namespace {

// `n` volumes on the open sea ahead of the camera, two boxes to a mask, each its own yaw: ten within 250 m, more out to 2.5 km
void scatter(ecs::World& w, std::uint32_t n, std::uint64_t mask) {
    std::uint32_t seed = 77;
    const auto next = [&](double lo, double hi) { seed = seed * 1664525u + 1013904223u; return lo + (hi - lo) * static_cast<double>(seed >> 8u) / 16777216.0; };
    for (std::uint32_t k = 0; k < n; ++k) {
        const double reach = k < 10 ? 250 : 2500, side = next(12, 40);
        const ecs::Entity e = w.create<scene::Transform, WaterExcluder>();
        scene::Transform& t = *w.get<scene::Transform>(e);
        const double z = -next(30, reach), x = next(-0.6, 0.6) * -z, yaw = next(0, kPi);
        t.position = {static_cast<float>(x), 0, static_cast<float>(z)};
        t.rotation = {0, static_cast<float>(std::sin(yaw / 2)), 0, static_cast<float>(std::cos(yaw / 2))};
        WaterExcluder& v = *w.get<WaterExcluder>(e);
        v.size = {static_cast<float>(side), 24, static_cast<float>(next(12, 40))};
        if (k % 3 == 2) { v.shape = ExcluderShape::Mask; v.mask.id = mask; }
    }
}

bool measure(r::Device& dev, rn::Renderer& rnd, const Stills& o, std::vector<Cost>& costs, std::string& error) {
    constexpr std::uint64_t kDisc = 0x7D21C0AA03ull;
    std::vector<std::uint8_t> disc(96 * 96);
    for (int z = 0; z < 96; ++z)
        for (int x = 0; x < 96; ++x) disc[static_cast<std::size_t>(z * 96 + x)] = static_cast<std::uint8_t>(std::clamp(127.5 + (40 - std::hypot(x - 47.5, z - 47.5)) * 16, 0.0, 255.0));
    (void)bind_dry_mask(kDisc, 96, 96, disc);
    struct Run { ecs::World w; DryScene scene; std::vector<double> cpu, gpu, prepass, water, shading, wall; };
    std::vector<std::unique_ptr<Run>> runs;
    for (const std::uint32_t n : o.volumes) {
        runs.push_back(std::make_unique<Run>());
        Run& run = *runs.back();
        if (o.boats != 0) {
            run.scene = build_quay(run.w, rnd, o.tier, o.boats == 32, true, error);
            if (!error.empty()) return false;
            if (n == 0) {
                for (const auto volume : run.scene.volumes) run.w.destroy(volume);
                run.scene.volumes.clear();
            }
            update_transforms(run.w);
            continue;
        }
        run.scene = build_dry_place(run.w, rnd, DryPlace::Pit, o.tier, true);
        // the open sea alone: the pit's walls and volumes go
        for (const ecs::Entity e : run.scene.volumes) run.w.destroy(e);
        run.scene.volumes.clear();
        std::vector<ecs::Entity> blocks;
        ecs::Query q(run.w, ecs::QueryDesc{{ecs::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t k = 0; k < v.count; ++k) blocks.push_back(v.entities()[k]);
        for (const ecs::Entity e : blocks) run.w.destroy(e);
        scatter(run.w, n, kDisc);
        look_from(run.w, run.scene, {"open", DryPlace::Pit, {0, 9, 0}, {0, 0, -60}, 60});
        update_transforms(run.w);
    }
    const rn::RenderSettings s = dry_settings(o.width, o.height, o.tier);
    r::TextureDesc td;
    td.width = o.width;
    td.height = o.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "dry-capture-target";
    const r::TextureHandle target = dev.create_texture(td);
    rg::Graph graph(dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    // blocks of frames per count in turn, so the GPU's clock moves all alike; a block's first frames still time the block before
    constexpr std::uint32_t kBlock = 30, kSettle = 8;
    const std::uint32_t blocks = std::max(1u, o.timing_frames / (kBlock - kSettle));
    const auto count = static_cast<std::uint32_t>(runs.size());
    std::vector<RenderStats> stats(count);
    for (std::uint32_t f = 0; f < blocks * count * kBlock && error.empty(); ++f) {
        const std::uint32_t at = (f / kBlock) % count;
        Run& run = *runs[at];
        const std::int64_t t0 = platform::monotonic_ns();
        dev.begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "dry-capture-target");
        rnd.render(run.w, graph, id, with_time(s, o.seconds + f / 60.0));
        graph.export_resource(id, r::ResourceState::Common);
        if (!graph.compile()) { error = "render graph did not compile"; break; }
        graph.execute();
        dev.end_frame();
        const double cpu = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
        dev.wait_idle();
        const double wall = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
        std::uint64_t all = 0, pre = 0, water = 0, shading = 0;
        for (const rg::PassStats& p : graph.frame_data().passes) {
            all += p.gpu_ns;
            if (p.name.starts_with("water-depth")) pre += p.gpu_ns;
            if (p.name.starts_with("water-")) water += p.gpu_ns;
            if (p.name == "forward-transparent") shading += p.gpu_ns;
        }
        if (f % kBlock < kSettle || all == 0) continue;
        stats[at] = render_stats(rnd);
        run.cpu.push_back(cpu);
        run.wall.push_back(wall);
        run.gpu.push_back(static_cast<double>(all) / 1e6);
        run.prepass.push_back(static_cast<double>(pre) / 1e6);
        run.water.push_back(static_cast<double>(water) / 1e6);
        run.shading.push_back(static_cast<double>(shading) / 1e6);
    }
    dev.wait_idle();
    graph.release();
    dev.destroy(target);
    for (std::uint32_t k = 0; k < count; ++k) {
        Run& run = *runs[k];
        Cost c;
        c.volumes = o.volumes[k];
        c.in_view = stats[k].dry_volumes;
        c.bytes = stats[k].dry_bytes;
        c.frames = static_cast<std::uint32_t>(run.gpu.size());
        c.cpu_ms = median(run.cpu);
        c.gpu_ms = median(run.gpu);
        c.prepass_gpu_ms = median(run.prepass);
        c.water_gpu_ms = median(run.water);
        c.shading_gpu_ms = median(run.shading);
        c.wall_ms = median(run.wall);
        // the index after one volume moved, and a sample of the sea at points over the scene
        std::vector<double> build, sample;
        ecs::Entity moved;
        ecs::Query q(run.w, ecs::QueryDesc{{ecs::type_id<WaterExcluder>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) if (v.count > 0) moved = v.entities()[0];
        for (int n = 0; n < 40 && moved.valid(); ++n) {
            run.w.get<scene::Transform>(moved)->position.x += 0.01f;
            const std::int64_t t0 = platform::monotonic_ns();
            (void)dry_volumes(run.w);
            build.push_back(static_cast<double>(platform::monotonic_ns() - t0) / 1e6);
        }
        c.index_ms = median(build);
        for (int n = 0; n < 20; ++n) {
            constexpr int kPoints = 256;
            float sum = 0;
            const std::int64_t t0 = platform::monotonic_ns();
            for (int p = 0; p < kPoints; ++p) {
                SurfaceSample out;
                if (sample_water(run.w, {static_cast<float>(p % 16) * 30 - 240, 0, static_cast<float>(p / 16) * -30 - 20}, core::saturate_cast<std::uint64_t>(kStillSeconds * kHz), kHz, out)) sum += out.height;
            }
            sample.push_back(static_cast<double>(platform::monotonic_ns() - t0) / kPoints + (std::isfinite(sum) ? 0 : 1));
        }
        c.sample_ns = median(sample);
        costs.push_back(c);
        release_dry_place(rnd, run.scene);
    }
    forget_dry_asset(kDisc);
    return error.empty();
}

bool capture(const Stills& o, std::vector<Shot>& shots, std::vector<Cost>& costs, std::string& error) {
    r::DeviceDesc dd;
    dd.name = "dry-capture";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { error = "a native graphics device is required"; return false; }
    rn::Renderer rnd(*dev);
    if (!rnd.init(error)) return false;
    attach_renderer(rnd);
    bool ok = o.out_dir.empty() || platform::create_directories(o.out_dir);
    if (!ok) error = "cannot create " + o.out_dir;
    constexpr const char* kTiers[4] = {"auto", "low", "medium", "high"};
    const std::vector<DryEye> eyes = dry_eyes();
    for (const std::string& name : o.cameras) {
        if (!ok || o.out_dir.empty() || (name != "quay20" && name != "quay170")) continue;
        ecs::World w;
        const auto sc = build_quay(w, rnd, o.tier, name == "quay170", true, error);
        const std::string stem = platform::join(o.out_dir, "dry-" + name + "-" + kTiers[static_cast<std::size_t>(o.tier)]);
        Shot shot{name, stem + "-without.png", stem + ".png"};
        for (bool on : {false, true}) {
            enable_volumes(w, sc, on);
            std::vector<std::uint8_t> px;
            ok = ok && error.empty() && capture_still(*dev, rnd, w, with_time(dry_settings(o.width, o.height, o.tier), o.seconds), px, error) &&
                 write_still(on ? shot.after : shot.before, o.width, o.height, std::move(px), error);
        }
        shots.push_back(shot);
        release_dry_place(rnd, sc);
    }
    for (std::size_t place = 0; place < kDryPlaces.size() && ok && !o.out_dir.empty(); ++place) {
        if (!o.cameras.empty() && std::none_of(eyes.begin(), eyes.end(), [&](const DryEye& eye) {
            return static_cast<std::size_t>(eye.place) == place && std::find(o.cameras.begin(), o.cameras.end(), eye.name) != o.cameras.end();
        })) continue;
        ecs::World w;
        const DryScene sc = build_dry_place(w, rnd, static_cast<DryPlace>(place), o.tier, true);
        for (const DryEye& eye : eyes) {
            if (static_cast<std::size_t>(eye.place) != place || (!o.cameras.empty() && std::find(o.cameras.begin(), o.cameras.end(), eye.name) == o.cameras.end())) continue;
            look_from(w, sc, eye);
            const std::string stem = platform::join(o.out_dir, "dry-" + eye.name + "-" + kTiers[static_cast<std::size_t>(o.tier)]);
            Shot shot{eye.name, stem + "-without.png", stem + ".png"};
            for (const bool on : {false, true}) {
                enable_volumes(w, sc, on);
                std::vector<std::uint8_t> px;
                ok = ok && capture_still(*dev, rnd, w, with_time(dry_settings(o.width, o.height, o.tier), o.seconds), px, error) && write_still(on ? shot.after : shot.before, o.width, o.height, std::move(px), error);
            }
            shots.push_back(shot);
        }
        release_dry_place(rnd, sc);
    }
    if (ok && o.timing_frames > 0) {
        bool quay = false;
        for (const auto& name : o.cameras) {
            if (name != "quay20" && name != "quay170") continue;
            quay = true;
            Stills run = o;
            run.boats = name == "quay20" ? 1u : 32u;
            run.volumes = {0, run.boats};
            ok = ok && measure(*dev, rnd, run, costs, error);
        }
        if (!quay) ok = measure(*dev, rnd, o, costs, error);
    }
    detach_renderer(rnd);
    if (const std::string gpu = r::gpu_error_text(*dev); !gpu.empty()) { error = gpu; return false; }
    return ok && error.empty();
}

// a renderer for one probe's place at High, and Low; without a GPU the CPU probes cover the volumes
bool probe_place(DryPlace place, const std::function<bool(ecs::World&, rn::Renderer&, const DryScene&, OceanTier, std::string&)>& check) {
    r::DeviceDesc dd;
    dd.name = "water-dry-probe";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return true;
    rn::Renderer rnd(*dev);
    std::string error;
    if (!rnd.init(error)) { core::emit(core::Severity::Error, "water", "renderer: " + error); return false; }
    attach_renderer(rnd);
    bool ok = true;
    for (const OceanTier tier : {OceanTier::High, OceanTier::Low}) {
        ecs::World w;
        const DryScene sc = build_dry_place(w, rnd, place, tier, false);
        ok = ok && check(w, rnd, sc, tier, error);
        release_dry_place(rnd, sc);
    }
    detach_renderer(rnd);
    if (!ok) { core::emit(core::Severity::Error, "water", std::string("the dry ") + kDryPlaces[static_cast<std::size_t>(place)] + ": " + error); return false; }
    if (const std::string gpu = r::gpu_error_text(*dev); !gpu.empty()) { core::emit(core::Severity::Error, "water", gpu); return false; }
    return true;
}
bool view_holds(ecs::World& w, rn::Renderer& rnd, const DryScene& sc, OceanTier tier, std::string_view camera, std::string& error) {
    for (const DryEye& eye : dry_eyes()) {
        if (eye.name != camera) continue;
        DryCheck c;
        if (!check_dry_view(w, rnd, sc, eye, dry_settings(320, 180, tier), c, error)) return false;
        if (c.wrong != 0 || c.gone < 200 || c.kept < 200) {
            error = "of " + std::to_string(c.kept + c.gone) + " pixels of sea " + std::to_string(c.wrong) + " are wrong, " + std::to_string(c.gone) + " left out";
            return false;
        }
        return true;
    }
    error = "no such camera";
    return false;
}

// a box whose walls end below the crests stays dry, and the sea around it keeps its bits
bool probe_dry_box() {
    return probe_place(DryPlace::Pit, [](ecs::World& w, rn::Renderer& rnd, const DryScene& sc, OceanTier tier, std::string& error) {
        DryGround g;
        if (!view_holds(w, rnd, sc, tier, "pit", error) || !check_dry_ground(w, rnd, sc, DryPlace::Pit, dry_settings(180, 180, tier), g, error)) return false;
        if (g.changed == 0 && g.dry > 1000 && g.sea > 1000) return true;
        error = std::to_string(g.changed) + " of " + std::to_string(g.dry) + " pixels of its ground show the sea";
        return false;
    });
}
// a closed room below the sea shows it through its window alone
bool probe_dry_room() {
    return probe_place(DryPlace::Hall, [](ecs::World& w, rn::Renderer& rnd, const DryScene& sc, OceanTier tier, std::string& error) {
        for (const DryEye& eye : dry_eyes()) {
            if (eye.name != "hall" && eye.name != "hall-window") continue;
            DryWindow v;
            if (!check_dry_window(w, rnd, sc, eye, dry_settings(320, 180, tier), v, error)) return false;
            if (v.inside != 0 || (eye.name == "hall-window" && v.through < 500)) {
                error = "the sea shows in " + std::to_string(v.inside) + " pixels of its walls and " + std::to_string(v.through) + " of its window";
                return false;
            }
        }
        return true;
    });
}
// ground below the sea stays dry by a mask made from its heights, the surf of the coast beside it stays off it
bool probe_dry_basin() {
    return probe_place(DryPlace::Basin, [](ecs::World& w, rn::Renderer& rnd, const DryScene& sc, OceanTier tier, std::string& error) {
        DryGround g;
        if (!view_holds(w, rnd, sc, tier, "basin", error) || !check_dry_ground(w, rnd, sc, DryPlace::Basin, dry_settings(200, 200, tier), g, error)) return false;
        if (g.changed == 0 && g.dry > 1000 && g.sea > 1000) return true;
        error = std::to_string(g.changed) + " of " + std::to_string(g.dry) + " pixels of its ground show the sea or its surf";
        return false;
    });
}
}  // namespace

int dry_command(std::span<const std::string_view> rest) {
    const auto option = [&](std::string_view name, std::string_view fallback) {
        for (std::size_t i = 0; i + 1 < rest.size(); ++i) if (rest[i] == name) return std::string(rest[i + 1]);
        return std::string(fallback);
    };
    const auto split = [](const std::string& v) {
        std::vector<std::string> out;
        for (std::size_t at = 0; at < v.size();) {
            const std::size_t end = v.find(',', at);
            out.push_back(v.substr(at, end == std::string::npos ? std::string::npos : end - at));
            at = end == std::string::npos ? v.size() : end + 1;
        }
        return out;
    };
    Stills o;
    const std::string t = option("--tier", "high");
    o.tier = t == "low" ? OceanTier::Low : t == "medium" ? OceanTier::Medium : OceanTier::High;
    o.out_dir = option("--out", "");
    o.width = static_cast<std::uint32_t>(std::clamp(std::atoi(option("--width", "1920").c_str()), 16, 8192));
    o.height = static_cast<std::uint32_t>(std::clamp(std::atoi(option("--height", "1080").c_str()), 16, 8192));
    o.timing_frames = static_cast<std::uint32_t>(std::clamp(std::atoi(option("--frames", "0").c_str()), 0, 10000));
    o.seconds = std::clamp(std::atof(option("--seconds", "120").c_str()), 0.0, 86400.0);
    o.cameras = split(option("--camera", ""));
    const std::vector<DryEye> eyes = dry_eyes();
    for (const std::string& c : o.cameras)
        if (c != "quay20" && c != "quay170" && std::none_of(eyes.begin(), eyes.end(), [&](const DryEye& e) { return e.name == c; })) { std::printf("--camera takes quay20, quay170, pit, pit-floor, pit-joint, caisson, caisson-wall, hall, hall-window, hall-tunnel, hall-outside, basin, basin-ridge, basin-floor\n"); return 2; }
    o.volumes.clear();
    for (const std::string& v : split(option("--volumes", "0,10,300"))) o.volumes.push_back(static_cast<std::uint32_t>(std::clamp(std::atoi(v.c_str()), 0, static_cast<int>(DryVolumes::kMaxVolumes))));
    if ((o.out_dir.empty() && o.timing_frames == 0) || o.volumes.empty() || o.volumes.size() > 8) { std::printf("usage: jage ocean dry [--out dir] [--tier low|medium|high] [--width w --height h] [--camera name,...] [--seconds s] [--frames n] [--volumes 0,10,300]\n"); return 2; }
    std::vector<Shot> shots;
    std::vector<Cost> costs;
    std::string error;
    if (!capture(o, shots, costs, error)) { std::printf("ocean dry: %s\n", error.c_str()); return 1; }
    Array a, k;
    for (const Shot& s : shots) a.push_back(Value(Object{{"camera", Value(s.camera)}, {"path", Value(s.after)}, {"path_without", Value(s.before)}}));
    for (const Cost& c : costs)
        k.push_back(Value(Object{{"volumes", Value(static_cast<std::int64_t>(c.volumes))}, {"in_view", Value(static_cast<std::int64_t>(c.in_view))}, {"frames", Value(static_cast<std::int64_t>(c.frames))}, {"cpu_ms", Value(c.cpu_ms)}, {"gpu_ms", Value(c.gpu_ms)},
                                 {"prepass_gpu_ms", Value(c.prepass_gpu_ms)}, {"water_gpu_ms", Value(c.water_gpu_ms)}, {"shading_gpu_ms", Value(c.shading_gpu_ms)}, {"wall_ms", Value(c.wall_ms)}, {"index_ms", Value(c.index_ms)}, {"sample_ns", Value(c.sample_ns)},
                                 {"bytes", Value(static_cast<std::int64_t>(c.bytes))}}));
    std::printf("%s\n", core::json::write(Value(Object{{"tier", Value(t)}, {"width", Value(static_cast<std::int64_t>(o.width))}, {"height", Value(static_cast<std::int64_t>(o.height))}, {"shots", Value(std::move(a))}, {"cost", Value(std::move(k))}})).c_str());
    return 0;
}
}  // namespace jage::water::detail

JAGE_TEST_SCENE_PROBE("water_dry_box", "water", &jage::water::detail::probe_dry_box);
JAGE_TEST_SCENE_PROBE("water_dry_room", "water", &jage::water::detail::probe_dry_room);
JAGE_TEST_SCENE_PROBE("water_dry_basin", "water", &jage::water::detail::probe_dry_basin);
