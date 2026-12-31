#include "jage/renderer/scene_clipmap_scene.hpp"
// source: duff2017, sci-splitmix, own, manual 15 "GI scenes and the reference"

// The GI scenes and their CPU reference (manual 15, "GI scenes and the reference").
#include "jage/renderer/gi_scene.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>

#include "jage/assets/mesh.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/detmath.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/weather/weather.hpp"

namespace jage::renderer {
namespace {

using D3 = std::array<double, 3>;
constexpr double kPi = 3.14159265358979323846;
constexpr double kEps = 1e-5;

D3 add(const D3& a, const D3& b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
D3 sub(const D3& a, const D3& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
D3 mul(const D3& a, double s) { return {a[0] * s, a[1] * s, a[2] * s}; }
D3 mul(const D3& a, const D3& b) { return {a[0] * b[0], a[1] * b[1], a[2] * b[2]}; }
double dot3(const D3& a, const D3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// A box from its centre and size, the builders' unit.
GiBox box_at(const D3& c, const D3& s, const D3& albedo, const D3& emission = {}) {
    GiBox b;
    for (std::size_t k = 0; k < 3; ++k) { b.lo[k] = c[k] - s[k] / 2; b.hi[k] = c[k] + s[k] / 2; }
    b.albedo = albedo;
    b.emission = emission;
    return b;
}
void ground(GiSceneDesc& d, const D3& albedo, double half = 60) { d.boxes.push_back(box_at({0, -0.1, 0}, {2 * half, 0.2, 2 * half}, albedo)); }
// the ground around a footprint [x0, x1] x [z0, z1] that a room's own floor covers, so no two surfaces share y = 0
void ground_around(GiSceneDesc& d, const D3& albedo, double x0, double x1, double z0, double z1, double half = 60) {
    const auto slab = [&](double a0, double a1, double b0, double b1) { d.boxes.push_back(box_at({(a0 + a1) / 2, -0.1, (b0 + b1) / 2}, {a1 - a0, 0.2, b1 - b0}, albedo)); };
    slab(-half, x0, -half, half);
    slab(x1, half, -half, half);
    slab(x0, x1, -half, z0);
    slab(x0, x1, z1, half);
}
// a room of inner size w x h x dp on y = 0 at `c`, walls `t` thick; walls[0..3] are -x, +x, -z, +z; a floor box when `floor`
void room(GiSceneDesc& d, const D3& c, double w, double h, double dp, double t, const std::array<D3, 4>& walls, const D3& roof, bool floor, bool roof_on = true) {
    const double ow = w + 2 * t, od = dp + 2 * t;
    if (roof_on) d.boxes.push_back(box_at({c[0], c[1] + h + t / 2, c[2]}, {ow, t, od}, roof));
    if (floor) d.boxes.push_back(box_at({c[0], c[1] - t / 2, c[2]}, {ow, t, od}, roof));
    d.boxes.push_back(box_at({c[0] - w / 2 - t / 2, c[1] + h / 2, c[2]}, {t, h, od}, walls[0]));
    d.boxes.push_back(box_at({c[0] + w / 2 + t / 2, c[1] + h / 2, c[2]}, {t, h, od}, walls[1]));
    d.boxes.push_back(box_at({c[0], c[1] + h / 2, c[2] - dp / 2 - t / 2}, {w, h, t}, walls[2]));
    d.boxes.push_back(box_at({c[0], c[1] + h / 2, c[2] + dp / 2 + t / 2}, {w, h, t}, walls[3]));
}
// a roof of a w x dp room with a square opening of side `o` at (ox, oz) relative to the room's centre
void roof_with_opening(GiSceneDesc& d, const D3& c, double w, double dp, double t, double y, double ox, double oz, double o, const D3& albedo) {
    const double ow = w + 2 * t, od = dp + 2 * t, x0 = c[0] - ow / 2, x1 = c[0] + ow / 2, z0 = c[2] - od / 2, z1 = c[2] + od / 2;
    const double hx0 = c[0] + ox - o / 2, hx1 = c[0] + ox + o / 2, hz0 = c[2] + oz - o / 2, hz1 = c[2] + oz + o / 2;
    const auto slab = [&](double a0, double a1, double b0, double b1) { if (a1 > a0 && b1 > b0) d.boxes.push_back(box_at({(a0 + a1) / 2, y + t / 2, (b0 + b1) / 2}, {a1 - a0, t, b1 - b0}, albedo)); };
    slab(x0, hx0, z0, z1);
    slab(hx1, x1, z0, z1);
    slab(hx0, hx1, z0, hz0);
    slab(hx0, hx1, hz1, z1);
}
void point(GiSceneDesc& d, const char* name, const D3& p, const D3& n) { d.points.push_back({name, p, n}); }

const D3 kWhite{0.8, 0.8, 0.8}, kHalf{0.5, 0.5, 0.5}, kRed{0.8, 0.1, 0.1}, kGreen{0.1, 0.8, 0.1}, kBlue{0.1, 0.1, 0.8}, kGrey{0.3, 0.3, 0.3};
const D3 kGreySky{0.5, 0.5, 0.5};

void bleed(GiSceneDesc& d) {
    ground(d, kWhite, 20);
    d.boxes.push_back(box_at({0, 1.5, -0.125}, {4, 3, 0.25}, kRed));
    d.sun = true; d.sun_pitch = -45; d.sun_yaw = 0;
    d.sky = kGreySky;
    point(d, "floor 0.5 m from the wall", {0, 0, 0.5}, {0, 1, 0});
    point(d, "floor 12.5 cm from the corner", {0, 0, 0.125}, {0, 1, 0});
    point(d, "open floor", {0, 0, 8}, {0, 1, 0});
    d.eye = {3.5f, 1.6f, 4}; d.pitch = -12; d.yaw = 35; d.ev100 = 15;
}

constexpr double cliff_height(double z) { return z < 0 ? 3.0 : 0.0; }

class JageCliff final : public ClipmapProvider {
public:
    void bounds(double lo[3], double hi[3]) const noexcept override {
        lo[0] = lo[2] = -64; hi[0] = hi[2] = 64;
        lo[1] = -4; hi[1] = cliff_height(-1);
    }
    void take_changes(std::vector<ClipmapBox>&) override {}
    void voxelise(std::uint32_t level, const ClipmapInt3& brick, ClipmapBrick& rows, std::span<ClipmapCellSum> sums) const override {
        const double v = scene_clipmap_voxel_size(level);
        for (int z = 0; z < 16; ++z) {
            const double wz = (brick.z * 16 + z + 0.5) * v;
            if (std::abs(wz) >= 64) continue;
            const int top = static_cast<int>(cliff_height(wz) / v);
            const int bottom = static_cast<int>(cliff_height(wz + v) / v);
            for (int y = 0; y < 16; ++y) {
                const int wy = brick.y * 16 + y;
                if (wy < bottom - 4 || wy >= top) continue;
                for (int x = 0; x < 16; ++x) {
                    if (std::abs((brick.x * 16 + x + 0.5) * v) >= 64) continue;
                    rows.rows[static_cast<std::size_t>(y + z * 16)] |= 1u << static_cast<unsigned>(x);
                    if (wy < bottom - 1) continue;
                    auto& sum = sums[static_cast<std::size_t>(x / 2 + (y / 2 + z / 2 * 8) * 8)];
                    ++sum.n;
                    sum.r += 204;
                    sum.g += top ? 26u : 204u;
                    sum.b += top ? 26u : 204u;
                    if (wy >= bottom) sum.nz += 1024;
                    else sum.ny += 1024;
                }
            }
        }
    }
};

GiSceneDesc describe(GiSceneKind kind) {
    GiSceneDesc d;
    d.kind = kind;
    const std::array<D3, 4> half{kHalf, kHalf, kHalf, kHalf};
    switch (kind) {
        case GiSceneKind::Bleed: bleed(d); break;
        case GiSceneKind::Cliff:
            for (const double z : {-32.0, 32.0}) {
                const double h = cliff_height(z);
                d.boxes.push_back(box_at({0, (h - 0.5) / 2, z}, {128, h + 0.5, 64}, h > 0 ? kRed : kWhite));
            }
            room(d, {0, -3, 3}, 4, 2.5, 4, 0.25, half, kHalf, true, false);
            d.sun = true; d.sun_pitch = -45; d.sun_yaw = 0;
            d.sky = kGreySky;
            point(d, "plain 1 m from the cliff", {0, 0, 1}, {0, 1, 0});
            point(d, "cave", {0, -3, 2}, {0, 1, 0});
            d.eye = {0, 1.5f, 1}; d.pitch = -90; d.yaw = 0; d.ev100 = 15;
            break;
        case GiSceneKind::Fog:
        case GiSceneKind::FogOff:
            bleed(d);
            d.fog = kind == GiSceneKind::Fog;
            d.eye = {0, 1.6f, 100}; d.pitch = -1; d.yaw = 0;
            break;
        case GiSceneKind::TwoWalls:
            // facing red and blue walls 2 m apart, 2 m high, 6 m long on a white floor; one point light on their mid-plane lights both
            ground(d, kWhite, 20);
            d.boxes.push_back(box_at({-1.125, 1, 0}, {0.25, 2, 6}, kRed));
            d.boxes.push_back(box_at({1.125, 1, 0}, {0.25, 2, 6}, kBlue));
            d.lights.push_back({{0, 1, 0}, 4, 800, {1, 1, 1}});
            point(d, "strip 0.5 m from the red wall, z -1", {-0.5, 0, -1}, {0, 1, 0});
            point(d, "strip 0.5 m from the red wall, z -0.5", {-0.5, 0, -0.5}, {0, 1, 0});
            point(d, "strip 0.5 m from the red wall, z 0", {-0.5, 0, 0}, {0, 1, 0});
            point(d, "strip 0.5 m from the red wall, z 0.5", {-0.5, 0, 0.5}, {0, 1, 0});
            point(d, "strip 0.5 m from the red wall, z 1", {-0.5, 0, 1}, {0, 1, 0});
            d.eye = {0, 1.2f, 4.5f}; d.pitch = -10; d.yaw = 0; d.ev100 = 6;
            break;
        case GiSceneKind::Box:
        case GiSceneKind::BoxWhite: {
            const bool white = kind == GiSceneKind::BoxWhite;
            const D3 a = white ? D3{1, 1, 1} : kHalf;
            ground_around(d, kGrey, -2.25, 2.25, -2.25, 2.25);
            room(d, {0, 0, 0}, 4, 3, 4, 0.25, {white ? a : kRed, white ? a : kGreen, a, a}, a, true, false);
            roof_with_opening(d, {0, 0, 0}, 4, 4, 0.25, 3, 0, 0, 1, a);
            d.sun = true; d.sun_pitch = -80; d.sun_yaw = 0;
            d.sky = kGreySky;
            point(d, "floor centre", {0, 0, 0}, {0, 1, 0});
            point(d, "floor by the red wall", {-1.5, 0, 0.5}, {0, 1, 0});
            point(d, "red wall", {-2, 1.5, 0.5}, {1, 0, 0});
            point(d, "ceiling", {1, 3, 1}, {0, -1, 0});
            d.eye = {1.6f, 1.6f, 1.6f}; d.pitch = -10; d.yaw = 45; d.ev100 = 10;
            break;
        }
        case GiSceneKind::Furnace: {
            const D3 e{1, 1, 1};
            const double w = 4, h = 3, dp = 4, t = 0.25;
            d.boxes.push_back(box_at({0, h + t / 2, 0}, {w + 2 * t, t, dp + 2 * t}, kHalf, e));
            d.boxes.push_back(box_at({0, -t / 2, 0}, {w + 2 * t, t, dp + 2 * t}, kHalf, e));
            d.boxes.push_back(box_at({-w / 2 - t / 2, h / 2, 0}, {t, h, dp + 2 * t}, kHalf, e));
            d.boxes.push_back(box_at({w / 2 + t / 2, h / 2, 0}, {t, h, dp + 2 * t}, kHalf, e));
            d.boxes.push_back(box_at({0, h / 2, -dp / 2 - t / 2}, {w, h, t}, kHalf, e));
            d.boxes.push_back(box_at({0, h / 2, dp / 2 + t / 2}, {w, h, t}, kHalf, e));
            point(d, "floor centre", {0, 0, 0}, {0, 1, 0});
            point(d, "wall", {-2, 1.5, 0.5}, {1, 0, 0});
            point(d, "ceiling corner", {1.5, 3, 1.5}, {0, -1, 0});
            d.eye = {1.5f, 1.6f, 1.5f}; d.pitch = -10; d.yaw = 45; d.ev100 = 17;
            break;
        }
        case GiSceneKind::Emissive:
            room(d, {0, 0, 0}, 4, 3, 4, 0.25, half, kHalf, true);
            d.boxes.push_back(box_at({0, 1.5, -2 + 0.025}, {1, 1, 0.05}, kHalf, {10, 10, 10}));
            {
                d.boxes.push_back(box_at({1, 0.15, 1}, {0.3, 0.3, 0.3}, kHalf, {10, 10, 10}));
            }
            point(d, "floor 1 m from the panel", {0, 0, -1}, {0, 1, 0});
            point(d, "far floor", {0, 0, 1.5}, {0, 1, 0});
            d.eye = {1.5f, 1.6f, 1.5f}; d.pitch = -12; d.yaw = 35; d.ev100 = 11;
            break;
        case GiSceneKind::Lamp:
            ground_around(d, kGrey, -2.25, 2.25, -2.25, 2.25);
            room(d, {0, 0, 0}, 4, 3, 4, 0.25, half, kHalf, true);
            d.lights.push_back({{0, 2.5, 0}, 6, 800, {1, 1, 1}});
            d.sun = true; d.sun_pitch = -50; d.sun_yaw = 30;
            d.sky = kGreySky;
            d.movers = 64;
            point(d, "floor centre", {0, 0, 0}, {0, 1, 0});
            point(d, "floor corner", {1.6, 0, 1.6}, {0, 1, 0});
            point(d, "wall", {-2, 1.5, 0}, {1, 0, 0});
            d.eye = {1.6f, 1.6f, 1.6f}; d.pitch = -10; d.yaw = 45; d.ev100 = 7;
            break;
        case GiSceneKind::Door: {
            ground_around(d, kGrey, -2.25, 2.25, -2.25, 2.25);
            const double t = 0.25;
            room(d, {0, 0, 0}, 4, 3, 4, t, {kHalf, kHalf, kHalf, kHalf}, kHalf, true);
            // the +z wall with a door opening of 1 x 2 m: the room's own +z wall replaced by three boxes
            d.boxes.pop_back();
            d.boxes.push_back(box_at({-1.25, 1.5, 2 + t / 2}, {1.5, 3, t}, kHalf));
            d.boxes.push_back(box_at({1.25, 1.5, 2 + t / 2}, {1.5, 3, t}, kHalf));
            d.boxes.push_back(box_at({0, 2.5, 2 + t / 2}, {1, 1, t}, kHalf));
            GiBox door = box_at({0, 1, 2 + t / 2}, {1, 2, 0.05}, kHalf);
            door.dynamic = true;
            d.boxes.push_back(door);
            d.sun = true; d.sun_pitch = -30; d.sun_yaw = 0;
            d.sky = kGreySky;
            d.movers = 64;
            point(d, "floor behind the door", {0, 0, 1}, {0, 1, 0});
            point(d, "floor centre", {0, 0, 0}, {0, 1, 0});
            point(d, "back wall", {0, 1.5, -2}, {0, 0, 1});
            d.eye = {-1.5f, 1.6f, -1.5f}; d.pitch = -10; d.yaw = 225; d.ev100 = 10;
            break;
        }
        case GiSceneKind::Doorway:
        case GiSceneKind::DoorwayDark: {
            const D3 divider = kind == GiSceneKind::DoorwayDark ? D3{0, 0, 0} : kHalf;
            const double t = 0.125;
            ground_around(d, kGrey, -4.25, 4.25 + t, -2.25, 2.25);
            d.boxes.push_back(box_at({t / 2, -0.125, 0}, {8.5 + t, 0.25, 4.5}, kHalf));
            // the lit room x in [-4, 0], the dark room x in [t, 4 + t], the dividing wall x in [0, t] with a 1 x 2 m door
            const double h = 3, x0 = -4.25, x1 = 4.25 + t;
            d.boxes.push_back(box_at({(x0 - 4) / 2, h / 2, 0}, {0.25, h, 4.5}, kHalf));
            d.boxes.push_back(box_at({(4 + t + x1) / 2, h / 2, 0}, {0.25, h, 4.5}, kHalf));
            for (const double zc : {-2.125, 2.125}) d.boxes.push_back(box_at({(-4 + 4 + t) / 2, h / 2, zc}, {8 + t, h, 0.25}, kHalf));
            d.boxes.push_back(box_at({t / 2, 1.5, -1.25}, {t, 3, 1.5}, divider));
            d.boxes.push_back(box_at({t / 2, 1.5, 1.25}, {t, 3, 1.5}, divider));
            d.boxes.push_back(box_at({t / 2, 2.5, 0}, {t, 1, 1}, divider));
            d.boxes.push_back(box_at({(t + x1) / 2, h + 0.125, 0}, {x1 - t, 0.25, 4.5}, kHalf));
            roof_with_opening(d, {(x0 + t) / 2, 0, 0}, t - x0 - 0.25, 4.25, 0.125, h, -1 - (x0 + t) / 2 - 2, 0, 1.2, kHalf);
            d.sun = true; d.sun_pitch = -85; d.sun_yaw = 90;
            d.sky = kGreySky;
            point(d, "dark floor beside the door, -z", {0.4, 0, -1.2}, {0, 1, 0});
            point(d, "dark floor beside the door, +z", {0.4, 0, 1.2}, {0, 1, 0});
            point(d, "dark floor far", {3.5, 0, 0}, {0, 1, 0});
            point(d, "lit floor", {-2, 0, 0}, {0, 1, 0});
            d.eye = {static_cast<float>(t / 2), 1.6f, 0}; d.pitch = -10; d.yaw = 90; d.ev100 = 12;
            break;
        }
        case GiSceneKind::ThinWalls:
        case GiSceneKind::ThinWallsPanel: {
            ground(d, kGrey);
            const double thickness[4] = {0.02, 0.06, 0.125, 0.25};
            const char* names[4] = {"inside 2 cm walls", "inside 6 cm walls", "inside 12.5 cm walls", "inside 25 cm walls"};
            for (int i = 0; i < 4; ++i) {
                const double x = -7.5 + 5.0 * i, t = thickness[i];
                room(d, {x, 0, 0}, 4, 3, 4, t, half, kHalf, false);
                point(d, names[i], {x, 0, 0}, {0, 1, 0});
                if (kind == GiSceneKind::ThinWallsPanel && i >= 2) {
                    d.boxes.push_back(box_at({x, 1.5, 2 + t + 0.025}, {1, 1, 0.05}, kHalf, {10, 10, 10}));
                    point(d, i == 2 ? "near floor 1 m from the 12.5 cm panel" : "near floor 1 m from the 25 cm panel", {x, 0, 2 + t + 1}, {0, 1, 0});
                }
            }
            point(d, "outside ground", {0, 0, 8}, {0, 1, 0});
            d.sun = true; d.sun_pitch = -50; d.sun_yaw = 20;
            d.sky = kGreySky;
            d.eye = {0, 4, 12}; d.pitch = -16; d.yaw = 0; d.ev100 = 15;
            break;
        }
    }
    return d;
}

// the direction towards the sun: the light's forward, -z rotated as the extraction rotates it, reversed
D3 to_sun(const GiSceneDesc& d) {
    const schema::Vec3 f = rotate(quat_from_euler_degrees(d.sun_pitch, d.sun_yaw, 0), {0, 0, -1});
    const double x = static_cast<double>(f.x), y = static_cast<double>(f.y), z = static_cast<double>(f.z), l = std::sqrt(x * x + y * y + z * z);
    return {-x / l, -y / l, -z / l};
}
Light sun_light(const GiSceneDesc& d) {
    Light l;
    l.kind = LightKind::Directional;
    l.intensity = d.sun_lux;
    l.color = {d.sun_color[0], d.sun_color[1], d.sun_color[2], 1};
    l.shadows = true;
    return l;
}
Light point_light(const GiPointLight& p) {
    Light l;
    l.kind = LightKind::Point;
    l.intensity = p.lumen;
    l.unit = LightUnit::Lumen;
    l.range = static_cast<float>(p.range);
    l.color = {p.color[0], p.color[1], p.color[2], 1};
    return l;
}

struct Hit { double t = 0; std::size_t box = 0; D3 n{}; };
// the nearest static box the ray meets beyond `start` and before `far`
bool trace(const GiSceneDesc& d, const D3& o, const D3& dir, double far, Hit& out) {
    bool any = false;
    for (std::size_t b = 0; b < d.boxes.size(); ++b) {
        const GiBox& box = d.boxes[b];
        if (box.dynamic) continue;
        double t0 = 0, t1 = far;
        int axis = -1;
        double sign = 0;
        bool miss = false;
        for (int k = 0; k < 3 && !miss; ++k) {
            const std::size_t u = static_cast<std::size_t>(k);
            if (std::fabs(dir[u]) < 1e-300) { if (o[u] < box.lo[u] || o[u] > box.hi[u]) miss = true; continue; }
            double a = (box.lo[u] - o[u]) / dir[u], e = (box.hi[u] - o[u]) / dir[u];
            double s = -1;
            if (a > e) { std::swap(a, e); s = 1; }
            if (a > t0) { t0 = a; axis = k; sign = s; }
            t1 = std::min(t1, e);
            if (t0 > t1) miss = true;
        }
        if (miss || axis < 0 || (any && t0 >= out.t)) continue;
        any = true;
        out.t = t0;
        out.box = b;
        out.n = {0, 0, 0};
        out.n[static_cast<std::size_t>(axis)] = sign;
    }
    return any;
}

struct Rng {
    std::uint64_t s;
    double next() {
        std::uint64_t z = (s += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        z ^= z >> 31;
        return static_cast<double>(z >> 11) * (1.0 / 9007199254740992.0);
    }
};
// a cosine-distributed direction about `n` (the orthonormal basis of Duff et al. 2017)
D3 cosine(const D3& n, Rng& rng) {
    const double r1 = rng.next(), r2 = rng.next();
    double sp = 0, cp = 0;
    core::detmath::sincos(2 * kPi * r1, sp, cp);
    const double r = std::sqrt(r2), z = std::sqrt(std::max(0.0, 1 - r2));
    const double sgn = n[2] >= 0 ? 1.0 : -1.0, a = -1.0 / (sgn + n[2]), b = n[0] * n[1] * a;
    const D3 t{1 + sgn * n[0] * n[0] * a, sgn * b, -sgn * n[0]}, bt{b, sgn + n[1] * n[1] * a, -n[1]};
    return add(add(mul(t, r * cp), mul(bt, r * sp)), mul(n, z));
}

struct Tracer {
    const GiSceneDesc& d;
    const GiReferenceOptions& o;
    D3 sun_dir{}, sun_rgb{};
    std::vector<D3> light_rgb;
    // the direct light on a surface at x with normal n, in the renderer's convention (light colour times n . l, no 1 / pi)
    D3 direct(const D3& x, const D3& n) const {
        D3 sum{};
        const D3 from = add(x, mul(n, kEps));
        Hit h;
        if (d.sun) {
            const double ndl = dot3(n, sun_dir);
            if (ndl > 0 && !trace(d, from, sun_dir, 1e30, h)) sum = add(sum, mul(sun_rgb, ndl));
        }
        for (std::size_t i = 0; i < d.lights.size(); ++i) {
            const GiPointLight& l = d.lights[i];
            const D3 v = sub(l.position, x);
            const double d2 = dot3(v, v), dist = std::sqrt(d2);
            if (dist <= 0) continue;
            const D3 dir = mul(v, 1 / dist);
            const double ndl = dot3(n, dir);
            if (ndl <= 0) continue;
            const double q = d2 / std::max(l.range * l.range, 1e-6), window = std::clamp(1 - q * q, 0.0, 1.0);
            const double falloff = window * window / std::max(d2, 6.103515625e-5);
            if (falloff <= 0 || trace(d, from, dir, dist, h)) continue;
            sum = add(sum, mul(light_rgb[i], falloff * ndl));
        }
        return sum;
    }
    // the radiance along a ray: the sky where it escapes, else what leaves the surface it meets
    D3 radiance(const D3& origin, const D3& dir, std::uint32_t bounce, Rng& rng) const {
        Hit h;
        if (!trace(d, origin, dir, 1e30, h)) return d.sky;
        const GiBox& b = d.boxes[h.box];
        const D3 x = add(origin, mul(dir, h.t));
        D3 incoming = direct(x, h.n);
        if (bounce < o.bounces) incoming = add(incoming, radiance(add(x, mul(h.n, kEps)), cosine(h.n, rng), bounce + 1, rng));
        return add(b.emission, mul(b.albedo, incoming));
    }
};

}  // namespace

bool parse_gi_scene_kind(std::string_view name, GiSceneKind& out) noexcept {
    for (const GiSceneKind k : gi_scene_kinds()) if (gi_scene_kind_name(k) == name) { out = k; return true; }
    return false;
}
std::string_view gi_scene_kind_name(GiSceneKind kind) noexcept {
    switch (kind) {
        case GiSceneKind::Bleed: return "bleed";
        case GiSceneKind::TwoWalls: return "two-walls";
        case GiSceneKind::Box: return "box";
        case GiSceneKind::BoxWhite: return "box-white";
        case GiSceneKind::Furnace: return "furnace";
        case GiSceneKind::Emissive: return "emissive";
        case GiSceneKind::Lamp: return "lamp";
        case GiSceneKind::Door: return "door";
        case GiSceneKind::Doorway: return "doorway";
        case GiSceneKind::DoorwayDark: return "doorway-dark";
        case GiSceneKind::ThinWalls: return "gi-thin-walls";
        case GiSceneKind::ThinWallsPanel: return "gi-thin-walls-panel";
        case GiSceneKind::Fog: return "fog";
        case GiSceneKind::FogOff: return "fog-off";
        case GiSceneKind::Cliff: return "cliff";
    }
    return "bleed";
}
std::vector<GiSceneKind> gi_scene_kinds() {
    return {GiSceneKind::Bleed, GiSceneKind::TwoWalls, GiSceneKind::Box, GiSceneKind::BoxWhite, GiSceneKind::Furnace, GiSceneKind::Emissive, GiSceneKind::Lamp,
            GiSceneKind::Door, GiSceneKind::Doorway, GiSceneKind::DoorwayDark, GiSceneKind::ThinWalls, GiSceneKind::ThinWallsPanel, GiSceneKind::Fog, GiSceneKind::FogOff, GiSceneKind::Cliff};
}

GiSceneDesc gi_scene_desc(GiSceneKind kind) { return describe(kind); }
std::array<double, 3> gi_sun_direction(const GiSceneDesc& desc) { return to_sun(desc); }

double gi_box_distance(const GiSceneDesc& desc, const std::array<double, 3>& p) {
    double best = std::numeric_limits<double>::max();
    for (const GiBox& b : desc.boxes) {
        if (b.dynamic) continue;
        double outside = 0, inside = -std::numeric_limits<double>::max();
        for (std::size_t k = 0; k < 3; ++k) {
            const double dk = std::max(b.lo[k] - p[k], p[k] - b.hi[k]);
            if (dk > 0) outside += dk * dk;
            inside = std::max(inside, dk);
        }
        best = std::min(best, outside > 0 ? std::sqrt(outside) : inside);
    }
    return best;
}

std::array<double, 3> gi_reference(const GiSceneDesc& desc, const GiPoint& point, const GiReferenceOptions& options) {
    Tracer tr{desc, options, {}, {}, {}};
    if (desc.sun) {
        tr.sun_dir = to_sun(desc);
        const double s = static_cast<double>(light_shader_intensity(sun_light(desc)));
        tr.sun_rgb = {static_cast<double>(desc.sun_color[0]) * s, static_cast<double>(desc.sun_color[1]) * s, static_cast<double>(desc.sun_color[2]) * s};
    }
    for (const GiPointLight& l : desc.lights) {
        const double s = static_cast<double>(light_shader_intensity(point_light(l)));
        tr.light_rgb.push_back({static_cast<double>(l.color[0]) * s, static_cast<double>(l.color[1]) * s, static_cast<double>(l.color[2]) * s});
    }
    Rng rng{options.seed};
    const D3 from = add(point.position, mul(point.normal, kEps));
    D3 sum{};
    for (std::uint32_t i = 0; i < options.paths; ++i) sum = add(sum, tr.radiance(from, cosine(point.normal, rng), 1, rng));
    return mul(sum, 1.0 / std::max<std::uint32_t>(options.paths, 1));
}

double gi_reference_mean(const ecs::World& world, const GiScene& scene, std::uint32_t width, std::uint32_t height, std::uint32_t paths) {
    const auto* camera = world.get_read<Camera>(scene.camera);
    if (!camera || width == 0 || height == 0) return 0;
    const auto pose = Extractor::world_matrix(world, scene.camera);
    double sum = 0;
    const std::uint32_t step = std::max(1u, height / 18u);
    GiReferenceOptions options;
    options.paths = paths;
    std::uint32_t count = 0;
    for (std::uint32_t y = step / 2; y < height; y += step) for (std::uint32_t x = step / 2; x < width; x += step) {
        const auto ray = screen_point_to_ray(*camera, pose, width, height, {static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f});
        const D3 from{static_cast<double>(ray.origin.x), static_cast<double>(ray.origin.y), static_cast<double>(ray.origin.z)}, dir{static_cast<double>(ray.direction.x), static_cast<double>(ray.direction.y), static_cast<double>(ray.direction.z)};
        Hit hit;
        ++count;
        if (!trace(scene.desc, from, dir, 1e30, hit)) continue;
        ++options.seed;
        const auto rgb = gi_reference(scene.desc, {"", add(from, mul(dir, hit.t)), hit.n}, options);
        sum += 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2];
    }
    return sum / static_cast<double>(std::max(count, 1u));
}

bool build_gi_scene(Renderer& renderer, ecs::World& world, GiSceneKind kind, GiScene& out, std::string& error) {
    return build_gi_scene(renderer, world, gi_scene_desc(kind), out, error);
}

bool build_gi_scene(Renderer& renderer, ecs::World& world, const GiSceneDesc& desc, GiScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    const GiSceneDesc described = desc;
    out = GiScene{};
    out.desc = described;
    const GiSceneDesc& d = out.desc;
    const GiSceneKind kind = d.kind;
    if (kind == GiSceneKind::Cliff) {
        out.terrain = std::make_shared<JageCliff>();
        renderer.add_clipmap_provider(out.terrain.get());
    }
    const std::uint32_t cube = renderer.meshes().add_primitive("gi/cube", make_cube(1));
    if (cube == 0) { error = "the GI scene's cube did not upload"; return false; }
    std::map<std::array<double, 6>, std::uint32_t> materials;
    std::uint64_t next_id = 586000;
    const auto material = [&](const GiBox& b) {
        const std::array<double, 6> key{b.albedo[0], b.albedo[1], b.albedo[2], b.emission[0], b.emission[1], b.emission[2]};
        if (const auto it = materials.find(key); it != materials.end()) return it->second;
        GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        for (std::size_t k = 0; k < 3; ++k) { m.base_color[k] = static_cast<float>(b.albedo[k]); m.emission_color[k] = static_cast<float>(b.emission[k]); }
        m.emission_color[3] = 1;
        m.smoothness = 0.1f;
        const std::uint32_t index = renderer.materials().add("gi/material-" + std::to_string(materials.size()), m, "Lit", false, false);
        materials.emplace(key, index);
        return index;
    };
    const auto shape = [&](const schema::Vec3& pos, const schema::Vec3& scale, std::uint32_t mat) {
        std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = world.create(types);
        scene::Transform* t = world.get<scene::Transform>(e);
        t->position = pos; t->scale = scale;
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, cube);
        renderer.bind_material(mr->material.id, mat);
        return e;
    };
    for (const GiBox& b : d.boxes) {
        const schema::Vec3 c{static_cast<float>((b.lo[0] + b.hi[0]) / 2), static_cast<float>((b.lo[1] + b.hi[1]) / 2), static_cast<float>((b.lo[2] + b.hi[2]) / 2)};
        const schema::Vec3 s{static_cast<float>(b.hi[0] - b.lo[0]), static_cast<float>(b.hi[1] - b.lo[1]), static_cast<float>(b.hi[2] - b.lo[2])};
        const ecs::Entity e = shape(c, s, material(b));
        if (kind == GiSceneKind::Cliff && &b < d.boxes.data() + 2) world.get<MeshRenderer>(e)->shadow_casting_mode = ShadowCastingMode::Off;
        if (kind == GiSceneKind::Emissive && &b == &d.boxes.back()) out.emitter = e;
        if (b.dynamic && kind == GiSceneKind::Door) out.door = e;
        else if (b.dynamic) out.movers.push_back(e);
    }
    GiBox mover_box;
    for (std::uint32_t i = 0; i < d.movers; ++i) out.movers.push_back(shape({0, 0.25f, 0}, {0.5f, 0.5f, 0.5f}, material(mover_box)));
    if (d.sun) {
        const std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>(), ecs::type_id<Light>()};
        out.sun = world.create(types);
        world.get<scene::Transform>(out.sun)->rotation = quat_from_euler_degrees(d.sun_pitch, d.sun_yaw, 0);
        *world.get<Light>(out.sun) = sun_light(d);
    }
    for (const GiPointLight& l : d.lights) {
        const std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>(), ecs::type_id<Light>()};
        const ecs::Entity e = world.create(types);
        world.get<scene::Transform>(e)->position = {static_cast<float>(l.position[0]), static_cast<float>(l.position[1]), static_cast<float>(l.position[2])};
        *world.get<Light>(e) = point_light(l);
        out.lights.push_back(e);
    }
    {
        const std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>(), ecs::type_id<Environment>()};
        out.environment = world.create(types);
        Environment* env = world.get<Environment>(out.environment);
        env->ambient_mode = AmbientMode::Flat;
        env->ambient_sky_color = {static_cast<float>(d.sky[0]), static_cast<float>(d.sky[1]), static_cast<float>(d.sky[2]), 1};
        if (d.sun) env->sun.id = out.sun.id();
        env->dynamic_gi = true;
        env->fog = d.fog;
        env->fog_color = {static_cast<float>(d.sky[0]), static_cast<float>(d.sky[1]), static_cast<float>(d.sky[2]), 1};
    }
    if (d.fog) {
        // the Weather's medium (manual 38, "The medium") at a fog density of 0.01 per metre, its in-scatter the sky's radiance
        weather::Weather w;
        w.preset = weather::WeatherPreset::Custom;
        w.fog_density = 0.01f;
        const weather::ResolvedWeather resolved = weather::resolve(w, 0, 60);
        const weather::Atmosphere medium = weather::atmosphere_of(weather::Sky{}, resolved);
        FrameOverride o;
        o.active = true;
        o.fog = true;
        o.fog_density = weather::fog_medium(resolved);
        set_fog_medium(o, medium);
        for (std::size_t k = 0; k < 3; ++k) o.fog_color[k] = static_cast<float>(d.sky[k]);
        renderer.set_frame_override(o);
    }
    {
        const std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
        out.camera = world.create(types);
        scene::Transform* t = world.get<scene::Transform>(out.camera);
        t->position = {d.eye[0], d.eye[1], d.eye[2]};
        t->rotation = quat_from_euler_degrees(d.pitch, d.yaw, 0);
        Camera* cam = world.get<Camera>(out.camera);
        cam->fov = 70; cam->near_plane = 0.05f; cam->far_plane = 400; cam->msaa = 1; cam->main = true;
        cam->exposure_mode = ExposureMode::Fixed;
        // behind the scene and in its reflections the sky's radiance, black under a black sky
        cam->clear_flags = CameraClearFlags::SolidColor;
        cam->clear_color = {static_cast<float>(d.sky[0]), static_cast<float>(d.sky[1]), static_cast<float>(d.sky[2]), 1};
        cam->ev100 = d.ev100;
    }
    gi_scene_step(world, out, 0);
    return true;
}

bool gi_enable_emitter(Renderer& renderer, ecs::World& world, const GiScene& scene, std::string& error) {
    if (!world.alive(scene.emitter)) { error = "the scene has no emitter"; return false; }
    const auto mesh = world.get_read<MeshRenderer>(scene.emitter)->mesh.id;
    assets::MeshBlob blob;
    auto& cube = blob.lods.emplace_back().mesh;
    cube = make_cube(1);
    cube.joints.assign(cube.positions.size() * 4, 0);
    cube.weights.assign(cube.positions.size() * 4, 0.0f);
    for (std::size_t v = 0; v < cube.positions.size(); ++v) cube.weights[v * 4] = 1;
    const assets::Mat4 bind[1] = {};
    if (!renderer.bind_skin(mesh, blob, bind) || !world.add(scene.emitter, ecs::type_id<SkinnedMesh>())) {
        error = "cannot bind the moving emitter";
        return false;
    }
    renderer.set_pose_source([emitter = scene.emitter](const ecs::World&, ecs::Entity e, std::uint64_t, std::span<Mat4> bones) {
        if (e != emitter || bones.empty()) return false;
        bones[0] = Mat4::translation(0, 0, 0);
        return true;
    });
    return true;
}

void gi_scene_step(ecs::World& world, const GiScene& scene, std::uint32_t frame) {
    for (std::size_t i = 0; i < scene.movers.size() && scene.desc.movers > 0; ++i) {
        scene::Transform* t = world.get<scene::Transform>(scene.movers[i]);
        if (t == nullptr) continue;
        const double radius = 6.0 + static_cast<double>(i % 8) * 0.5;
        const double angle = 2 * kPi * (static_cast<double>(i) / static_cast<double>(scene.movers.size()) + static_cast<double>(frame) / 600.0);
        double s = 0, c = 0;
        core::detmath::sincos(angle, s, c);
        t->position = {static_cast<float>(radius * c), 0.25f, static_cast<float>(radius * s)};
    }
    if (scene.desc.kind == GiSceneKind::Door && world.alive(scene.door)) {
        // the door turns about its hinge at its -x edge, 1.5 degrees a frame to 90
        scene::Transform* t = world.get<scene::Transform>(scene.door);
        const schema::Quat q = quat_from_euler_degrees(0, frame > scene.door_start ? std::min(static_cast<float>(frame - scene.door_start) * 1.5f, 90.0f) : 0.0f, 0);
        const schema::Vec3 arm = rotate(q, {0.5f, 0, 0});
        t->rotation = q;
        t->position = {-0.5f + arm.x, 1.0f + arm.y, 2.125f + arm.z};
    }
    world.advance_tick();
}

namespace {
bool probe_final_gather() {
    const auto fail = [](const std::string& message) {
        core::emit(core::Severity::Error, "renderer", "final gather probe: " + message);
        return false;
    };
    rhi::DeviceDesc desc;
    desc.validation = true;
    auto dev = rhi::create_device(desc);
    if (!dev) return fail("no device");
    if (dev->capabilities().backend == rhi::Backend::Null || !scene_clipmap_capable(dev->capabilities())) return true;
    Renderer renderer(*dev);
    ecs::World world;
    GiScene scene;
    std::string error;
    if (!renderer.init(error) || !build_gi_scene(renderer, world, GiSceneKind::Bleed, scene, error)) return fail(error);
    auto s = test_scene_settings();
    s.width = 160;
    s.height = 90;
    s.msaa = 1;
    s.scene_clipmap = SceneClipmapTier::Medium;
    s.depth_normals_prepass = true;
    s.gi_bounce = GiBounce::Pixel;
    std::uint32_t frames = 0;
    if (!settle_clipmap(renderer, world, s, 900, frames, error)) return fail(error);
    s.final_gather = FinalGather::Medium;
    s.debug_view = 42;
    if (!gi_scene_run(renderer, world, scene, s, 64, false, error)) return fail(error);
    std::vector<float> pixels;
    world.advance_tick();
    if (!renderer.render_to_float(world, s, pixels, error)) return fail(error);
    const auto& st = renderer.stats();
    if (st.final_gather != FinalGather::Medium || !st.gi_history_used) return fail(std::string(st.final_gather_reason));
    const auto& camera = *world.get_read<Camera>(scene.camera);
    const auto p = world_to_screen_point(camera, Extractor::world_matrix(world, scene.camera), 160, 90, {0, 0, 0.5f});
    if (p.z <= 0 || p.x < 0 || p.y < 0 || p.x >= 160 || p.y >= 90) return fail("floor outside view");
    const auto i = (static_cast<std::size_t>(p.y) * 160 + static_cast<std::size_t>(p.x)) * 4;
    if (pixels.size() <= i + 1 || pixels[i] <= pixels[i + 1] || pixels[i + 1] <= 0) return fail("no red indirect light on the floor");
    core::set_probe_metric("trace_texels", st.gi_trace_texels);
    s.final_gather = FinalGather::Off;
    s.gi_bounce = GiBounce::Off;
    s.debug_view = 0;
    world.advance_tick();
    if (!renderer.render_to_float(world, s, pixels, error)) return fail(error);
    if (st.gi_rays || st.final_gather != FinalGather::Off || !renderer.scene_clipmap() || renderer.scene_clipmap()->stats().light_bricks)
        return fail("a light or gather pass was active with both switches off");
    return true;
}
}  // namespace

}  // namespace jage::renderer

JAGE_TEST_SCENE_PROBE("renderer/final-gather", "renderer", &jage::renderer::probe_final_gather);
