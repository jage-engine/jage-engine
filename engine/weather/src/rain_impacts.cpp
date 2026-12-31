#include "rain_impacts.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/saturate.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/vfx/vfx.hpp"

namespace jage::weather {
namespace {

// per tier at full rain: the impacts of a frame at 60 Hz, the metres around the camera they fall in, the rain decals alive at once
struct ImpactTier { float per_frame, reach; std::uint32_t decals; };
constexpr ImpactTier kTiers[4] = {{64, 14, 24}, {24, 9, 8}, {48, 12, 16}, {64, 14, 24}};  // Auto (as High), Low, Medium, High
constexpr ImpactTier kPhone{16, 8, 0};                  // a tile based GPU splits its opaque pass for the first decal
constexpr double kDecalReach = 10;                      // metres: further out a decal is a few pixels
constexpr float kRippleLife = 0.8f, kWetLife = 2.5f;    // seconds
constexpr double kSplashLife = 0.4;                     // seconds: rain.slang's longest droplet
constexpr std::uint32_t kAttempts = 4;                  // texels one impact tries: off the map or with nothing under it
constexpr std::uint32_t kSettle = 3;                    // steps that move a slanted fall's texel until its surface lies at the aimed point
constexpr double kMapSlopeBias = 1.5;                   // the shadow pipeline's, which draws the map from above
constexpr double kSurfaceSteps = 4;                     // texels along the fall a neighbour may lie and still be the same surface
constexpr double kDeep = 2000;                          // metres down the fall where a drop over no ground looks for a sea

std::uint32_t mix(std::uint32_t x) {
    x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
    return x;
}
float unit(std::uint32_t h) { return static_cast<float>(h >> 8) / 16777216.0f; }
double dot3(const double* a, const Vec3& b) { return a[0] * static_cast<double>(b.x) + a[1] * static_cast<double>(b.y) + a[2] * static_cast<double>(b.z); }

// the world point of a texel's first cover; false in the open
bool cover_point(const renderer::OverheadDepths& d, std::uint32_t x, std::uint32_t y, double out[3]) {
    const renderer::OverheadMap& m = d.map;
    const float first = d.depth[static_cast<std::size_t>(y) * m.size + x];
    if (first >= 1.0f) return false;
    const double half = static_cast<double>(m.half_extent), side = static_cast<double>(m.size);
    const double u = ((static_cast<double>(x) + 0.5) / side * 2 - 1) * half, v = (1 - (static_cast<double>(y) + 0.5) / side * 2) * half;
    const double along = (static_cast<double>(first) - 0.5) * static_cast<double>(m.depth);
    const auto at = [&](double c, float r, float up, float f) { return c + static_cast<double>(r) * u + static_cast<double>(up) * v + static_cast<double>(f) * along; };
    out[0] = at(m.centre[0], m.right.x, m.up.x, m.direction.x);
    out[1] = at(m.centre[1], m.right.y, m.up.y, m.direction.y);
    out[2] = at(m.centre[2], m.right.z, m.up.z, m.direction.z);
    return true;
}

// the surface's normal against the fall from the neighbour on each axis nearer along it (the same surface at an edge); `step` the larger
// of the two distances along the fall
bool surface_normal(const renderer::OverheadDepths& d, std::uint32_t x, std::uint32_t y, const double* p, double n[3], double& step) {
    const renderer::OverheadMap& m = d.map;
    if (x == 0 || y == 0 || x + 1 >= m.size || y + 1 >= m.size) return false;
    const auto side = [&](std::uint32_t ax, std::uint32_t ay, std::uint32_t bx, std::uint32_t by, double out[3]) {
        double a[3] = {0, 0, 0}, b[3] = {0, 0, 0};
        const bool has_a = cover_point(d, ax, ay, a), has_b = cover_point(d, bx, by, b);
        if (!has_a && !has_b) return false;
        const double da[3] = {a[0] - p[0], a[1] - p[1], a[2] - p[2]}, db[3] = {p[0] - b[0], p[1] - b[1], p[2] - b[2]};
        const bool pick_a = has_a && (!has_b || std::fabs(dot3(da, m.direction)) <= std::fabs(dot3(db, m.direction)));
        for (int k = 0; k < 3; ++k) out[k] = pick_a ? da[k] : db[k];
        return true;
    };
    double u[3], v[3];
    if (!side(x + 1, y, x - 1, y, u) || !side(x, y + 1, x, y - 1, v)) return false;
    const double c[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
    const double len = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
    if (len < 1e-12) return false;
    const double s = (dot3(c, m.direction) > 0 ? -1.0 : 1.0) / len;
    for (int k = 0; k < 3; ++k) n[k] = c[k] * s;
    step = std::max(std::fabs(dot3(u, m.direction)), std::fabs(dot3(v, m.direction)));
    return true;
}

// the map holds everything around the camera
bool holds(const renderer::OverheadDepths* d, const double eye[3], float reach) {
    if (d == nullptr || d->depth.empty() || d->map.size < 2) return false;
    const double rel[3] = {eye[0] - d->map.centre[0], eye[1] - d->map.centre[1], eye[2] - d->map.centre[2]};
    const double room = static_cast<double>(d->map.half_extent) - static_cast<double>(reach);
    return std::fabs(dot3(rel, d->map.right)) < room && std::fabs(dot3(rel, d->map.up)) < room;
}

bool phone(const vfx::System* sys) { return (sys != nullptr ? sys->budget().row : vfx::budget_for(shaders::default_profile()).row) == "mobile"; }

}  // namespace

void RainImpacts::stop() noexcept {
    last_ = -1;
    fresh_ = true;
    carry_ = decal_carry_ = 0;
    splashes_.clear();
    frame_.clear();
    rate = reach = 0;
    on_water = decals = 0;
    cpu_ms = 0;
}

// A drop's end around the camera: a column of the map through a point the view can show, followed to the surface that lies there.
bool RainImpacts::pick(const ImpactInput& in, RainImpact& hit, Aim& aim) {
    const renderer::OverheadDepths& d = *in.depths;
    const renderer::OverheadMap& m = d.map;
    const double size = static_cast<double>(m.size), half = std::max(static_cast<double>(m.half_extent), 1e-3);
    // a wedge about the heading, a full turn when the camera looks steeply up or down
    const float wedge = std::fabs(in.pitch) > 0.87f ? 3.14159265f : std::min(3.14159265f, in.half_fov + 0.17f);
    for (std::uint32_t attempt = 0; attempt < kAttempts; ++attempt) {
        aim.seed = mix(++serial_ * 0x9e3779b9u ^ 0x5bd1e995u);
        const float yaw = in.yaw + (2.0f * unit(aim.seed) - 1.0f) * wedge;
        const float away = std::sqrt(0.25f + unit(mix(aim.seed + 1u)) * (reach * reach - 0.25f));
        const double x = in.eye[0] + static_cast<double>(std::sin(yaw) * away), z = in.eye[2] - static_cast<double>(std::cos(yaw) * away);
        // from the eye's height to the height of each surface it finds, so a slanted fall's surface lies at the aimed point
        double height = in.eye[1];
        bool found = false;
        aim.open = false;
        for (std::uint32_t step = 0; step <= kSettle; ++step) {
            const double rel[3] = {x - m.centre[0], height - m.centre[1], z - m.centre[2]};
            const double fx = (dot3(rel, m.right) / half + 1) * 0.5 * size - 0.5, fy = (1 - dot3(rel, m.up) / half) * 0.5 * size - 0.5;
            if (!(fx >= 0 && fy >= 0 && fx < size - 1 && fy < size - 1)) { found = false; break; }
            aim.texel[0] = static_cast<std::uint32_t>(fx + 0.5);
            aim.texel[1] = static_cast<std::uint32_t>(fy + 0.5);
            found = cover_point(d, aim.texel[0], aim.texel[1], hit.position);
            aim.open = !found;
            if (!found || std::fabs(hit.position[1] - height) < 0.05) break;
            height = hit.position[1];
        }
        if (found) return true;
        if (!aim.open) continue;
        // nothing under it: only a sea or a lake takes the drop
        const double down = std::max(-static_cast<double>(m.direction.y), 1e-3), t = (kDeep + height - in.eye[1]) / down;
        hit.position[0] = x + static_cast<double>(m.direction.x) * t;
        hit.position[1] = height + static_cast<double>(m.direction.y) * t;
        hit.position[2] = z + static_cast<double>(m.direction.z) * t;
        return true;
    }
    return false;
}

// A ripple where flat ground holds the rain, else a wet spot: the nearest impacts at the budget's pace.
void RainImpacts::leave_decal(ecs::World& world, const ImpactInput& in, RainImpact& hit, std::uint32_t seed) {
    vfx::System* sys = vfx::system_of(world);
    if (sys == nullptr) return;
    const std::uint32_t h = mix(seed ^ 0xa511e9b3u);
    const bool ripple = hit.normal.y > 0.95f && unit(h) < in.amount;
    vfx::PooledDecal dec;
    dec.position = {static_cast<float>(hit.position[0]), static_cast<float>(hit.position[1]), static_cast<float>(hit.position[2])};
    dec.normal = {hit.normal.x, hit.normal.y, hit.normal.z};
    const schema::Vec3 up = std::fabs(dec.normal.y) < 0.99f ? schema::Vec3{0, 1, 0} : schema::Vec3{1, 0, 0};
    const schema::Vec3 t0 = scene::normalize(scene::cross(up, dec.normal)), b0 = scene::cross(dec.normal, t0);
    const float roll = unit(mix(h + 1u)) * 6.2831853f, c = std::cos(roll), s = std::sin(roll);
    dec.tangent = {t0.x * c + b0.x * s, t0.y * c + b0.y * s, t0.z * c + b0.z * s};
    dec.look = ripple ? vfx::ParticleDecalLook::Ripple : vfx::ParticleDecalLook::Wet;
    dec.size = ripple ? 0.06f : 0.1f + 0.08f * unit(mix(h + 2u));
    dec.grow = ripple ? 0.3f : 0.0f;
    dec.lifetime = ripple ? kRippleLife : kWetLife;
    dec.fade = ripple ? 0.6f : 1.5f;
    dec.opacity = ripple ? 0.8f : 0.6f;
    dec.depth = 0.1f;
    dec.draw_distance = 40;
    if (!sys->place_decal(dec)) return;
    hit.decal = true;
    decal_carry_ -= 1;
    ++decals;
    decal_ends_.push_back(in.seconds + static_cast<double>(dec.lifetime));
}

void RainImpacts::update(ecs::World& world, const ImpactInput& in, RainWaterQuery water) {
    const std::int64_t start = platform::thread_cpu_ns();
    vfx::System* sys = vfx::system_of(world);
    if (world_ != world.id() || in.seconds < last_) { stop(); decal_ends_.clear(); world_ = world.id(); }
    const ImpactTier t = phone(sys) ? kPhone : kTiers[static_cast<std::size_t>(in.tier) & 3u];
    const float amount = std::clamp(in.amount, 0.0f, 1.0f);
    reach = t.reach;
    rate = t.per_frame * 60.0f * amount;
    frame_.clear();
    aims_.clear();
    on_water = decals = 0;
    // a cut or a jump of the camera starts over
    const double moved = (in.eye[0] - eye_[0]) * (in.eye[0] - eye_[0]) + (in.eye[1] - eye_[1]) * (in.eye[1] - eye_[1]) + (in.eye[2] - eye_[2]) * (in.eye[2] - eye_[2]);
    fresh_ = fresh_ || moved > 16 || std::cos(in.yaw - yaw_) < 0.87f;
    std::copy_n(in.eye, 3, eye_);
    yaw_ = in.yaw;
    // Pick once for the completed step. A splash becomes visible when the picture reaches its birth.
    double dt = last_ < 0 ? 0.0 : std::min(in.seconds - last_, 0.25);
    last_ = in.seconds;
    std::erase_if(splashes_, [&](const Splash& s) { return in.picture - s.born >= kSplashLife; });
    std::erase_if(decal_ends_, [&](double end) { return end <= in.seconds; });
    // effects and decals only where the world's effects run: a still world would keep them
    const bool effects = sys != nullptr && sys->updates() != vfx_updates_;
    vfx_updates_ = sys != nullptr ? sys->updates() : 0;
    const auto done = [&] { cpu_ms = static_cast<double>(platform::thread_cpu_ns() - start) / 1e6; };
    if (!holds(in.depths, in.eye, reach)) return done();
    // the first frame shows the rain as it has been falling: a still picture has its splashes, a cut starts with them
    const bool started = fresh_;
    if (started) {
        fresh_ = false;
        serial_ = 0;
        carry_ = 0;
        splashes_.clear();
        dt = kSplashLife;
    }
    if (dt <= 0) return done();
    carry_ += static_cast<double>(rate) * dt;
    const double most = started ? carry_ : 4.0 * static_cast<double>(t.per_frame);
    const auto count = core::saturate_cast<std::uint32_t>(std::min(std::floor(carry_), most));
    carry_ = std::min(carry_ - static_cast<double>(count), 1.0);
    const double decal_cap = static_cast<double>(t.decals);
    decal_carry_ = std::min(decal_carry_ + decal_cap / (0.5 * static_cast<double>(kRippleLife + kWetLife)) * dt, decal_cap);
    for (std::uint32_t k = 0; k < count; ++k) {
        RainImpact hit;
        Aim aim;
        if (!pick(in, hit, aim)) continue;
        // in a weather zone and under single clouds the rain of the place decides
        if (!in.sky->zones.empty() || in.sky->weather.rain_from_clouds > 0) {
            const schema::Vec3d at{hit.position[0] + in.flat_origin.x, hit.position[1] + in.flat_origin.y, hit.position[2] + in.flat_origin.z};
            if (unit(mix(aim.seed + 7u)) * amount >= rain_here(*in.sky, blend_zones_world(in.sky->weather, in.sky->zones, at), at)) continue;
        }
        frame_.push_back(hit);
        aims_.push_back(aim);
    }
    const renderer::OverheadMap& m = in.depths->map;
    const double texel_m = 2.0 * static_cast<double>(m.half_extent) / static_cast<double>(m.size);
    // the surface's normal; the map holds a slanted surface that far down the fall which the shadow pipeline's slope bias adds
    for (std::size_t k = 0; k < frame_.size(); ++k) {
        double n[3], step = 0;
        RainImpact& hit = frame_[k];
        if (aims_[k].open || !surface_normal(*in.depths, aims_[k].texel[0], aims_[k].texel[1], hit.position, n, step)) continue;
        hit.normal = {static_cast<float>(n[0]), static_cast<float>(n[1]), static_cast<float>(n[2])};
        // a rail or a pole has no neighbour of its own surface: no bias, no decal
        if (step > kSurfaceSteps * texel_m) continue;
        aims_[k].surface = true;
        const double facing = std::max(std::fabs(dot3(n, m.direction)), 0.12), across = std::max(std::fabs(dot3(n, m.right)), std::fabs(dot3(n, m.up)));
        const double back = kMapSlopeBias * texel_m * across / facing;
        hit.position[0] -= static_cast<double>(m.direction.x) * back;
        hit.position[1] -= static_cast<double>(m.direction.y) * back;
        hit.position[2] -= static_cast<double>(m.direction.z) * back;
    }
    if (water != nullptr && !frame_.empty()) water(world, in.clock, Vec3{m.direction.x, m.direction.y, m.direction.z}, frame_);
    const ecs::Entity effect = ecs::Entity::from_id(in.effect.id);
    const bool artist = effects && in.effect.id != 0 && world.alive(effect);
    std::size_t kept = 0;
    for (std::size_t k = 0; k < frame_.size(); ++k) {
        RainImpact& hit = frame_[k];
        if (aims_[k].open && !hit.water) continue;
        if (!hit.waves) {
            const schema::Vec3 at{static_cast<float>(hit.position[0]), static_cast<float>(hit.position[1]), static_cast<float>(hit.position[2])};
            if (artist && !started) (void)sys->burst_at(effect, at, {hit.normal.x, hit.normal.y, hit.normal.z});
            else if (!artist) splashes_.push_back(Splash{{hit.position[0], hit.position[1], hit.position[2]}, hit.normal, in.seconds - dt * static_cast<double>(unit(mix(aims_[k].seed + 3u))), aims_[k].seed, hit.water});
        }
        const double dx = hit.position[0] - in.eye[0], dz = hit.position[2] - in.eye[2];
        if (effects && !started && in.decals && aims_[k].surface && !hit.water && decal_carry_ >= 1 && decal_ends_.size() < t.decals && dx * dx + dz * dz < kDecalReach * kDecalReach) leave_decal(world, in, hit, aims_[k].seed);
        if (hit.water) ++on_water;
        frame_[kept++] = hit;
    }
    frame_.resize(kept);
    total += kept;
    decals_total += decals;
    done();
}

}  // namespace jage::weather
