// The waterfalls' stills, their cost and probe (manual 37, "Waterfalls"): `jage ocean fall`, a river over a cliff into a lake, a river, a sea.
#include "fall_capture.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <utility>

#include "dry_capture.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/core/hash.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/spline/spline.hpp"
#include "jage/water/capture.hpp"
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
constexpr double kStillSeconds = 40;

double smooth(double a, double b, double x) { const double t = std::clamp((x - a) / (b - a), 0.0, 1.0); return t * t * (3 - 2 * t); }
double hills(double x, double z) { return std::sin(x * 0.21 + 1) * std::cos(z * 0.17) + 0.5 * std::sin(x * 0.47 + z * 0.39 + 2) + 0.25 * std::sin(x * 1.13 - z * 0.91); }
double plateau_at(const FallSetup& f, double x, double z) {
    const double beside = std::max(std::fabs(x) - 3.4, 0.0), rough = std::min(beside * 0.5, 1.0);
    double upper = static_cast<double>(f.height) - 1 + 1.7 * smooth(0, 3, beside) + rough * (0.5 * hills(x, z) + 0.03 * beside * beside);
    if (f.sky) {
        // the stills' bed: as shallow at the edge as the water that leaves it, between banks that stand in its sides
        const double bed = 0.3 + 0.9 * smooth(-2.2, -14, z), side = smooth(2.2, 3.1, std::fabs(x));
        upper = static_cast<double>(f.height) - bed * (1 - side) + 0.32 * side + rough * (0.35 * (hills(x, z) + 1.4) + 5 * smooth(2, 26, beside) + 1.5 * hills(0.35 * x, 0.35 * z) * smooth(4, 14, beside));
    }
    return upper;
}
// the ground: a plateau with the river's bed in it, a cliff at z 0 that is rough beside the water, the pool's bed and its banks
double ground_at(const FallSetup& f, double x, double z) {
    const double beside = std::max(std::fabs(x) - 3.4, 0.0), rough = std::min(beside * 0.5, 1.0), upper = plateau_at(f, x, z);
    double lower = 0;
    if (f.site == FallSite::River) lower = -1 + 1.7 * smooth(0, 3, beside) + 0.4 * rough * hills(x + 9, z);
    if (f.site == FallSite::Lake) lower = -4 + 6 * smooth(22, 30, std::hypot(x, 0.8 * (z - 14))) + 0.4 * hills(x + 9, z);
    if (f.site == FallSite::Sea) lower = -9 + 0.6 * hills(x + 9, z);
    // the stills' cliff is a face of its own, before the ground's
    if (f.sky) return upper + (lower - upper) * smooth(-5.6, -5.1, z);
    const double edge = rough * (1.2 * hills(1.7 * x, 5) + 0.08 * beside * beside);
    return upper + (lower - upper) * smooth(edge + 0.1, edge + 1.6, z);
}
double chance(std::int64_t a, std::int64_t b, std::uint64_t seed) { const std::int64_t own[2] = {a, b}; return static_cast<double>(core::xxh64(own, sizeof own, seed) >> 40) / 16777216.0; }
double grain(double x, double y, std::uint64_t seed, std::int64_t round = 0) {
    const double fx = std::floor(x), fy = std::floor(y), tx = smooth(0, 1, x - fx), ty = smooth(0, 1, y - fy);
    const auto at = [&](double i, double j) {
        std::int64_t a = static_cast<std::int64_t>(i), b = static_cast<std::int64_t>(j);
        if (round > 0) { a = ((a % round) + round) % round; b = ((b % round) + round) % round; }
        return chance(a, b, seed);
    };
    return (at(fx, fy) * (1 - tx) + at(fx + 1, fy) * tx) * (1 - ty) + (at(fx, fy + 1) * (1 - tx) + at(fx + 1, fy + 1) * tx) * ty;
}
double cloudy(double x, double y, std::uint64_t seed) { return 0.5 * grain(x, y, seed) + 0.27 * grain(2.1 * x, 2.1 * y, seed + 1) + 0.15 * grain(4.3 * x, 4.3 * y, seed + 2) + 0.08 * grain(8.9 * x, 8.9 * y, seed + 3); }
// rock's colours from the grain of a metre down to a centimetre, eight metres a side without a seam
std::uint64_t rock_picture(rn::Renderer& rnd, const char* name, schema::Color dark, schema::Color bright) {
    constexpr std::uint32_t kSide = 1024;
    const std::uint64_t id = rnd.create_texture(name, kSide, kSide);
    rn::RuntimeTexture* t = rnd.runtime_texture(id);
    if (t == nullptr) return 0;
    for (std::uint32_t y = 0; y < kSide; ++y)
        for (std::uint32_t x = 0; x < kSide; ++x) {
            double v = 0, weight = 0.34;
            for (std::int64_t cells = 6; cells < 700; cells *= 2) {
                const double per = static_cast<double>(cells) / kSide;
                v += weight * grain(x * per, y * per, 40 + static_cast<std::uint64_t>(cells), cells);
                weight *= 0.72;
            }
            const float m = static_cast<float>(smooth(0.28, 0.82, v));
            t->set_pixel(x, y, {dark.r + (bright.r - dark.r) * m, dark.g + (bright.g - dark.g) * m, dark.b + (bright.b - dark.b) * m, 1});
        }
    return rnd.apply_texture(id) ? id : 0;
}
double solid(const core::Vec3d& p, std::uint64_t seed) {
    const double fx = std::floor(p.x), fy = std::floor(p.y), fz = std::floor(p.z), tx = smooth(0, 1, p.x - fx), ty = smooth(0, 1, p.y - fy), tz = smooth(0, 1, p.z - fz);
    const auto row = [&](double y, double z) {
        const std::uint64_t own = seed + 0x9E3779B97F4A7C15ull * static_cast<std::uint64_t>(static_cast<std::int64_t>(z) + 100000);
        return chance(static_cast<std::int64_t>(fx), static_cast<std::int64_t>(y), own) * (1 - tx) + chance(static_cast<std::int64_t>(fx) + 1, static_cast<std::int64_t>(y), own) * tx;
    };
    return (row(fy, fz) * (1 - ty) + row(fy + 1, fz) * ty) * (1 - tz) + (row(fy, fz + 1) * (1 - ty) + row(fy + 1, fz + 1) * ty) * tz;
}
// where a place across the cliff lies in its picture: the ten metres beside the water take half of it
double cliff_u(double x, double aside) { const double a = std::fabs(x); return 0.5 + std::copysign(a < 10 ? 0.025 * a : 0.25 + 0.25 * (a - 10) / (aside - 10), x); }
double cliff_x(double u, double aside) { const double a = std::fabs(u - 0.5); return std::copysign(a < 0.25 ? a / 0.025 : 10 + (aside - 10) * (a - 0.25) / 0.25, u - 0.5); }
// The cliff's colours, cut out of a solid block of rock: nothing is drawn out where the face turns
std::uint64_t cliff_picture(rn::Renderer& rnd, const std::vector<Vec3>& p, std::uint32_t side, std::uint32_t rows, double step, double aside) {
    constexpr std::uint32_t kSide = 2048, kWide = 2 * kSide;
    const std::uint64_t id = rnd.create_texture("fall-cliff", kWide, kSide);
    rn::RuntimeTexture* t = rnd.runtime_texture(id);
    if (t == nullptr) return 0;
    for (std::uint32_t v = 0; v < kSide; ++v)
        for (std::uint32_t u = 0; u < kWide; ++u) {
            const double x = cliff_x((u + 0.5) / kWide, aside), i = std::clamp((x + aside) / step, 0.0, side - 1.001), j = (v + 0.5) / kSide * (rows - 1.001);
            const auto i0 = static_cast<std::size_t>(i), j0 = static_cast<std::size_t>(j);
            const double a = i - static_cast<double>(i0), b = j - static_cast<double>(j0);
            const auto of = [&](float Vec3::*c) {
                const auto get = [&](std::size_t q, std::size_t w) { return static_cast<double>(p[w * side + q].*c); };
                return (get(i0, j0) * (1 - a) + get(i0 + 1, j0) * a) * (1 - b) + (get(i0, j0 + 1) * (1 - a) + get(i0 + 1, j0 + 1) * a) * b;
            };
            const core::Vec3d at{x, of(&Vec3::y), of(&Vec3::z)};
            double m = 0, weight = 0.30, per = 0.55;
            for (std::uint64_t n = 0; n < 7; ++n) {
                m += weight * solid({at.x * per, 1.5 * at.y * per, at.z * per}, 60 + n);
                per *= 2.1;
                weight *= 0.76;
            }
            // seams of iron and lichen in it
            const double stain = smooth(0.55, 0.8, solid({at.x * 0.4, at.y * 0.9, at.z * 0.4}, 91)), g = smooth(0.30, 0.78, m);
            t->set_pixel(u, v, {static_cast<float>(0.17 + 0.36 * g + 0.05 * stain), static_cast<float>(0.165 + 0.345 * g), static_cast<float>(0.155 + 0.32 * g - 0.04 * stain), 1});
        }
    return rnd.apply_texture(id) ? id : 0;
}
void ground(rn::Renderer& rnd, ecs::World& w, const FallSetup& f, FallScene& sc) {
    constexpr std::uint32_t kSide = 241;
    constexpr double kStep = 0.5, kX = -60, kZ = -50;
    std::vector<Vec3> p, n;
    std::vector<std::uint32_t> idx;
    for (std::uint32_t j = 0; j < kSide; ++j)
        for (std::uint32_t i = 0; i < kSide; ++i) {
            const double x = kX + i * kStep, z = kZ + j * kStep, dx = ground_at(f, x + 0.25, z) - ground_at(f, x - 0.25, z), dz = ground_at(f, x, z + 0.25) - ground_at(f, x, z - 0.25);
            const double len = std::sqrt(dx * dx + dz * dz + 0.25);
            p.push_back({static_cast<float>(x), static_cast<float>(ground_at(f, x, z)), static_cast<float>(z)});
            n.push_back({static_cast<float>(-dx / len), static_cast<float>(0.5 / len), static_cast<float>(-dz / len)});
        }
    for (std::uint32_t j = 0; j + 1 < kSide; ++j)
        for (std::uint32_t i = 0; i + 1 < kSide; ++i) { const std::uint32_t a = j * kSide + i, c = a + kSide; idx.insert(idx.end(), {a, c, a + 1, a + 1, c, c + 1}); }
    sc.meshes.push_back(upload_faces(rnd, "fall-ground", p, n, idx));
    rn::RuntimeMaterial m(f.marked ? "Unlit" : "Lit");
    (void)m.set_color("_BaseColor", f.marked ? schema::Color{1, 0, 1, 1} : schema::Color{0.30f, 0.27f, 0.23f, 1});
    if (!f.marked) (void)m.set_float("_Smoothness", 0.15f);
    if (f.sky) {
        sc.textures.push_back(rock_picture(rnd, "fall-ground", {0.16f, 0.17f, 0.10f, 1}, {0.42f, 0.41f, 0.30f, 1}));
        (void)m.set_texture("_BaseMap", rn::Renderer::texture_reference(sc.textures.back()));
        (void)m.set_color("_BaseColor", schema::Color{1, 1, 1, 1});
    }
    sc.materials.push_back(rnd.create_material("fall-ground", m));
    const ecs::Entity e = w.create<scene::Transform, rn::MeshRenderer>();
    w.get<rn::MeshRenderer>(e)->mesh.id = rn::Renderer::submesh_id(sc.meshes.back(), 0);
    w.get<rn::MeshRenderer>(e)->material.id = sc.materials.back();
}
// The stills' cliff: beds of rock that stand out unevenly, cracked across, two ledges in the water's way.
double cliff_out(const FallSetup& f, double x, double down) {
    const double bent = down + 2.6 * (cloudy(x / 9, down / 14, 21) - 0.5), bed = bent / 2.1 + 0.8 * (grain(3.3, bent / 5, 22) - 0.5), layer = std::floor(bed), up = bed - layer;
    const auto n = static_cast<std::int64_t>(layer);
    const double stands = (0.25 + 0.75 * grain(x / 2.7, 0.5 + static_cast<double>(n) * 7, 23)) * smooth(0, 0.3, up) * smooth(1.02, 0.45, up);
    const double crack = smooth(0.14, 0.0, std::fabs(grain(x / 1.7 + 0.6 * cloudy(x, down, 24), down / 7 + static_cast<double>(n) * 3.1, 25) - 0.5));
    const double rough = 1.5 * (cloudy(x / 5, down / 6.5, 26) - 0.5) + 0.75 * stands - 0.16 * crack + 0.42 * (cloudy(x / 1.1, down / 0.8, 27) - 0.5) + 0.05 * (grain(x / 0.4, down / 0.36, 28) - 0.5);
    const double first = 1.5 * smooth(-3.4, -2.6, x) * smooth(0.6, -0.4, x) * smooth(8.2, 8.7, down) * smooth(11.5, 9.6, down);
    const double second = 2.0 * smooth(-0.2, 0.8, x) * smooth(3.6, 2.8, x) * smooth(15.0, 15.6, down) * smooth(19.5, 17.0, down);
    const double brow = smooth(1.2, 0.2, down), aside = std::max(std::fabs(x) - 6, 0.0);
    // the edge is a rounded lip of rock, a quarter of a metre; its notch has a cheek on either side for the water to touch
    const double turn = std::max(1 - down / 0.25, 0.0), lip = 0.25 * (std::sqrt(1 - turn * turn) - 1) + 0.10 * (grain(x / 0.9, 0.5, 29) - 0.5);
    const double cheek = 1.1 * smooth(2.95, 3.5, std::fabs(x)) * smooth(9, 4.5, std::fabs(x)) * smooth(9, 2, down);
    // a sheer one is worn back where the water falls before it
    const double worn = f.sheer ? 1.1 * smooth(4.2, 3.2, std::fabs(x)) * smooth(0.2, 1.5, down) : 0;
    return lip * brow + (-0.35 + 0.02 * down + rough - worn + (f.sheer ? 0 : first + second)) * (1 - brow) + cheek + 0.01 * aside * aside;
}
void cliff(rn::Renderer& rnd, ecs::World& w, const FallSetup& f, FallScene& sc) {
    constexpr double kStep = 0.125, kAside = 56;
    const double height = static_cast<double>(f.height);
    const auto side = core::saturate_cast<std::uint32_t>(2 * kAside / kStep) + 1, rows = core::saturate_cast<std::uint32_t>((height + 5) / kStep) + 8;
    std::vector<Vec3> p, n;
    std::vector<std::uint32_t> idx;
    const auto at = [&](std::uint32_t i, std::uint32_t j) {
        const double x = -kAside + i * kStep;
        // seven rows lead back over the top to where the ground goes on, in the notch as the river's bed
        if (j < 7) {
            const double z = cliff_out(f, x, 0) - (7.0 - j) / 7 * 6;
            return core::Vec3d{x, plateau_at(f, x, z) - (std::fabs(x) < 3.2 ? -0.015 : 0.02), z};
        }
        const double down = (j - 7) * kStep, top = plateau_at(f, x, 0);
        return core::Vec3d{x, std::min(top, height + 0.03 + 2.5 * smooth(3.2, 5, std::fabs(x))) - down * (1 + (top - height) / (height + 5)), cliff_out(f, x, down)};
    };
    for (std::uint32_t j = 0; j < rows; ++j)
        for (std::uint32_t i = 0; i < side; ++i) {
            const core::Vec3d c = at(i, j), l = at(i > 0 ? i - 1 : i, j), r = at(i + 1 < side ? i + 1 : i, j), u = at(i, j > 0 ? j - 1 : j), d = at(i, j + 1 < rows ? j + 1 : j);
            const double ax = r.x - l.x, ay = r.y - l.y, az = r.z - l.z, bx = u.x - d.x, by = u.y - d.y, bz = u.z - d.z;
            double nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
            const double len = std::max(std::sqrt(nx * nx + ny * ny + nz * nz), 1e-9);
            nx /= len; ny /= len; nz /= len;
            p.push_back({static_cast<float>(c.x), static_cast<float>(c.y), static_cast<float>(c.z)});
            n.push_back({static_cast<float>(nx), static_cast<float>(ny), static_cast<float>(nz)});
        }
    for (std::uint32_t j = 0; j + 1 < rows; ++j)
        for (std::uint32_t i = 0; i + 1 < side; ++i) { const std::uint32_t a = j * side + i, c = a + side; idx.insert(idx.end(), {a, c, a + 1, a + 1, c, c + 1}); }
    std::vector<schema::Vec2> uv(p.size());
    for (std::uint32_t j = 0; j < rows; ++j)
        for (std::uint32_t i = 0; i < side; ++i) uv[std::size_t{j} * side + i] = {static_cast<float>(cliff_u(-kAside + i * kStep, kAside)), static_cast<float>(j / (rows - 1.0))};
    sc.meshes.push_back(upload_faces(rnd, "fall-cliff", p, n, idx, uv));
    rn::RuntimeMaterial m("Lit");
    sc.textures.push_back(cliff_picture(rnd, p, side, rows, kStep, kAside));
    (void)m.set_texture("_BaseMap", rn::Renderer::texture_reference(sc.textures.back()));
    (void)m.set_float("_Smoothness", 0.05f);
    sc.materials.push_back(rnd.create_material("fall-cliff", m));
    constexpr std::uint64_t kCliff = 0xFA11C11Full;
    physics::bind_mesh(kCliff, p, idx);
    const ecs::Entity e = w.create<scene::Transform, rn::MeshRenderer, physics::Collider>();
    w.get<rn::MeshRenderer>(e)->mesh.id = rn::Renderer::submesh_id(sc.meshes.back(), 0);
    w.get<rn::MeshRenderer>(e)->material.id = sc.materials.back();
    w.get<physics::Collider>(e)->shape = physics::ShapeKind::Mesh;
    w.get<physics::Collider>(e)->mesh.id = kCliff;
}
// A person 1.8 m high on a stone beside the landing: what a fall's size is read from
void person(rn::Renderer& rnd, ecs::World& w, FallScene& sc, Vec3 at) {
    struct Ball { std::array<double, 3> middle, half; };
    const auto body = [&](const char* name, schema::Color color, std::initializer_list<Ball> balls) {
        constexpr std::uint32_t kRound = 24, kUp = 16;
        std::vector<Vec3> p, n;
        std::vector<std::uint32_t> idx;
        for (const Ball& b : balls) {
            const auto first = static_cast<std::uint32_t>(p.size());
            for (std::uint32_t j = 0; j <= kUp; ++j)
                for (std::uint32_t i = 0; i <= kRound; ++i) {
                    const double u = 2 * kPi * i / kRound, v = kPi * j / kUp, d[3] = {std::sin(v) * std::cos(u), std::cos(v), std::sin(v) * std::sin(u)};
                    p.push_back({static_cast<float>(b.middle[0] + b.half[0] * d[0]), static_cast<float>(b.middle[1] + b.half[1] * d[1]), static_cast<float>(b.middle[2] + b.half[2] * d[2])});
                    const double nx = d[0] / b.half[0], ny = d[1] / b.half[1], nz = d[2] / b.half[2], len = std::sqrt(nx * nx + ny * ny + nz * nz);
                    n.push_back({static_cast<float>(nx / len), static_cast<float>(ny / len), static_cast<float>(nz / len)});
                }
            for (std::uint32_t j = 0; j < kUp; ++j)
                for (std::uint32_t i = 0; i < kRound; ++i) { const std::uint32_t a = first + j * (kRound + 1) + i, c = a + kRound + 1; idx.insert(idx.end(), {a, a + 1, c, a + 1, c + 1, c}); }
        }
        sc.meshes.push_back(upload_faces(rnd, name, p, n, idx));
        rn::RuntimeMaterial m("Lit");
        (void)m.set_color("_BaseColor", color);
        (void)m.set_float("_Smoothness", 0.2f);
        sc.materials.push_back(rnd.create_material(name, m));
        const ecs::Entity e = w.create<scene::Transform, rn::MeshRenderer>();
        w.get<scene::Transform>(e)->position = at;
        w.get<rn::MeshRenderer>(e)->mesh.id = rn::Renderer::submesh_id(sc.meshes.back(), 0);
        w.get<rn::MeshRenderer>(e)->material.id = sc.materials.back();
    };
    body("fall-stone", {0.20f, 0.19f, 0.18f, 1}, {{{0, -0.86, 0}, {1.5, 0.90, 1.1}}, {{0.9, -0.85, 0.5}, {1.0, 0.70, 0.9}}});
    body("fall-person-trousers", {0.03f, 0.04f, 0.07f, 1}, {{{-0.10, 0.46, 0}, {0.085, 0.46, 0.10}}, {{0.10, 0.46, 0}, {0.085, 0.46, 0.10}}});
    body("fall-person-jacket", {0.72f, 0.12f, 0.03f, 1}, {{{0, 1.17, 0}, {0.21, 0.36, 0.14}}, {{-0.25, 1.13, 0}, {0.06, 0.34, 0.07}}, {{0.25, 1.13, 0}, {0.06, 0.34, 0.07}}});
    body("fall-person-head", {0.42f, 0.27f, 0.20f, 1}, {{{0, 1.665, 0}, {0.10, 0.135, 0.115}}});
}
void update_transforms(ecs::World& w) {
    scene::TransformSystem transforms;
    (void)transforms.update(w);
}
rn::RenderSettings at_time(rn::RenderSettings s, double seconds) { s.time_seconds = seconds; return s; }
}  // namespace

std::vector<FallEye> fall_eyes(float height) {
    const double h = static_cast<double>(height), far = std::max((0.62 * h + 0.9) / std::tan(20 * kPi / 180), 13.5), aside = 1 + 0.05 * h;
    return {{"size", {0.28 * far + aside, 0.12 * h + 1.6, far}, {aside, h < 5 ? 0.9 : 0.47 * h + 0.25, 1}, 40},
            {"front", {13, 0.3 * h, 1.5 * h}, {0, 0.45 * h, 1}, 55},
            {"lip", {5, h + 3.5, -8}, {0, h - 1, 3}, 60},
            {"foot", {7, 2.4, 14}, {0, 0.8, 3.5}, 55},
            {"near", {3.5, 1.9, 11}, {0, 0.32 * h, 1.5}, 68},
            {"below", {2, 1.8, 11}, {0, 0.75 * h, 1.5}, 75},
            {"side", {24, 0.6 * h, 9}, {0, 0.45 * h, 2}, 55},
            {"far", {50, 1.6 * h, 190}, {0, 0.3 * h, 0}, 30},
            {"spray", {0.5, 1.7, 7}, {0, 2.5, 0}, 60}};
}

FallScene build_fall_scene(ecs::World& w, rn::Renderer& rnd, const FallSetup& f) {
    link_water_components();
    link_fall_component();
    spline::link_spline_components();
    rn::link_renderer_components();
    FallScene sc;
    sc.river = w.create<scene::Transform, spline::Spline, spline::SplineSweep, Water, WaterFall>();
    spline::Spline& s = *w.get<spline::Spline>(sc.river);
    s.points.clear();
    for (const float z : {-48.0f, -24.0f, 0.0f}) s.points.push_back(Vec3{0, f.height, z});
    if (f.site == FallSite::River) for (const float z : {1.0f, 24.0f, 48.0f}) s.points.push_back(Vec3{0, 0, z});
    else s.points.push_back(Vec3{0, -2, 1});  // it ends under the pool
    spline::SplineSweep& sweep = *w.get<spline::SplineSweep>(sc.river);
    sweep.profile.clear();
    sweep.profile.push_back(schema::Vec2{-3, 0});
    sweep.profile.push_back(schema::Vec2{3, 0});
    Water& water = *w.get<Water>(sc.river);
    water.kind = WaterKind::River;
    water.flow_speed = f.sky ? 1.5f : 2.0f;
    if (f.sky) {
        // three tenths of a metre of water over the edge, as clear and dark as a mountain river
        water.depth = 1.2f;
        water.shallow_color = {0.030f, 0.075f, 0.062f, 1};
        water.deep_color = {0.006f, 0.022f, 0.024f, 1};
    }
    WaterFall& fall = *w.get<WaterFall>(sc.river);
    fall.strands.clear();
    for (std::size_t k = 0; k < s.points.size(); ++k) fall.strands.push_back(f.strands);
    for (std::uint32_t k = 1; k < f.count; ++k) {
        const ecs::Entity e = w.create<scene::Transform, spline::Spline, spline::SplineSweep, Water, WaterFall>();
        // on the plateau, which stands higher beside the first one's notch
        w.get<scene::Transform>(e)->position = {(k % 2 == 1 ? 9.0f : -9.0f) * static_cast<float>((k + 1) / 2), f.sky ? 2.6f : 0.0f, 0};
        *w.get<spline::Spline>(e) = *w.get<spline::Spline>(sc.river);
        *w.get<spline::SplineSweep>(e) = *w.get<spline::SplineSweep>(sc.river);
        *w.get<Water>(e) = *w.get<Water>(sc.river);
        *w.get<WaterFall>(e) = *w.get<WaterFall>(sc.river);
        sc.beside.push_back(e);
    }
    if (f.site == FallSite::Lake) {
        sc.body = w.create<scene::Transform, Water>();
        w.get<scene::Transform>(sc.body)->position = {0, -4, 14};
        w.get<Water>(sc.body)->size = {68, 8, 60};
        if (f.sky) {
            w.get<Water>(sc.body)->shallow_color = {0.030f, 0.075f, 0.062f, 1};
            w.get<Water>(sc.body)->deep_color = {0.006f, 0.022f, 0.024f, 1};
        }
    }
    if (f.site == FallSite::Sea) {
        sc.body = w.create<scene::Transform, Ocean>();
        w.get<Ocean>(sc.body)->weather = WeatherLink::Manual;
        w.get<Ocean>(sc.body)->preset = OceanPreset::Calm;
        w.get<Ocean>(sc.body)->tier = f.tier;
    }
    ground(rnd, w, f, sc);
    if (f.sky) {
        const double h = static_cast<double>(f.height);
        cliff(rnd, w, f, sc);
        person(rnd, w, sc, {static_cast<float>(4.2 + 0.09 * h), 0.30f, static_cast<float>(1.5 * std::sqrt(2 * h / 9.81) + 1.5)});
        rn::link_renderer_components();
        const ecs::Entity p = w.create<scene::Transform, rn::ReflectionProbe>();
        w.get<scene::Transform>(p)->position = {0, 4, 24};
        rn::ReflectionProbe& probe = *w.get<rn::ReflectionProbe>(p);
        probe.type = rn::ReflectionProbeType::Realtime;
        probe.refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
        probe.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
        probe.resolution = 256;
        probe.box_size = {120, 160, 130};
        probe.far_clip = 1000;
    }
    float hour = 15.5f, turned = 0;
    if (f.sky) {
        // the hour and the arc whose sun stands before the cliff at its left, or behind it
        ecs::World skies;
        weather::Sky& clock = *skies.get<weather::Sky>(skies.create<weather::Sky>());
        const float want[3] = {f.shade ? 0.25f : -0.50f, 0.64f, f.shade ? -0.73f : 0.58f};
        float best = -2;
        for (float h = 8; h < 17; h += 0.5f)
            for (float a = 0; a < 360; a += 15) {
                clock.time_of_day = h;
                clock.sun_azimuth = a;
                const Vec3 sun = weather::frame(skies, 0, 60, 0).sun;
                const float fit = sun.x * want[0] + sun.y * want[1] + sun.z * want[2];
                if (fit > best) { best = fit; hour = h; turned = a; }
            }
    }
    sc.camera = add_stage(w, f.tier, f.sky, hour, turned);
    if (f.sky) {
        // the display's curve of a game, or white water clips at one
        rn::link_post_components();
        rn::VolumeProfile look;
        look.name = "waterfall-still";
        look.settings.tonemapping.mode = {rn::TonemappingMode::Neutral, true};
        look.settings.bloom.intensity = {0.15f, true};
        look.settings.bloom.threshold = {1.0f, true};
        const std::uint64_t id = core::fnv1a64("waterfall-still");
        rnd.volumes().bind_profile(id, look);
        rn::Volume& volume = *w.get<rn::Volume>(w.create<scene::Transform, rn::Volume>());
        volume.global = true;
        volume.profile.id = id;
        w.get<rn::Camera>(sc.camera)->post_processing = true;
    }
    update_transforms(w);
    if (f.sky) physics::sync(w);
    return sc;
}
void release_fall_scene(rn::Renderer& rnd, const FallScene& sc) {
    for (const std::uint64_t m : sc.meshes) (void)rnd.destroy_mesh(m);
    for (const std::uint64_t m : sc.materials) (void)rnd.destroy_material(m);
    for (const std::uint64_t t : sc.textures) (void)rnd.destroy_texture(t);
}
void look_from(ecs::World& w, const FallScene& sc, const FallEye& eye) {
    scene::Transform& t = *w.get<scene::Transform>(sc.camera);
    t.position = {static_cast<float>(eye.at[0]), static_cast<float>(eye.at[1]), static_cast<float>(eye.at[2])};
    t.rotation = look_rotation(eye.look[0] - eye.at[0], eye.look[1] - eye.at[1], eye.look[2] - eye.at[2]);
    w.get<rn::Camera>(sc.camera)->fov = eye.fov;
}
rn::RenderSettings fall_settings(std::uint32_t width, std::uint32_t height, OceanTier tier) {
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

bool fall_pixel(const FallEye& eye, const rn::RenderSettings& s, const core::Vec3d& at, double& column, double& row) noexcept {
    double f[3] = {eye.look[0] - eye.at[0], eye.look[1] - eye.at[1], eye.look[2] - eye.at[2]};
    const double len = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]), flat = std::hypot(f[0], f[2]);
    const double right[2] = {-f[2] / flat, f[0] / flat};
    for (double& v : f) v /= len;
    const double up[3] = {-right[1] * f[1], right[1] * f[0] - right[0] * f[2], right[0] * f[1]};
    const double d[3] = {at.x - eye.at[0], at.y - eye.at[1], at.z - eye.at[2]};
    const double depth = d[0] * f[0] + d[1] * f[1] + d[2] * f[2];
    if (depth < 0.2) return false;
    const double ty = std::tan(static_cast<double>(eye.fov) * kPi / 360), tx = ty * s.width / s.height;
    column = (1 + (d[0] * right[0] + d[2] * right[1]) / (depth * tx)) * 0.5 * s.width - 0.5;
    row = (1 - (d[0] * up[0] + d[1] * up[1] + d[2] * up[2]) / (depth * ty)) * 0.5 * s.height - 0.5;
    return true;
}

bool check_fall_joins(ecs::World& w, rn::Renderer& rnd, const FallScene& sc, const FallEye& eye, const rn::RenderSettings& s, double across, FallJoin& out, std::string& error) {
    look_from(w, sc, eye);
    const std::shared_ptr<const RiverFalls> falls = falls_of(w, sc.river);
    if (falls == nullptr || falls->falls.empty()) { error = "the river has no fall"; return false; }
    const Fall& f = falls->falls[0];
    std::vector<std::uint8_t> with, bare;
    // wet rock and haze would colour the ground behind a gap and hide it
    const auto around = [&](float spray, float mist, float wet) {
        WaterFall& fall = *w.get<WaterFall>(sc.river);
        fall.spray = spray;
        fall.mist = mist;
        fall.wet = wet;
    };
    const WaterFall kept = *w.get<WaterFall>(sc.river);
    around(0, 0, 0);
    bool ok = settle_frames(w, rnd, s, with, error);
    const std::uint32_t drawn = render_stats(rnd).falls;
    around(kept.spray, kept.mist, kept.wet);
    w.set_enabled(sc.river, false);
    if (sc.body.valid()) w.set_enabled(sc.body, false);
    ok = ok && settle_frames(w, rnd, s, bare, error);
    w.set_enabled(sc.river, true);
    if (sc.body.valid()) w.set_enabled(sc.body, true);
    if (!ok || with.size() != bare.size()) return false;
    out = {};
    out.falls = drawn;
    std::vector<std::uint8_t> asked(std::size_t{s.width} * s.height);
    const auto covered = [&](std::uint32_t x, std::uint32_t y) {
        const std::size_t at = std::size_t{y} * s.width + x;
        int most = 0;
        for (std::size_t c = 0; c < 3; ++c) most = std::max(most, std::abs(static_cast<int>(with[at * 4 + c]) - static_cast<int>(bare[at * 4 + c])));
        return most > 2;
    };
    // beside the water's outline: water next to it, but on no two sides across from each other, as a gap would have it
    const auto beside_outline = [&](std::uint32_t x, std::uint32_t y) {
        if (x == 0 || y == 0 || x + 1 >= s.width || y + 1 >= s.height) return false;
        const std::pair<bool, bool> across_from[4] = {{covered(x - 1, y), covered(x + 1, y)}, {covered(x, y - 1), covered(x, y + 1)}, {covered(x - 1, y - 1), covered(x + 1, y + 1)}, {covered(x + 1, y - 1), covered(x - 1, y + 1)}};
        bool any = false;
        for (const auto& [a, b] : across_from) {
            if (a && b) return false;
            any = any || a || b;
        }
        return any;
    };
    // what the edge hides from an eye over the river, and the river from an eye below it, is left out
    const auto ahead = [&](const core::Vec3d& p) { return (p.x - eye.at[0]) * f.along.x + (p.z - eye.at[2]) * f.along.z; };
    const auto hidden = [&](const core::Vec3d& p) {
        const double to_edge = ahead(f.edge), to_point = ahead(p);
        return to_edge > 0 && to_point > to_edge && eye.at[1] + (p.y - eye.at[1]) * to_edge / to_point < f.edge.y + 0.01;
    };
    const auto look = [&](const core::Vec3d& p, const core::Vec3d& side, double half, const char* part, double way) {
        for (int k = -20; k <= 20; ++k) {
            const double u = across * half * k / 20;
            const core::Vec3d q{p.x + side.x * u, p.y + side.y * u, p.z + side.z * u};
            double column = 0, row = 0;
            if (hidden(q) || !fall_pixel(eye, s, q, column, row) || column < 0 || row < 0) continue;
            const auto x = core::saturate_cast<std::uint32_t>(column + 0.5), y = core::saturate_cast<std::uint32_t>(row + 0.5);
            if (x >= s.width || y >= s.height) continue;
            const std::size_t at = std::size_t{y} * s.width + x;
            if (asked[at] != 0) continue;
            asked[at] = 1;
            ++out.seen;
            if (covered(x, y)) continue;
            // the stones of the edge lift and lower the drawn crest, the path knows its middle alone
            if (beside_outline(x, y)) { ++out.outline; continue; }
            ++out.bare;
            if (out.where.empty()) out.where = std::string(part) + " " + std::to_string(way) + ", pixel " + std::to_string(x) + " " + std::to_string(y);
        }
    };
    const core::Vec3d level = f.across;
    if (eye.at[1] > f.edge.y + 0.5)
        for (double d = 3; d > 0; d -= 0.02) look({f.edge.x - f.along.x * d, f.edge.y, f.edge.z - f.along.z * d}, level, 0.5 * f.width, "metres before the edge", d);
    for (std::size_t k = 0; k + 1 < f.path.size(); ++k) {
        const FallStep &a = f.path[k], &b = f.path[k + 1];
        const double dx = b.position.x - a.position.x, dy = b.position.y - a.position.y, dz = b.position.z - a.position.z;
        const int steps = std::clamp(core::saturate_cast<int>(std::sqrt(dx * dx + dy * dy + dz * dz) / 0.03), 1, 200);
        for (int i = 0; i < steps; ++i) {
            const double t = static_cast<double>(i) / steps;
            look({a.position.x + dx * t, a.position.y + dy * t, a.position.z + dz * t}, a.across, 0.5 * (a.width + (b.width - a.width) * t), "seconds after the edge", a.seconds + (b.seconds - a.seconds) * t);
        }
    }
    for (double d = 0; d < 3; d += 0.02) look({f.landing.x + f.along.x * d, f.landing.y, f.landing.z + f.along.z * d}, level, 0.5 * f.width_foot, "metres past the landing", d);
    return true;
}

namespace {
struct Stills {
    std::string out_dir;
    OceanTier tier = OceanTier::High;
    std::uint32_t width = 1920, height = 1080, timing_frames = 0, count = 1;
    std::vector<std::string> cameras, sites;
    float drop = 20, strands = 0.5f;
    double seconds = kStillSeconds, clip = 0;
    bool shade = false, sheer = false;
    std::uint32_t parts = (1u << rn::kWaterFallParts) - 1;  // one bit per rn::WaterFallPart
};
struct Shot { std::string site, camera, path; };
struct Cost { std::string parts; std::uint32_t frames = 0, draws = 0; double cpu_ms = 0, gpu_ms = 0, water_gpu_ms = 0, shading_gpu_ms = 0; };

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    const auto at = v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2);
    std::nth_element(v.begin(), at, v.end());
    return *at;
}

// The falls' share: the same view with the plain ribbon, the sheet alone, then each part with it, in blocks by turns
bool measure(r::Device& dev, rn::Renderer& rnd, const Stills& o, std::vector<Cost>& costs, std::string& error) {
    struct Arm { const char* name; bool falls; float foam, spray, wet; std::vector<double> cpu, gpu, water, shading; std::uint32_t draws = 0; };
    std::vector<Arm> arms{{"ribbon", false, 0, 0, 0, {}, {}, {}, {}}, {"sheet", true, 0, 0, 0, {}, {}, {}, {}}, {"sheet and foam", true, 1, 0, 0, {}, {}, {}, {}},
                          {"sheet, spray and mist", true, 0, 1, 0, {}, {}, {}, {}}, {"sheet and wet rock", true, 0, 0, 1, {}, {}, {}, {}}, {"all", true, 1, 1, 1, {}, {}, {}, {}}};
    ecs::World w;
    const FallScene sc = build_fall_scene(w, rnd, {FallSite::Lake, o.tier, o.drop, o.strands, false, true, false, o.sheer, o.count});
    for (const FallEye& eye : fall_eyes(o.drop)) if (eye.name == (o.cameras.empty() ? std::string("front") : o.cameras.front())) look_from(w, sc, eye);
    update_transforms(w);
    const rn::RenderSettings s = fall_settings(o.width, o.height, o.tier);
    r::TextureDesc td;
    td.width = o.width;
    td.height = o.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "fall-capture-target";
    const r::TextureHandle target = dev.create_texture(td);
    rg::Graph graph(dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    // a block's first frames still time the block before
    constexpr std::uint32_t kBlock = 30, kSettle = 8;
    const auto count = static_cast<std::uint32_t>(arms.size());
    const std::uint32_t blocks = std::max(1u, o.timing_frames / (kBlock - kSettle));
    for (std::uint32_t n = 0; n < blocks * count * kBlock; ++n) {
        Arm& arm = arms[(n / kBlock) % count];
        const auto switch_parts = [&](ecs::Entity river) {
            WaterFall& f = *w.get<WaterFall>(river);
            f.falls = arm.falls;
            f.foam = arm.foam;
            f.spray = f.mist = arm.spray;
            f.wet = arm.wet;
        };
        switch_parts(sc.river);
        for (const ecs::Entity river : sc.beside) switch_parts(river);
        const std::int64_t t0 = platform::monotonic_ns();
        dev.begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "fall-capture-target");
        rnd.render(w, graph, id, at_time(s, o.seconds + n / 60.0));
        graph.export_resource(id, r::ResourceState::Common);
        if (!graph.compile()) { error = "render graph did not compile"; break; }
        graph.execute();
        dev.end_frame();
        const double cpu = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
        dev.wait_idle();
        std::uint64_t all = 0, water = 0, shading = 0;
        for (const rg::PassStats& p : graph.frame_data().passes) {
            all += p.gpu_ns;
            if (p.name.starts_with("water-")) water += p.gpu_ns;
            if (p.name == "forward-transparent") shading += p.gpu_ns;
        }
        if (n % kBlock < kSettle || all == 0) continue;
        arm.draws = render_stats(rnd).fall_draws;
        arm.cpu.push_back(cpu);
        arm.gpu.push_back(static_cast<double>(all) / 1e6);
        arm.water.push_back(static_cast<double>(water) / 1e6);
        arm.shading.push_back(static_cast<double>(shading) / 1e6);
    }
    dev.wait_idle();
    graph.release();
    dev.destroy(target);
    release_fall_scene(rnd, sc);
    for (const Arm& a : arms) costs.push_back({a.name, static_cast<std::uint32_t>(a.gpu.size()), a.draws, median(a.cpu), median(a.gpu), median(a.water), median(a.shading)});
    return error.empty();
}

bool capture(const Stills& o, std::vector<Shot>& shots, std::vector<Cost>& costs, std::string& error) {
    r::DeviceDesc dd;
    dd.name = "fall-capture";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { error = "a native graphics device is required"; return false; }
    rn::Renderer rnd(*dev);
    if (!rnd.init(error)) return false;
    attach_renderer(rnd);
    set_fall_parts(rnd, o.parts);
    bool ok = o.out_dir.empty() || platform::create_directories(o.out_dir);
    if (!ok) error = "cannot create " + o.out_dir;
    constexpr const char* kTiers[4] = {"auto", "low", "medium", "high"};
    const auto asked = [](const std::vector<std::string>& list, std::string_view name) { return list.empty() || std::find(list.begin(), list.end(), name) != list.end(); };
    for (std::size_t site = 0; site < kFallSites.size() && ok && !o.out_dir.empty(); ++site) {
        if (!asked(o.sites, kFallSites[site])) continue;
        ecs::World w;
        const FallScene sc = build_fall_scene(w, rnd, {static_cast<FallSite>(site), o.tier, o.drop, o.strands, false, true, o.shade, o.sheer, o.count});
        for (const FallEye& eye : fall_eyes(o.drop)) {
            if (!asked(o.cameras, eye.name)) continue;
            look_from(w, sc, eye);
            Shot shot{kFallSites[site], eye.name, platform::join(o.out_dir, std::string("fall-") + kFallSites[site] + "-" + eye.name + "-" + kTiers[static_cast<std::size_t>(o.tier)] + (o.shade ? "-shade" : "") + ".png")};
            std::vector<std::uint8_t> px;
            rn::RenderSettings view = fall_settings(o.width, o.height, o.tier);
            view.post = true;
            // the rock's face and the spray's pictures arrive in later frames
            for (std::uint32_t n = 0, drawn = 0; ok && n < 900 && drawn < 40; ++n) {
                ok = rnd.render_to_image(w, at_time(view, o.seconds), px, error);
                if (render_stats(rnd).fall_draws > 3) ++drawn;
            }
            ok = ok && capture_still(*dev, rnd, w, at_time(view, o.seconds), px, error) && write_still(shot.path, o.width, o.height, std::move(px), error);
            shots.push_back(shot);
            // a clip goes on from the still, thirty pictures a second
            const std::string stem = shot.path.substr(0, shot.path.size() - 4);
            for (std::uint32_t n = 1; ok && n <= core::saturate_cast<std::uint32_t>(o.clip * 30); ++n) {
                char number[16];
                std::snprintf(number, sizeof number, "-%04u.png", n);
                shot.path = stem + number;
                ok = rnd.render_to_image(w, at_time(view, o.seconds + n / 30.0), px, error) && write_still(shot.path, o.width, o.height, std::move(px), error);
                px.clear();
                if (ok) shots.push_back(shot);
            }
        }
        release_fall_scene(rnd, sc);
    }
    if (ok && o.timing_frames > 0) ok = measure(*dev, rnd, o, costs, error);
    detach_renderer(rnd);
    if (const std::string gpu = r::gpu_error_text(*dev); !gpu.empty()) { error = gpu; return false; }
    return ok && error.empty();
}

// a river over a cliff falls into each kind of pool without a gap, at the high and the low tier
bool probe_waterfall() {
    r::DeviceDesc dd;
    dd.name = "waterfall-probe";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return true;
    rn::Renderer rnd(*dev);
    std::string error;
    if (!rnd.init(error)) { core::emit(core::Severity::Error, "water", "renderer: " + error); return false; }
    attach_renderer(rnd);
    bool ok = true;
    for (const OceanTier tier : {OceanTier::High, OceanTier::Low})
        for (std::size_t site = 0; site < kFallSites.size() && ok; ++site) {
            ecs::World w;
            const FallScene sc = build_fall_scene(w, rnd, {static_cast<FallSite>(site), tier, 12, 0, true, false});
            FallJoin join;
            ok = check_fall_joins(w, rnd, sc, fall_eyes(12).front(), fall_settings(320, 180, tier), 0.8, join, error);
            if (ok && (join.seen < 400 || join.bare != 0 || join.falls != 1)) {
                ok = false;
                error = std::to_string(join.falls) + " falls drawn, " + std::to_string(join.bare) + " of " + std::to_string(join.seen) + " pixels show the ground: " + join.where;
            }
            if (!ok) error = std::string("the fall into the ") + kFallSites[site] + ": " + error;
            release_fall_scene(rnd, sc);
        }
    detach_renderer(rnd);
    if (ok) error = r::gpu_error_text(*dev);
    if (!error.empty()) { core::emit(core::Severity::Error, "water", error); return false; }
    return true;
}
}  // namespace

int fall_command(std::span<const std::string_view> rest) {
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
    o.count = static_cast<std::uint32_t>(std::clamp(std::atoi(option("--count", "1").c_str()), 1, 8));
    o.seconds = std::clamp(std::atof(option("--seconds", "40").c_str()), 0.0, 86400.0);
    o.clip = std::clamp(std::atof(option("--clip", "0").c_str()), 0.0, 60.0);
    o.shade = std::find(rest.begin(), rest.end(), "--shade") != rest.end();
    o.sheer = std::find(rest.begin(), rest.end(), "--sheer") != rest.end();
    o.drop = static_cast<float>(std::clamp(std::atof(option("--drop", "20").c_str()), 2.0, 200.0));
    o.strands = static_cast<float>(std::clamp(std::atof(option("--strands", "0.5").c_str()), 0.0, 1.0));
    o.cameras = split(option("--camera", ""));
    if (const std::vector<std::string> parts = split(option("--parts", "")); !parts.empty()) {
        constexpr std::string_view kParts[rn::kWaterFallParts] = {"sheet", "pool", "spray", "wet"};
        o.parts = 0;
        for (const std::string& p : parts) {
            const auto at = std::find(std::begin(kParts), std::end(kParts), std::string_view(p));
            if (at == std::end(kParts)) { std::printf("--parts takes sheet, pool, spray and wet, not %s\n", p.c_str()); return 2; }
            o.parts |= 1u << static_cast<std::uint32_t>(at - std::begin(kParts));
        }
    }
    o.sites = split(option("--site", ""));
    const std::vector<FallEye> eyes = fall_eyes(o.drop);
    for (const std::string& c : o.cameras)
        if (std::none_of(eyes.begin(), eyes.end(), [&](const FallEye& e) { return e.name == c; })) { std::printf("--camera takes size, front, near, lip, foot, below, side, far and spray, not %s\n", c.c_str()); return 2; }
    for (const std::string& s : o.sites)
        if (std::find(kFallSites.begin(), kFallSites.end(), std::string_view(s)) == kFallSites.end()) { std::printf("--site takes lake, river and sea, not %s\n", s.c_str()); return 2; }
    if (o.out_dir.empty() && o.timing_frames == 0) {
        std::printf("usage: jage ocean fall [--out dir] [--site lake,river,sea] [--camera names] [--parts sheet,pool,spray,wet] [--tier low|medium|high] [--width w --height h] [--drop metres] [--strands 0 to 1] [--seconds s] [--clip seconds] [--shade] [--sheer] [--count 1 to 8] [--frames n]\n");
        return 2;
    }
    std::vector<Shot> shots;
    std::vector<Cost> costs;
    std::string error;
    if (!capture(o, shots, costs, error)) { std::printf("ocean fall: %s\n", error.c_str()); return 1; }
    Array a, k;
    for (const Shot& s : shots) a.push_back(Value(Object{{"site", Value(s.site)}, {"camera", Value(s.camera)}, {"path", Value(s.path)}}));
    for (const Cost& c : costs)
        k.push_back(Value(Object{{"parts", Value(c.parts)}, {"frames", Value(static_cast<std::int64_t>(c.frames))}, {"fall_draws", Value(static_cast<std::int64_t>(c.draws))}, {"cpu_ms", Value(c.cpu_ms)},
                                 {"gpu_ms", Value(c.gpu_ms)}, {"water_gpu_ms", Value(c.water_gpu_ms)}, {"shading_gpu_ms", Value(c.shading_gpu_ms)}}));
    std::printf("%s\n", core::json::write(Value(Object{{"tier", Value(t)}, {"width", Value(static_cast<std::int64_t>(o.width))}, {"height", Value(static_cast<std::int64_t>(o.height))}, {"drop", Value(static_cast<double>(o.drop))}, {"count", Value(static_cast<std::int64_t>(o.count))},
                                                       {"shots", Value(std::move(a))}, {"costs", Value(std::move(k))}})).c_str());
    return 0;
}
}  // namespace jage::water::detail

JAGE_TEST_SCENE_PROBE("waterfall", "water", &jage::water::detail::probe_waterfall);
