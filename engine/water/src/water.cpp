// The water components, the world's water binding, surface sampling and buoyancy as the system `water.buoyancy` (manual 37).
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/transform.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/sim/sim.hpp"
#include "jage/spline/spline.hpp"
#include "jage/water/dry.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/weather.hpp"
#include "phase.hpp"
#include "flow_asset.hpp"
#include "neighbours.hpp"
#include "surf.hpp"

using OceanPreset = jage::water::OceanPreset;
using WeatherLink = jage::water::WeatherLink;
using OceanTier = jage::water::OceanTier;
using WaterKind = jage::water::WaterKind;
using Ocean = jage::water::Ocean;
using LakeOutline = jage::water::LakeOutline;
using Water = jage::water::Water;
using BuoyancyPoint = jage::water::BuoyancyPoint;
using Buoyant = jage::water::Buoyant;
JAGE_ENUM(OceanPreset, {"Calm", 0}, {"Tropical", 1}, {"Moonlit", 2}, {"Swell", 3}, {"Storm", 4}, {"Hurricane", 5}, {"Custom", 6});
JAGE_ENUM(WeatherLink, {"Follow", 0}, {"Manual", 1});
JAGE_ENUM(OceanTier, {"Auto", 0}, {"Low", 1}, {"Medium", 2}, {"High", 3});
JAGE_ENUM(WaterKind, {"Lake", 0}, {"River", 1});
JAGE_COMPONENT_IMPL(Ocean, 1) {
    b.doc("the FFT ocean: one authored sea state, rendered per quality tier and sampled deterministically for buoyancy and effects; its Transform's y is the sea level (manual 37)");
    JAGE_FIELD(preset).replicated().doc("Calm, Tropical, Moonlit, Swell, Storm or Hurricane supply the spectrum; Custom reads the fields");
    JAGE_FIELD(seed).replicated().doc("the same seed is the same sea on every machine");
    JAGE_FIELD(wind_speed).replicated().range(0, 60).doc("m/s (Custom)");
    JAGE_FIELD(wind_direction).replicated().range(-360, 360).doc("degrees the waves run towards: 0 along +z, 90 along +x");
    JAGE_FIELD(fetch_km).replicated().range(0.1, 5000).doc("km of open water upwind: longer fetch, longer waves (Custom)");
    JAGE_FIELD(depth).replicated().range(0.1, 10000).doc("m of water: shallow water slows and shortens the waves (Custom)");
    JAGE_FIELD(swell).replicated().range(0, 2).doc("aligns the long waves with the wind (Custom)");
    JAGE_FIELD(spread).replicated().range(0, 1).doc("0 directional, 1 waves from every direction (Custom)");
    JAGE_FIELD(detail).replicated().range(0, 1).doc("1 keeps the short waves, 0 removes them (Custom)");
    JAGE_FIELD(choppiness).replicated().range(0, 2).doc("horizontal displacement: sharp crests (Custom)");
    JAGE_FIELD(tiles).replicated().doc("m, the three cascades' tile lengths, largest first");
    JAGE_FIELD(sampler_modes).replicated().range(1, 4096).doc("modes of the two large cascades the CPU sampler sums and the GPU displaces by: more is closer to the full spectrum and slower");
    JAGE_FIELD(weather).replicated().doc("Follow: a Weather's wind owns the wind half of the sea state; Manual: the fields alone");
    JAGE_FIELD(deep_color).replicated().doc("the colour of deep water looking down");
    JAGE_FIELD(scatter_color).replicated().doc("the light scattered inside the wave crests");
    JAGE_FIELD(foam).replicated().range(0, 2).doc("foam on breaking crests");
    JAGE_FIELD(roughness).replicated().range(0, 1).doc("the surface's microfacet roughness");
    JAGE_FIELD(clarity).replicated().range(0.1, 100).doc("m of visibility through the water");
    JAGE_FIELD(tier).doc("the renderer's quality tier: Low, Medium, High (the smallest cascade's table and the grid; the sampled sea is the same at every tier); Auto by the platform profile");
    JAGE_FIELD(render_distance).range(100, 100000).doc("m to the far edge of the drawn surface");
    JAGE_FIELD(surf_height).replicated().range(0, 10).doc("shore surf: m of the breaking wave that runs up the beach; 0 none (manual 37, \"Shore surf\")");
    JAGE_FIELD(surf_wavelength).replicated().range(2, 500).doc("shore surf: m between crests offshore of the breaking band");
    JAGE_FIELD(surf_speed).replicated().range(0.5, 40).doc("shore surf: m/s of the crests offshore of the band; they slow as the water shoals");
    JAGE_FIELD(surf_band).replicated().range(0.5, 500).doc("shore surf: m of the breaking band seaward of the still-water line");
    JAGE_FIELD(surf_reach).replicated().range(0, 200).doc("shore surf: m up the beach the longest swash runs; the sand inside it wets");
    JAGE_FIELD(surf_foam).replicated().range(0, 4).doc("shore surf: gain on the band's and the swash's foam");
    JAGE_FIELD(surf_variation).replicated().range(0, 1).doc("shore surf: how much height and arrival vary from wave to wave; 0 every wave the same");
    JAGE_FIELD(surf_breakup).replicated().range(0, 1).doc("shore surf: how far the foam breaks up along the crests and into patches; 0 closed bands");
    JAGE_FIELD(surf_channels).replicated().range(0, 1).doc("shore surf: how far the sheet drains back in channels, each wave at its own pace; 0 one even sheet");
    JAGE_FIELD(surf_drying).replicated().range(0, 15).doc("shore surf: s the wet sand dries in; 0 by the waves' period");
    JAGE_FIELD(caustics).replicated().range(0, 1).doc("underwater: the light the waves focus on the ground, seen from above at full surface detail and from below; 0 none (manual 37, \"Under water\")");
    JAGE_FIELD(shafts).replicated().range(0, 1).doc("underwater: shafts of sunlight around a camera in the water, at full surface detail; 0 none");
    JAGE_FIELD(underwater_distortion).replicated().range(0, 1).doc("underwater: how far the picture of a camera in the water sways; 0 still");
    JAGE_FIELD(surf_exposure).replicated().doc("shore surf: a texture seen from above whose red says how much of the swell reaches a place, 0 none to 1 all; it scales the waves, their foam and the run-up (manual 37, \"Quiet water behind an island\"); none: 1");
    JAGE_FIELD(surf_exposure_min).replicated().doc("shore surf: m, the least world x and z of the rectangle the texture fills");
    JAGE_FIELD(surf_exposure_max).replicated().doc("shore surf: m, its greatest world x and z; the texture's columns run along +x, its rows along +z");
}
JAGE_COMPONENT_IMPL(LakeOutline, 1) {
    b.client_chunk();
    b.doc("closed shore and island rings on a lake, edited with water.outline (manual 37)");
    JAGE_FIELD(points).doc("local XZ pairs, shore first, without a repeated closing point");
    JAGE_FIELD(islands).doc("index of the first point of each island");
    JAGE_FIELD(smooth).doc("one flag per ring, 0 for straight survey segments, 1 for a smooth curve");
    JAGE_FIELD(chord_error).range(0.001, 10).doc("maximum chord error in metres on smooth rings");
}
JAGE_COMPONENT_IMPL(Water, 1) {
    b.client_chunk();
    b.doc("a water surface that is not the ocean: a lake (a box or LakeOutline) or a river (the entity's SplineSweep) (manual 37)");
    JAGE_FIELD(kind).doc("Lake: the box's top face or a LakeOutline; River: the entity's SplineSweep ribbon");
    JAGE_FIELD(size).doc("lake: the box in the entity's space");
    JAGE_FIELD(flow).doc("lake: m/s in the entity's xz plane");
    JAGE_FIELD(flow_speed).range(-50, 50).doc("river: m/s downstream");
    JAGE_FIELD(depth).range(0, 100).doc("river: m of water below the ribbon");
    JAGE_FIELD(flow_cycle).range(0.1, 60).doc("seconds of the two flow phases' cross-fade in the material");
    JAGE_FIELD(deep_color).doc("look: colour of deep water (linear)");
    JAGE_FIELD(shallow_color).doc("look: tint of the ground seen through shallow water (linear)");
    JAGE_FIELD(scatter_color).doc("look: the light scattered inside the wave crests towards the viewer (linear): turquoise for clear water, brown for a swamp");
    JAGE_FIELD(scatter).range(0, 4).doc("look: strength of the scattered light; 0 none");
    JAGE_FIELD(clarity).range(0.1, 100).doc("look: metres of water through which the ground stays visible");
    JAGE_FIELD(roughness).range(0.02, 0.5).doc("look: roughness of the surface between the ripples");
    JAGE_FIELD(foam).range(0, 4).doc("look: shore foam amount");
    JAGE_FIELD(flow_foam).range(0, 4).doc("look: foam where a flow field (water::set_flow_field) is fast or turbulent, drifting with it");
    JAGE_FIELD(flow_streaks).range(0, 4).doc("look: rougher streak lines along a flow field's stream");
    JAGE_FIELD(detail).range(0, 2).doc("look: fine ripples of 3 to 70 cm near the camera, stronger in more wind and in a faster current; 1 unless set, 0 none");
    JAGE_FIELD(wake_slope).range(0, 4).doc("look: gain on the vessels' wakes' wave slopes (Kelvin waves, bow and stern waves); 1 as the wake computes them");
    JAGE_FIELD(wake_foam).range(0, 4).doc("look: gain on the vessels' wakes' foam (wash, boil, crest flecks, bow foam); 1 as the wake computes it");
    JAGE_FIELD(ripple_scale).range(1, 8).doc("look: the body's ripples this many times shorter than the world's (rounded to a whole number), so a basin shows its own short ripples; 1 the world's");
    JAGE_FIELD(ripple_strength).range(0, 4).doc("look: gain on the body's ripples' slopes; 1 the world's");
    JAGE_FIELD(ripple_edge).range(0, 1000).doc("look, lake: the band in the box's units inside the stretches of its sides another body with other ripples meets and beside the rivers that reach inside it, over which its own ripples blend in from the world's, its inner edge wavering; river: the band in metres, at most a quarter of its width, inside each bank and end that meets a lake, over which its current blends in from the lake's water; 0 a hard seam");
    JAGE_FIELD(surf_height).range(0, 10).doc("look, lake: shore surf: m of the breaking wave that runs up the beach; 0 none (manual 37, \"Shore surf\")");
    JAGE_FIELD(surf_wavelength).range(2, 500).doc("look, lake: shore surf: m between crests offshore of the breaking band");
    JAGE_FIELD(surf_speed).range(0.5, 40).doc("look, lake: shore surf: m/s of the crests offshore of the band; they slow as the water shoals");
    JAGE_FIELD(surf_band).range(0.5, 500).doc("look, lake: shore surf: m of the breaking band seaward of the still-water line");
    JAGE_FIELD(surf_reach).range(0, 200).doc("look, lake: shore surf: m up the beach the longest swash runs; the sand inside it wets");
    JAGE_FIELD(surf_foam).range(0, 4).doc("look, lake: shore surf: gain on the band's and the swash's foam");
    JAGE_FIELD(surf_variation).range(0, 1).doc("look, lake: shore surf: how much height and arrival vary from wave to wave; 0 every wave the same");
    JAGE_FIELD(surf_breakup).range(0, 1).doc("look, lake: shore surf: how far the foam breaks up along the crests and into patches; 0 closed bands");
    JAGE_FIELD(surf_channels).range(0, 1).doc("look, lake: shore surf: how far the sheet drains back in channels, each wave at its own pace; 0 one even sheet");
    JAGE_FIELD(surf_drying).range(0, 15).doc("look, lake: shore surf: s the wet sand dries in; 0 by the waves' period");
    JAGE_FIELD(caustics).range(0, 1).doc("look: underwater: the light the waves focus on the ground, seen from above at full surface detail and from below; 0 none (manual 37, \"Under water\")");
    JAGE_FIELD(shafts).range(0, 1).doc("look: underwater: shafts of sunlight around a camera in the water, at full surface detail; 0 none");
    JAGE_FIELD(underwater_distortion).range(0, 1).doc("look: underwater: how far the picture of a camera in the water sways; 0 still");
    JAGE_FIELD(flow_field).doc("current from a .jageflow asset in world XZ, overridden by WaterSampler.SetFlowField");
    JAGE_FIELD(surf_exposure).doc("look, lake: shore surf: a texture seen from above whose red says how much of the swell reaches a place, 0 none to 1 all; it scales the waves, their foam and the run-up (manual 37, \"Quiet water behind an island\"); none: 1");
    JAGE_FIELD(surf_exposure_min).doc("look, lake: shore surf: m, the least world x and z of the rectangle the texture fills");
    JAGE_FIELD(surf_exposure_max).doc("look, lake: shore surf: m, its greatest world x and z; the texture's columns run along +x, its rows along +z");
    JAGE_FIELD(bank_rule).doc("name in assets/water/banks without .bank.json, empty for an unplanted bank (manual 37)");
    JAGE_FIELD(bank_seed).doc("seed of the bank pattern");
    JAGE_FIELD(bank_edits).hidden().doc("hand changes by stable bank place, written by water.bank");
}
JAGE_STRUCT_IMPL(BuoyancyPoint, 1) {
    b.doc("a buoyancy point: a sphere in the body's space whose submerged volume floats it");
    JAGE_FIELD(position).doc("in the body's space");
    JAGE_FIELD(radius).range(0.01, 50).doc("m");
}
JAGE_COMPONENT_IMPL(Buoyant, 1) {
    b.doc("a floating body: forces at its points from the deterministic water sampler, applied in the physics step (manual 37)");
    JAGE_FIELD(points).doc("four to six points on the hull for a boat");
    JAGE_FIELD(density).range(1, 20000).doc("kg per cubic metre of the water (sea 1025, fresh 1000)");
    JAGE_FIELD(drag).range(0, 100).doc("per second: the hull's velocity relative to the water at a submerged point, horizontal");
    JAGE_FIELD(vertical_drag).range(0, 100).doc("per second: heave, roll and pitch damping at a submerged point");
    JAGE_FIELD(roll_limit).range(0, 180).doc("degrees of roll beyond which a righting torque acts; 0: none");
    JAGE_FIELD(roll_stiffness).range(0, 1000).doc("the righting torque per degree beyond the limit, in mass times g times 0.1 m");
    JAGE_FIELD(submerged).read_only().doc("the share of the points' volume under water after the last step");
}

namespace jage::water {

namespace dm = core::detmath;

void link_water_components() noexcept {}

namespace {
constexpr double kPi = 3.14159265358979323846;

// the weather's lee and ridges read the physics' static ground through here: the weather library links no physics
std::uint64_t gust_ground_changes(ecs::World& world, std::uint64_t since, std::vector<float>& boxes) {
    thread_local std::vector<physics::GroundBox> changed;
    const std::uint64_t now = physics::static_ground_changes(world, since, changed);
    boxes.clear();
    for (const physics::GroundBox& b : changed) boxes.insert(boxes.end(), {b.lo.x, b.lo.z, b.hi.x, b.hi.z});
    return now;
}
void gust_ground_heights(ecs::World& world, double x, double z, float spacing, std::uint32_t side, std::span<float> out) {
    physics::static_ground_heights(world, x, z, spacing, side, -12000.0f, 12000.0f, out);
}
[[maybe_unused]] const bool g_gust_ground = [] {
    weather::set_ground_source({&physics::has_static_ground, &gust_ground_changes, &gust_ground_heights});
    return true;
}();

Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 sub(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 scale(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 rotate(schema::Quat q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const float s = q.w;
    const Vec3 c1{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    const Vec3 c2{u.y * c1.z - u.z * c1.y, u.z * c1.x - u.x * c1.z, u.x * c1.y - u.y * c1.x};
    return add(v, add(scale(c1, 2 * s), scale(c2, 2)));
}
schema::Quat conjugate(schema::Quat q) { return {-q.x, -q.y, -q.z, q.w}; }

std::atomic<std::uint64_t> g_buoyancy_ns{0}, g_buoyancy_runs{0}, g_time_terms_ns{0}, g_points_ns{0}, g_points{0}, g_dry_points{0};
std::atomic<bool> g_short_path{true};

// the worlds told that their zones hold more distinct sea states than a world draws and samples
std::mutex g_warned_mutex;
std::unordered_set<std::uint64_t> g_warned_worlds;
void warn_seas(const ecs::World& world, std::uint32_t refused) {
    {
        std::lock_guard lock(g_warned_mutex);
        if (!g_warned_worlds.insert(world.id()).second) return;
    }
    core::emit(core::Severity::Warning, "water", std::to_string(refused) + " weather zone(s) would add a sea state past the " + std::to_string(kMaxSeas) +
               " a world holds: they read the world's sea (manual 37, \"The sea in weather zones\")");
}
}  // namespace

core::Vec3d surface_phase_position(const OceanBinding& ocean, core::Vec3d current) noexcept {
    return core::geo::add(core::geo::add(core::geo::mul(ocean.phase_rotation, current), core::geo::scale(ocean.phase_height, current.y)), ocean.phase_offset);
}

OceanBinding ocean_at(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, bool with_sampler) {
    OceanBinding b;
    if (!surface_phase_frame(world, b.phase_rotation, b.phase_height, b.phase_offset)) {
        b.refused = true;
        return b;
    }
    if (const scene::SceneOrigin* so = scene::find_scene_origin(world); so != nullptr && so->space == scene::WorldSpace::Flat) b.scene_zero = so->ecef;
    b.surf = with_sampler;
    const Ocean* best = nullptr;
    if (world.writes(ecs::type_id<Ocean>()) != 0) {
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Ocean>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks()) {
            const std::span<const Ocean> rows = v.get_read<Ocean>();
            for (std::uint32_t r = 0; r < v.count; ++r) {
                if (!v.enabled(r)) continue;
                if (best == nullptr || v.entities()[r].id() < b.entity.id()) { best = &rows[r]; b.entity = v.entities()[r]; }
            }
        }
    }
    if (best == nullptr) {
        if (world.writes(ecs::type_id<WaterExcluder>()) != 0) b.dry = dry_volumes(world);
        return b;
    }
    b.present = true;
    if (const scene::Transform* t = world.get_read<scene::Transform>(b.entity)) b.level = t->position.y;
    b.dry = dry_volumes(world);
    const weather::Weather* w = best->weather == WeatherLink::Follow ? weather::find_weather(world) : nullptr;
    b.state = w != nullptr ? sea_state(*best, weather::resolve_quantized(*w, step, base_hz)) : sea_state(*best);
    b.seas.push_back(b.state);
    // each zone's wind makes its sea; zones of one sea state share it; past kMaxSeas a new state reads the world's sea (said once)
    if (w != nullptr) {
        b.zones = weather::zones_at(world, step, base_hz, true);
        std::uint32_t refused = 0;
        for (const weather::ResolvedZone& z : b.zones) {
            const SeaState zs = sea_state(*best, z.weather);
            const auto it = std::find(b.seas.begin(), b.seas.end(), zs);
            if (it == b.seas.end() && b.seas.size() >= kMaxSeas) { b.zone_sea.push_back(0); ++refused; continue; }
            b.zone_sea.push_back(static_cast<std::uint32_t>(it - b.seas.begin()));
            if (it == b.seas.end()) b.seas.push_back(zs);
        }
        if (refused > 0) warn_seas(world, refused);
    }
    if (with_sampler) {
        b.surf_bound = static_cast<float>(surf_shape(*best).bound());
        for (const SeaState& sea : b.seas) b.samplers.push_back(sampler_for(sea));
        b.sampler = b.samplers[0];
    }
    return b;
}

bool sea_kept_out(const OceanBinding& ocean, Vec3 point, float surface, ecs::Entity own) {
    if (!ocean.dry) return false;
    return ocean.dry->excludes(point, ocean.level, surface, false, own);
}

namespace {
using V3 = core::Vec3d;
V3 vadd(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 vsub(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 vmul(V3 a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double vdot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 vcross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 vnorm(V3 a) { const double l = std::sqrt(vdot(a, a)); return l > 0 ? vmul(a, 1.0 / l) : a; }
Vec3 to_f(V3 a) { return {static_cast<float>(a.x), static_cast<float>(a.y), static_cast<float>(a.z)}; }

constexpr float kFloorSlack = 2;  // metres below a body's floor that still ask for its surface: a hull or a body sunk into the bed

spline::Frame between_frames(const spline::Frame& a, const spline::Frame& b, double u, V3 position) {
    spline::Frame at;
    at.distance = a.distance + (b.distance - a.distance) * u;
    at.position = position;
    at.tangent = vnorm(vadd(vmul(a.tangent, 1 - u), vmul(b.tangent, u)));
    at.normal = vnorm(vadd(vmul(a.normal, 1 - u), vmul(b.normal, u)));
    at.binormal = vcross(at.tangent, at.normal);
    return at;
}
spline::Frame nearest_on_frames(const spline::FrameTable& table, V3 local) {
    const std::vector<spline::Frame>& f = table.frames;
    const std::size_t best = spline::nearest_ring(table, local);
    // the closest point on the polyline of the frames around the nearest one
    spline::Frame at = f[best];
    double best_d = 1e300;
    for (std::size_t i = best > 0 ? best - 1 : 0; i < std::min(best + 1, f.size() - 1); ++i) {
        const V3 ab = vsub(f[i + 1].position, f[i].position);
        const double len2 = vdot(ab, ab);
        const double u = len2 > 0 ? std::clamp(vdot(vsub(local, f[i].position), ab) / len2, 0.0, 1.0) : 0.0;
        const V3 q = vadd(f[i].position, vmul(ab, u));
        const double dd = vdot(vsub(local, q), vsub(local, q));
        if (dd >= best_d) continue;
        best_d = dd;
        at = between_frames(f[i], f[i + 1], u, q);
    }
    return at;
}
// The nearest place on the rings of a river with falls; none before an edge the water leaves by or behind a foot it has not reached
bool nearest_on_rings(const std::vector<RiverRing>& rings, V3 local, spline::Frame& at, double& speed) {
    constexpr double kPast = 0.1;
    double least = 1e300;
    for (std::size_t i = 0; i + 1 < rings.size(); ++i) {
        if (rings[i].ends) continue;
        const spline::Frame &a = rings[i].frame, &b = rings[i + 1].frame;
        const V3 ab = vsub(b.position, a.position);
        const double len2 = vdot(ab, ab), u = len2 > 0 ? vdot(vsub(local, a.position), ab) / len2 : 0.0, held = std::clamp(u, 0.0, 1.0);
        const V3 q = vadd(a.position, vmul(ab, held)), away = vsub(local, q);
        const double dd = vdot(away, away);
        if (dd >= least) continue;
        const bool open = (u < 0 && i > 0 && rings[i - 1].ends) || (u > 1 && rings[i + 1].ends);
        if (open && std::fabs(vdot(away, vnorm(ab))) > kPast) continue;
        least = dd;
        at = between_frames(a, b, held, q);
        speed = rings[i].speed + (rings[i + 1].speed - rings[i].speed) * held;
    }
    return least < 1e300;
}

// a river: the nearest point of its curve, inside the sweep's profile across and the water's depth below; the ribbon's height there
bool sample_river(ecs::World& world, const detail::WaterRow& row, Vec3 p, SurfaceSample& out) {
    const ecs::Entity e = row.entity;
    const Water& w = row.water;
    const scene::Transform& t = row.transform;
    const spline::SplineSweep* sweep = world.get_read<spline::SplineSweep>(e);
    const spline::Curve* curve = sweep != nullptr ? spline::curve_of(world, e) : nullptr;
    const spline::FrameTable* table = curve != nullptr ? spline::frames_of(world, e) : nullptr;
    if (table == nullptr || table->frames.size() < 2) return false;
    const Vec3 rel = rotate(conjugate(t.rotation), sub(p, t.position));
    const V3 local{static_cast<double>(rel.x / t.scale.x), static_cast<double>(rel.y / t.scale.y), static_cast<double>(rel.z / t.scale.z)};
    spline::Frame at;
    double speed = static_cast<double>(w.flow_speed);
    if (!row.falls) at = nearest_on_frames(*table, local);
    else if (!nearest_on_rings(row.falls->rings, local, at, speed)) return false;
    const double end = sweep->end > 0 ? static_cast<double>(sweep->end) : curve->length();
    const double start = static_cast<double>(sweep->start);
    if (at.distance < start || at.distance > end) return false;
    if (!curve->closed() || start > 0 || end < curve->length()) {
        // Test the terminal cross-section in plan. A bend can carry an interior reach behind either end.
        const auto past = [&](double distance, double sign) {
            spline::Frame cap = spline::frame_at(*curve, *table, distance);
            const auto place = [&](V3 v) {
                return rotate(t.rotation, to_f({v.x * double(t.scale.x), v.y * double(t.scale.y), v.z * double(t.scale.z)}));
            };
            const Vec3 delta = sub(p, add(t.position, place(cap.position)));
            const Vec3 here = sub(p, add(t.position, place(at.position)));
            const auto square = [](Vec3 v) { return double(v.x) * double(v.x) + double(v.z) * double(v.z); };
            if (at.distance != cap.distance && square(delta) > square(here)) return false;
            if (!sweep->rolls.empty()) cap = spline::rolled(cap, spline::sweep_roll_at(*curve, *sweep, cap.distance));
            const Vec3 across = place(cap.binormal);
            const auto side = [&](Vec3 v) { return double(across.x) * double(v.z) - double(across.z) * double(v.x); };
            return sign * side(delta) * side(place(cap.tangent)) > 0;
        };
        if (past(start, -1) || past(end, 1)) return false;
    }
    if (!sweep->rolls.empty()) at = spline::rolled(at, spline::sweep_roll_at(*curve, *sweep, at.distance));  // the section as the ring lays it
    // across the profile (x along the binormal, y along the normal): its height at the offset, flat 4 m without one
    const double across = vdot(vsub(local, at.position), at.binormal);
    const double below = vdot(vsub(local, at.position), at.normal);
    double lift = 0, lo = -2, hi = 2;
    if (!sweep->profile.empty()) {
        lo = 1e300; hi = -1e300;
        for (const schema::Vec2& v : sweep->profile) { lo = std::min(lo, static_cast<double>(v.x)); hi = std::max(hi, static_cast<double>(v.x)); }
        for (std::size_t i = 0; i + 1 < sweep->profile.size(); ++i) {
            const double x0 = static_cast<double>(sweep->profile[i].x), x1 = static_cast<double>(sweep->profile[i + 1].x);
            if (across < std::min(x0, x1) || across > std::max(x0, x1) || x0 == x1) continue;
            const double u = (across - x0) / (x1 - x0);
            lift = static_cast<double>(sweep->profile[i].y) * (1 - u) + static_cast<double>(sweep->profile[i + 1].y) * u;
            break;
        }
    }
    // widths scale the profile's x about the curve, so the point is measured against the section at its own width
    const double widen = !sweep->widths.empty() && hi > lo ? spline::sweep_width_at(*curve, *sweep, at.distance) / (hi - lo) : 1.0;
    if (widen != 1.0 && widen > 0) {
        const double x = across / widen;
        lift = 0;
        for (std::size_t i = 0; i + 1 < sweep->profile.size(); ++i) {
            const double x0 = static_cast<double>(sweep->profile[i].x), x1 = static_cast<double>(sweep->profile[i + 1].x);
            if (x < std::min(x0, x1) || x > std::max(x0, x1) || x0 == x1) continue;
            lift = static_cast<double>(sweep->profile[i].y) * (1 - (x - x0) / (x1 - x0)) + static_cast<double>(sweep->profile[i + 1].y) * ((x - x0) / (x1 - x0));
            break;
        }
        lo *= widen;
        hi *= widen;
    }
    if (across < lo || across > hi || below - lift < -static_cast<double>(w.depth)) return false;
    const Vec3 surface = to_f(vadd(at.position, vadd(vmul(at.binormal, across), vmul(at.normal, lift))));
    const Vec3 world_surface = add(t.position, rotate(t.rotation, {surface.x * t.scale.x, surface.y * t.scale.y, surface.z * t.scale.z}));
    out.height = world_surface.y;
    out.normal = rotate(t.rotation, to_f(at.normal));
    out.velocity = scale(rotate(t.rotation, to_f(at.tangent)), row.falls ? static_cast<float>(speed) : w.flow_speed);
    out.surface = e;
    return true;
}

using detail::WaterRow;
constinit thread_local std::uint64_t t_bands_tested = 0, t_rivers_tested = 0;
constinit thread_local bool t_skip_reaches = true;

bool sample_sheet(const WaterRow& row, Vec3 point, SurfaceSample& out) {
    namespace g = core::geo;
    const auto& view = row.sheet;
    const auto& field = view.data->field;
    const auto& bands = field.sheet;
    const auto as_double = [](Vec3 p) -> V3 { return {static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)}; };
    const V3 at = vadd(g::mul(view.to_field, as_double(point)), view.shift);
    if (at.x < double(field.min.x) || at.x > double(field.max.x) || at.z < double(field.min.y) || at.z > double(field.max.y)) return false;
    if (field.outlet != RiverOutlet::None) {
        const auto& mouth = bands.back();
        const auto left = as_double(mouth.left), axis = vsub(as_double(mouth.right), left);
        const double side = axis.x * (at.z - left.z) - axis.z * (at.x - left.x);
        if (std::fabs(side) <= 1e-7 && vdot(vsub(at, left), axis) >= 0 && vdot(vsub(at, as_double(mouth.right)), axis) <= 0) return false;
    }
    const auto back = g::transpose(view.to_field);
    const auto cross_y = [](V3 a, V3 b) { return a.z * b.x - a.x * b.z; };
    // the pair of bands j and j + 1, the mouth's first; a group whose rectangle does not hold the point is passed over whole
    const auto& reaches = view.data->reaches;
    const bool grouped = t_skip_reaches && reaches.size() == (bands.size() + detail::kReachBands - 2) / detail::kReachBands;
    for (std::size_t j = bands.empty() ? 0 : bands.size() - 1; j-- > 0;) {
        if (grouped && (j + 2 == bands.size() || j % detail::kReachBands == detail::kReachBands - 1)) {
            const RiverReach& r = reaches[j / detail::kReachBands];
            if (at.x < r.min_x || at.x > r.max_x || at.z < r.min_z || at.z > r.max_z) {
                j -= j % detail::kReachBands;
                continue;
            }
        }
        ++t_bands_tested;
        const auto& a = bands[j];
        const auto& b = bands[j + 1];
        if (b.fall > 0 || a.depth <= 0 || b.depth <= 0 || (row.falls && detail::fall_takes(view, *row.falls, row.transform, j + 1))) continue;
        const auto triangle = [&](V3 p, V3 q, V3 r, float start_depth, float end_depth) {
            const V3 u = vsub(q, p), v = vsub(r, p), d = vsub(at, p);
            const double area = cross_y(u, v);
            if (std::fabs(area) < 1e-10) return false;
            const double x = cross_y(d, v) / area, z = cross_y(u, d) / area;
            if (x < 0 || z < 0 || x + z > 1) return false;
            const double top = p.y + u.y * x + v.y * z;
            const double bottom = top - (double(start_depth) + (double(end_depth) - double(start_depth)) * z);
            if (at.y < bottom) return false;
            out.height = static_cast<float>(g::mul(back, vsub({at.x, top, at.z}, view.shift)).y);
            V3 normal = vnorm(vcross(u, v));
            if (normal.y < 0) normal = vmul(normal, -1);
            out.normal = to_f(g::mul(back, normal));
            const V3 forward = vsub(vadd(as_double(b.left), as_double(b.right)), vadd(as_double(a.left), as_double(a.right)));
            out.velocity = scale(to_f(g::mul(back, vnorm(forward))), row.water.flow_speed);
            out.surface = row.entity;
            return true;
        };
        if (triangle(as_double(a.left), as_double(a.right), as_double(b.left), a.depth, b.depth) ||
            triangle(as_double(b.right), as_double(b.left), as_double(a.right), b.depth, a.depth)) return true;
    }
    return false;
}

}  // namespace

// Match water_surface.slang at texel centres and across the outer half cells.
void detail::apply_current(const WaterRow& row, Vec3 point, Vec3& velocity) {
    const auto& view = row.flow;
    if (!view.data) return;
    const auto& field = view.data->field;
    const auto p = core::geo::add(core::geo::mul(view.to_field, core::Vec3d{static_cast<double>(point.x), static_cast<double>(point.y),
                                                                          static_cast<double>(point.z)}), view.shift);
    point.x = static_cast<float>(p.x);
    point.z = static_cast<float>(p.z);
    if (!(point.x > field.min.x && point.x < field.max.x && point.z > field.min.y && point.z < field.max.y)) return;
    struct Axis { std::uint32_t a, b; float fraction, weight; };
    const auto axis = [](float at, float lo, float hi, std::uint32_t count) -> Axis {
        const double cell = (static_cast<double>(at) - static_cast<double>(lo)) * count / (static_cast<double>(hi) - static_cast<double>(lo));
        const double centre = std::clamp(cell - 0.5, 0.0, count - 1.0);
        const auto i = static_cast<std::uint32_t>(centre);
        return {i, std::min(i + 1, count - 1), static_cast<float>(centre - i), static_cast<float>(std::min({1.0, 2 * cell, 2 * (count - cell)}))};
    };
    const Axis x = axis(point.x, field.min.x, field.max.x, field.width);
    const Axis z = axis(point.z, field.min.y, field.max.y, field.height);
    const auto blend = [](float a, float b, float t) { return a * (1 - t) + b * t; };
    const auto sample = [&](float FlowCell::*lane) {
        const auto line = [&](std::uint32_t r) {
            const FlowCell* cells = field.cells.data() + r * field.width;
            return blend(cells[x.a].*lane, cells[x.b].*lane, x.fraction);
        };
        return blend(line(z.a), line(z.b), z.fraction);
    };
    const core::Vec3d speed{static_cast<double>(sample(&FlowCell::vx)), 0, static_cast<double>(sample(&FlowCell::vz))};
    const auto current = core::geo::mul(core::geo::transpose(view.to_field), speed);
    velocity.x = blend(velocity.x, static_cast<float>(current.x), x.weight * z.weight);
    velocity.z = blend(velocity.z, static_cast<float>(current.z), x.weight * z.weight);
}

std::vector<detail::WaterRow> detail::water_rows(ecs::World& world) {
    const auto index = indexed_bodies(world);
    std::vector<WaterRow> out;
    for (const auto& row : index->rows)
        if (world.enabled(row.entity)) out.push_back(row);
    return out;
}

struct detail::BodyIndex : BodyRows {
    struct Stamp {
        std::uint64_t structure, assets, flows, water, outline, spline, sweep, corridor, falls, origin, ocean, dry;
        std::uint64_t fields, parent, affine, weather, zones;
        std::shared_ptr<const platform::ResolvedRoot> root;
        bool operator==(const Stamp&) const = default;
    };
    Stamp stamp{};
    struct Step {
        std::uint64_t number, positions, matrices, space;
        std::uint32_t hz;
        bool operator==(const Step&) const = default;
    };
    mutable std::mutex step_mutex;
    mutable Step sampled{};
    mutable std::shared_ptr<const OceanBinding> binding;

    std::shared_ptr<const OceanBinding> at_step(ecs::World& world, std::uint64_t step, std::uint32_t hz) const {
        const std::lock_guard lock(step_mutex);
        const Step now{step,
                       world.writes(ecs::type_id<scene::WorldPosition>()), world.writes(ecs::type_id<scene::LocalToWorld>()),
                       world.writes(ecs::type_id<scene::WorldSpaceConfig>()), hz};
        if (!binding || sampled != now) {
            binding = std::make_shared<OceanBinding>(ocean_at(world, step, hz));
            sampled = now;
            world.arm_writes();
        }
        return binding;
    }
    std::vector<std::pair<ecs::ChunkView, std::uint64_t>> enabled, river_switches;
    std::vector<std::pair<ecs::Entity, bool>> outlets;
    std::vector<std::pair<ecs::ChunkView, std::uint64_t>> poses;
    std::vector<std::pair<ecs::Entity, scene::Mat4>> hanging;
    struct Grid {
        double side = 64;
        std::unordered_map<std::uint64_t, std::vector<std::size_t>> cells;

        static std::uint64_t key(std::int64_t x, std::int64_t z) {
            return (std::uint64_t{static_cast<std::uint32_t>(x)} << 32) | static_cast<std::uint32_t>(z);
        }
        std::int64_t cell(double x) const {
            return static_cast<std::int64_t>(std::clamp(std::floor(x / side), -2147483648.0, 2147483647.0));
        }
    };
    std::vector<Grid> grids;

    void insert(ecs::World& world, std::size_t k) {
        const auto& row = rows[k];
        if (row.water.kind != WaterKind::River) { lakes.push_back(k); return; }
        const auto* curve = world.get_read<spline::Spline>(row.entity);
        const auto* sweep = world.get_read<spline::SplineSweep>(row.entity);
        by_id.emplace(row.entity.id(), rivers.size());
        RiverBox& box = rivers.emplace_back();
        box.row = k;
        if (curve) box.curve = spline::spline_hash(*curve);
        if (sweep) box.sweep = spline::sweep_hash(*sweep);
        box.mesh = core::xxh64(&row.transform, sizeof row.transform, box.curve) ^ box.sweep;
        if (row.falls) box.mesh = core::xxh64(&row.falls->ribbon, sizeof row.falls->ribbon, box.mesh);
        if (row.sheet.data) {
            box.mesh = core::hash_combine(box.mesh, row.sheet.data->generation);
            box.mesh = core::xxh64(&row.sheet.shift, sizeof row.sheet.shift, box.mesh);
            box.mesh = core::xxh64(&row.sheet.to_field, sizeof row.sheet.to_field, box.mesh);
        }
        double x0 = 1e300, x1 = -1e300, y0 = 1e300, y1 = -1e300, z0 = 1e300, z1 = -1e300;
        const auto grow = [&](V3 p) {
            x0 = std::min(x0, p.x); x1 = std::max(x1, p.x);
            y0 = std::min(y0, p.y); y1 = std::max(y1, p.y);
            z0 = std::min(z0, p.z); z1 = std::max(z1, p.z);
        };
        double pad = 1;
        if (row.sheet.data) {
            const auto back = core::geo::transpose(row.sheet.to_field);
            for (const auto& band : row.sheet.data->field.sheet)
                for (Vec3 v : {band.left, band.right})
                    grow(core::geo::mul(back, vsub({double(v.x), double(v.y), double(v.z)}, row.sheet.shift)));
        } else {
            const auto* table = curve && sweep ? spline::frames_of(world, row.entity) : nullptr;
            if (!table || table->frames.size() < 2) return;
            const auto& t = row.transform;
            const auto frame = [&](const spline::Frame& f) {
                const auto p = f.position;
                const Vec3 v = add(t.position, rotate(t.rotation, to_f({p.x * double(t.scale.x), p.y * double(t.scale.y), p.z * double(t.scale.z)})));
                grow({double(v.x), double(v.y), double(v.z)});
            };
            if (row.falls) for (const auto& ring : row.falls->rings) frame(ring.frame);
            else for (const auto& f : table->frames) frame(f);
            double lo = 1e300, hi = -1e300, lift = 0, width = 0;
            for (const auto& v : sweep->profile) {
                lo = std::min(lo, double(v.x)); hi = std::max(hi, double(v.x));
                lift = std::max(lift, std::fabs(double(v.y)));
            }
            if (sweep->profile.empty()) { lo = -2; hi = 2; }
            for (float w : sweep->widths) width = std::max(width, double(w));
            const double reach = std::max(std::fabs(lo), std::fabs(hi)) * (hi > lo ? std::max(1.0, width / (hi - lo)) : 1);
            pad += (reach + lift + std::fabs(double(row.water.depth))) * double(std::max({std::fabs(t.scale.x), std::fabs(t.scale.y), std::fabs(t.scale.z)}));
        }
        if (x1 < x0 || z1 < z0 || !std::isfinite(x0 + x1 + z0 + z1 + pad)) return;
        // A wide sheet uses coarser cells, so no rectangle fills more than 17 by 17 cells.
        double side = 64;
        while (std::max(x1 - x0, z1 - z0) + 2 * pad > 16 * side) side *= 2;
        auto it = std::ranges::find(grids, side, &Grid::side);
        Grid& grid = it == grids.end() ? grids.emplace_back(Grid{side, {}}) : *it;
        for (auto z = grid.cell(z0 - pad); z <= grid.cell(z1 + pad); ++z)
            for (auto x = grid.cell(x0 - pad); x <= grid.cell(x1 + pad); ++x)
                grid.cells[Grid::key(x, z)].push_back(k);
        // A view also needs the bank film, a submerged lens and the fall's flight and pool.
        pad += 1;
        if (row.sheet.data) y0 -= std::fabs(double(row.water.depth));
        if (row.falls) for (const auto& fall : row.falls->falls) {
            grow(fall.edge);
            grow(fall.landing);
            pad = std::max(pad, 64 + std::max(fall.width, fall.width_foot));
            for (const auto& step : fall.path) {
                grow(step.position);
                pad = std::max(pad, 64 + step.width);
            }
        }
        box.lo = to_f({x0 - pad, y0 - pad, z0 - pad});
        box.hi = to_f({x1 + pad, y1 + pad, z1 + pad});
    }

    template<class Visit> void each(Vec3 p, const Visit& visit) const {
        for (auto k : lakes) visit(k);
        if (!std::isfinite(p.x) || !std::isfinite(p.z)) return;
        for (const Grid& grid : grids) {
            const auto it = grid.cells.find(Grid::key(grid.cell(double(p.x)), grid.cell(double(p.z))));
            if (it != grid.cells.end()) for (auto k : it->second) visit(k);
        }
    }
};

namespace {
using detail::BodyIndex;

std::shared_ptr<const BodyIndex> bodies(ecs::World& world, bool view = false) {
    auto& cache = detail::body_cache(world);
    const std::lock_guard lock(cache.mutex);
    const BodyIndex::Stamp stamp{world.structure(), water_asset_revision(), cache.flows.load(),
        world.writes(ecs::type_id<Water>()), world.writes(ecs::type_id<LakeOutline>()),
        world.writes(ecs::type_id<spline::Spline>()), world.writes(ecs::type_id<spline::SplineSweep>()),
        world.writes(ecs::type_id<spline::SplineCorridor>()), world.writes(ecs::type_id<WaterFall>()),
        world.writes(ecs::type_id<scene::SceneOrigin>()), world.writes(ecs::type_id<Ocean>()), world.writes(ecs::type_id<WaterExcluder>()),
        dry_field_revision(), world.writes(ecs::type_id<ecs::Parent>()), world.writes(ecs::type_id<scene::AffineTransform>()),
        world.writes(ecs::type_id<weather::Weather>()), world.writes(ecs::type_id<weather::WeatherZone>()), scene::project_root_of(world)};
    const auto pose = world.writes(ecs::type_id<scene::Transform>());
    const auto unchanged = [](const auto& r) { return r.first.enabled_stamp() == r.second; };
    // a pointer taken before the last arm writes without a count (manual 06, "Write counts"): a view compares the bodies themselves
    const auto kept = [&](const detail::WaterRow& r) {
        const auto* w = world.get_read<Water>(r.entity);
        const auto* t = world.get_read<scene::Transform>(r.entity);
        return w && t && std::memcmp(w, &r.water, sizeof *w) == 0 && std::memcmp(t, &r.transform, sizeof *t) == 0;
    };
    if (cache.index && cache.index->stamp == stamp && std::ranges::all_of(cache.index->enabled, unchanged) &&
        (!view || std::ranges::all_of(cache.index->rows, kept)) &&
        (!view || std::ranges::all_of(cache.index->river_switches, unchanged)) &&
        std::ranges::all_of(cache.index->outlets, [&](const auto& r) { return world.enabled(r.first) == r.second; })) {
        if (cache.pose == pose) return cache.index;
        const auto moved = [](const auto& p) { return p.first.write_stamp(ecs::type_id<scene::Transform>()) != p.second; };
        const auto carried = [&](const auto& p) {
            const auto pose_now = scene::world_matrix(world, p.first);
            return !std::equal(std::begin(pose_now.m), std::end(pose_now.m), std::begin(p.second.m));
        };
        if (std::ranges::none_of(cache.index->poses, moved) && std::ranges::none_of(cache.index->hanging, carried)) {
            world.arm_writes();
            cache.pose = pose;
            return cache.index;
        }
    }
    JAGE_PROFILE_ZONE("water.body-index", "water");
    auto index = std::make_shared<BodyIndex>();
    index->stamp = stamp;
    cache.pose = pose;
    world.arm_writes();
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Water>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, true});
    for (const auto& v : q.chunks()) {
        index->poses.emplace_back(ecs::ChunkView{v.archetype, v.chunk_index, v.count}, v.write_stamp(ecs::type_id<scene::Transform>()));
        // An ordinary river checks its bit at the point. Only ripple neighbours need every switch.
        bool lake = false;
        const auto waters = v.get_read<Water>();
        const auto ts = v.get_read<scene::Transform>();
        const bool outlines = v.archetype->has(ecs::type_id<LakeOutline>());
        for (std::uint32_t r = 0; r < v.count; ++r) {
            const auto entity = v.entities()[r];
            if (waters[r].kind != WaterKind::River) {
                lake = true;
                if (!v.enabled(r)) continue;
            }
            index->rows.push_back({entity, waters[r], ts[r]});
            if (outlines && waters[r].kind == WaterKind::Lake) index->rows.back().outline = lake_shape_of(world, v, r, ts[r].scale);
        }
        auto& switches = lake ? index->enabled : index->river_switches;
        switches.emplace_back(index->poses.back().first, v.enabled_stamp());
    }
    for (const auto type : {ecs::type_id<Ocean>(), ecs::type_id<WaterExcluder>(), ecs::type_id<weather::Weather>(), ecs::type_id<weather::WeatherZone>()}) {
        ecs::Query other(world, ecs::QueryDesc{{type}, {}, {}, {}, true});
        for (const auto& v : other.chunks()) {
            index->poses.emplace_back(ecs::ChunkView{v.archetype, v.chunk_index, v.count}, v.write_stamp(ecs::type_id<scene::Transform>()));
            index->enabled.emplace_back(index->poses.back().first, v.enabled_stamp());
            for (std::uint32_t i = 0; i < v.count; ++i) {
                const auto e = v.entities()[i];
                if (world.has<ecs::Parent>(e)) index->hanging.emplace_back(e, scene::world_matrix(world, e));
            }
        }
    }
    detail::read_flows(world, index->rows);
    for (const auto& row : index->rows)
        if (row.sheet.data && row.sheet.data->field.outlet == RiverOutlet::Sea)
            index->outlets.emplace_back(row.entity, world.enabled(row.entity));
    index->channels = detail::sea_channels(world, index->rows);
    detail::read_falls(world, index->rows);
    for (std::size_t i = 0; i < index->rows.size(); ++i) index->insert(world, i);
    cache.index = index;
    return index;
}
using detail::apply_current;
using detail::water_rows;
using detail::WaterRow;

// the shore surf's lift at one point of a body
SurfLift surf_at(ecs::World& world, ecs::Entity body, const SurfShape& shape, float level, const std::shared_ptr<const DryVolumes>& dry, double seconds, double x, double z) {
    if (!shape.present()) return {};
    const SurfTiles tiles = surf_tiles(world, body, shape, level, dry, std::span<const double>(&x, 1), std::span<const double>(&z, 1));
    return surf_lift(tiles.of[0].get(), shape, surf_seconds(world, seconds), x, z, true);
}
// a surface with the lift on it: its slope added to the normal's
Vec3 lifted_normal(Vec3 n, const SurfLift& lift) {
    const double y = std::max(static_cast<double>(n.y), 1e-6);
    return to_f(vnorm({static_cast<double>(n.x) / y - lift.slope_x, 1.0, static_cast<double>(n.z) / y - lift.slope_z}));
}

// a level lake's still water at a point over or in it, or up to `under` metres below its floor
bool in_lake(const WaterRow& row, Vec3 p, float under, float& still) {
    const auto& w = row.water;
    const auto& t = row.transform;
    const Vec3 local = rotate(conjugate(t.rotation), sub(p, t.position));
    const Vec3 half{w.size.x * 0.5f * t.scale.x, w.size.y * 0.5f * t.scale.y, w.size.z * 0.5f * t.scale.z};
    if (local.y < -half.y - under) return false;
    if (row.outline) {
        if (!row.outline->covers(double(local.x) / double(t.scale.x), double(local.z) / double(t.scale.z))) return false;
    } else if (std::fabs(local.x) > half.x || std::fabs(local.z) > half.z) return false;
    still = add(t.position, rotate(t.rotation, {0, half.y, 0})).y;
    return true;
}
bool has_surf(const WaterRow& row) { return row.water.kind != WaterKind::River && row.water.surf_height > 0 && row.transform.rotation.x == 0 && row.transform.rotation.z == 0; }

// `surf(k, still)`: the shore surf's lift of lake `k` of the rows at the point
template <class Surf> bool sample_bodies(ecs::World& world, std::span<const WaterRow> rows, Vec3 point, float under, const Surf& surf, SurfaceSample& out,
                                         const BodyIndex* index, const DryVolumes* dry = nullptr, ecs::Entity own = {}, bool* blocked = nullptr,
                                         float within = std::numeric_limits<float>::infinity(), const V3* rain = nullptr) {
    bool found = false, in_river = false;
    SurfaceSample river;
    const auto higher = [](float h, ecs::Entity e, const SurfaceSample& other) {
        return h > other.height || (h == other.height && e.id() < other.surface.id());
    };
    const auto visit = [&](std::size_t k) {
        const WaterRow& row = rows[k];
        const Water& w = row.water;
        const scene::Transform& t = row.transform;
        const ecs::Entity e = row.entity;
        if (w.kind == WaterKind::River) {
            if (!world.enabled(e)) return;
            ++t_rivers_tested;
            SurfaceSample hit;
            if (!(row.sheet.data ? sample_sheet(row, point, hit) : sample_river(world, row, point, hit))) return;
            if (std::fabs(hit.height - point.y) > within) return;
            if (dry && dry->excludes(point, hit.height, hit.height, true, own)) {
                if (blocked) *blocked = true;
                return;
            }
            if (in_river) {
                const bool above = hit.height >= point.y, was_above = river.height >= point.y;
                if (above && was_above && hit.height != river.height) {
                    if (hit.height > river.height) return;
                } else if (!higher(hit.height, e, river)) return;
            }
            river = hit;
            apply_current(row, point, river.velocity);
            in_river = true;
            return;
        }
        Vec3 p = point;
        if (rain) {
            const float top = add(t.position, rotate(t.rotation, {0, w.size.y * 0.5f * t.scale.y, 0})).y;
            p = to_f(vadd({double(point.x), double(point.y), double(point.z)}, vmul(*rain, double(top) - double(point.y))));
        }
        float still = 0;
        if (!in_lake(row, p, under, still) || std::fabs(still - p.y) > within) return;
        const SurfLift lift = has_surf(row) ? surf(k, still) : SurfLift{};
        const float top = still + static_cast<float>(lift.height);
        if (dry && dry->excludes(p, still, top, true, own)) {
            if (blocked) *blocked = true;
            return;
        }
        if (found && !higher(top, e, out)) return;
        out.height = top;
        out.normal = rotate(t.rotation, {0, 1, 0});
        if (lift.slope_x != 0 || lift.slope_z != 0) out.normal = lifted_normal(out.normal, lift);
        out.velocity = rotate(t.rotation, {w.flow.x, 0, w.flow.y});
        apply_current(row, p, out.velocity);
        out.velocity.y += static_cast<float>(lift.rate);
        out.surface = e;
        found = true;
    };
    if (index) index->each(point, visit);
    else for (std::size_t k = 0; k < rows.size(); ++k) visit(k);
    if (in_river && (!found || higher(river.height, river.surface, out))) out = river;
    return found || in_river;
}
}  // namespace

std::shared_ptr<const detail::BodyRows> detail::indexed_bodies(ecs::World& world, bool view) { return bodies(world, view); }

std::uint64_t detail::rivers_tested() noexcept { return t_rivers_tested; }
std::uint64_t detail::sheet_bands_tested() noexcept { return t_bands_tested; }
void detail::skip_sheet_reaches(bool on) noexcept { t_skip_reaches = on; }

void detail::lift_onto_bodies(ecs::World& world, const core::Vec3d& fall, std::span<core::Vec3d> points, std::span<std::uint8_t> lifted) {
    const auto index = water::bodies(world);
    if (index->rows.empty()) return;
    const auto dry = world.writes(ecs::type_id<WaterExcluder>()) != 0 ? dry_volumes(world) : nullptr;
    const double down = std::max(-fall.y, 1e-3);
    const V3 back{-fall.x / down, 1, -fall.z / down};
    for (std::size_t i = 0; i < points.size(); ++i) {
        SurfaceSample hit;
        if (!sample_bodies(world, index->rows, to_f(points[i]), 0.01f, [](std::size_t, float) { return SurfLift{}; },
                           hit, index.get(), dry.get(), {}, nullptr, std::numeric_limits<float>::infinity(), &back)) continue;
        if (double(hit.height) <= points[i].y) continue;
        const double s = (double(hit.height) - points[i].y) / down;
        points[i] = {points[i].x - fall.x * s, double(hit.height), points[i].z - fall.z * s};
        lifted[i] = 1;
    }
}

bool wake_flow(ecs::World& world, const OceanBinding& ocean, Vec3 point, ecs::Entity own, schema::Vec2& current) {
    const auto index = water::bodies(world);
    SurfaceSample body;
    bool blocked = false;
    if (sample_bodies(world, index->rows, point, kFloorSlack, [](std::size_t, float) { return SurfLift{}; }, body, index.get(), ocean.dry.get(), own, &blocked)) {
        current = {body.velocity.x, body.velocity.z};
        return true;
    }
    if (blocked || (ocean.dry && (ocean.dry->sea_dry({point.x, ocean.level, point.z}, ocean.level, own) ||
                                   ocean.dry->excludes(point, point.y, point.y, true, own)))) return false;
    return ocean.present || index->grids.empty();
}

bool detail::sample_rows(ecs::World& world, std::span<const WaterRow> rows, Vec3 point, float within, SurfaceSample& out) {
    return sample_bodies(world, rows, point, kFloorSlack, [](std::size_t, float) { return SurfLift{}; }, out, nullptr, nullptr, {}, nullptr, within);
}

detail::Neighbours detail::read_neighbours(ecs::World& world) {
    constexpr float kFar = std::numeric_limits<float>::infinity();
    Neighbours out;
    out.key = world.id();
    const auto index = indexed_bodies(world);
    out.owner = index;
    out.bodies.reserve(index->rows.size());
    for (const auto& row : index->rows) {
        if (!world.enabled(row.entity)) continue;
        const auto& w = row.water;
        const auto& t = row.transform;
        Neighbours::Body b{row.entity, &w, &t, {-kFar, -kFar}, {kFar, kFar}, 0};
        const float shape[7] = {static_cast<float>(static_cast<int>(w.kind)), w.size.x, w.size.y, w.size.z, w.depth, drawn_ripple_scale(w.ripple_scale), drawn_ripple_strength(w.ripple_strength)};
        b.key = core::xxh64(shape, sizeof shape, core::xxh64(&t, sizeof t, b.entity.id()));
        if (w.kind == WaterKind::River) {
            const auto it = index->by_id.find(b.entity.id());
            if (it == index->by_id.end()) continue;
            const auto& box = index->rivers[it->second];
            b.key = core::hash_combine(b.key, box.mesh);
            b.falls = row.falls;
            b.sheet = row.sheet;
            b.lo[0] = box.lo.x; b.lo[1] = box.lo.z;
            b.hi[0] = box.hi.x; b.hi[1] = box.hi.z;
        } else if (row.outline) {
            b.outline = row.outline;
            b.key = core::hash_combine(b.key, b.outline->key);
        } else if (t.rotation.x == 0 && t.rotation.z == 0) {
            // the box turned about y, wider by the half metre its own sides ask at and a metre for the rounding of far positions
            const float hx = std::fabs(w.size.x * 0.5f * t.scale.x) + 1.5f, hz = std::fabs(w.size.z * 0.5f * t.scale.z) + 1.5f;
            const Vec3 ax = rotate(t.rotation, {1, 0, 0}), az = rotate(t.rotation, {0, 0, 1});
            const float ex = std::fabs(ax.x) * hx + std::fabs(az.x) * hz, ez = std::fabs(ax.z) * hx + std::fabs(az.z) * hz;
            const float box[4] = {t.position.x - ex, t.position.z - ez, t.position.x + ex, t.position.z + ez};
            if (std::isfinite(box[0]) && std::isfinite(box[1]) && std::isfinite(box[2]) && std::isfinite(box[3])) { b.lo[0] = box[0]; b.lo[1] = box[1]; b.hi[0] = box[2]; b.hi[1] = box[3]; }
        }
        out.bodies.push_back(b);
    }
    for (const Neighbours::Body& b : out.bodies) out.key += b.key;
    return out;
}

namespace {
bool meets(const detail::Neighbours::Body& a, const detail::Neighbours::Body& b) { return a.lo[0] <= b.hi[0] && b.lo[0] <= a.hi[0] && a.lo[1] <= b.hi[1] && b.lo[1] <= a.hi[1]; }
}  // namespace

std::uint64_t detail::Neighbours::beside_key(const Body& self) const {
    std::uint64_t h = self.entity.id();
    for (const Body& b : bodies) if (meets(self, b)) h += b.key;
    return h;
}

std::vector<detail::WaterRow> detail::Neighbours::beside(const Body& self) const {
    std::vector<WaterRow> rows;
    for (const Body& b : bodies) {
        if (!meets(self, b)) continue;
        rows.push_back({b.entity, *b.water, *b.transform});
        rows.back().falls = b.falls;
        rows.back().outline = b.outline;
        rows.back().sheet = b.sheet;
    }
    return rows;
}

namespace {
// a scene point and its place in the coordinates the sea is sampled in
bool sample_at(ecs::World& world, const OceanBinding& ocean, const V3& sea, Vec3 point, double seconds, float under, SurfaceSample& out) {
    bool found = false;
    if (ocean.present && ocean.sampler && !(ocean.dry && ocean.dry->sea_dry(point, ocean.level))) {
        std::shared_ptr<const std::vector<double>> phases[kMaxSeas];
        const auto count = std::min(ocean.samplers.size(), kMaxSeas);
        for (std::size_t i = 0; i < count; ++i) if (ocean.samplers[i]) phases[i] = ocean.samplers[i]->phase_at(seconds);
        OceanSample s = sample_sea(ocean, {phases, count}, sea.x, sea.z);
        if (ocean.surf && ocean.surf_bound > 0) {
            const SurfLift lift = surf_at(world, ocean.entity, surf_shape(*world.get_read<Ocean>(ocean.entity), ocean), ocean.level, ocean.dry, seconds, static_cast<double>(point.x), static_cast<double>(point.z));
            s.height += static_cast<float>(lift.height);
            s.velocity.y += static_cast<float>(lift.rate);
            if (lift.slope_x != 0 || lift.slope_z != 0) s.normal = lifted_normal(s.normal, lift);
        }
        if (!sea_kept_out(ocean, point, ocean.level + s.height)) {
            out.height = ocean.level + s.height;
            out.normal = s.normal;
            out.velocity = s.velocity;
            out.surface = ocean.entity;
            found = true;
        }
    }
    SurfaceSample body;
    const auto index = water::bodies(world);
    const auto& rows = index->rows;
    const auto surf = [&](std::size_t k, float still) {
        if (!ocean.surf) return SurfLift{};
        return surf_at(world, rows[k].entity, surf_shape(rows[k].water, ocean, still), still, nullptr, seconds, static_cast<double>(point.x), static_cast<double>(point.z));
    };
    if (sample_bodies(world, rows, point, under, surf, body, index.get(), ocean.dry.get()) && (!found || body.height >= out.height)) { out = body; found = true; }
    return found;
}
}  // namespace

bool sample_surface(ecs::World& world, const OceanBinding& ocean, Vec3 point, double seconds, SurfaceSample& out) { return sample_surface_in(world, ocean, point, seconds, kFloorSlack, out); }

bool sample_surface_in(ecs::World& world, const OceanBinding& ocean, Vec3 point, double seconds, float under, SurfaceSample& out) {
    // a Flat world's sea lies in world coordinates, elsewhere in the scene's
    const scene::SceneOrigin* so = scene::find_scene_origin(world);
    const V3 sea = so != nullptr && so->space == scene::WorldSpace::Flat ? scene::to_world(*so, point) : V3{static_cast<double>(point.x), static_cast<double>(point.y), static_cast<double>(point.z)};
    return sample_at(world, ocean, sea, point, seconds, under, out);
}

bool sample_surface_world(ecs::World& world, const OceanBinding& ocean, const schema::Vec3d& point, double seconds, SurfaceSample& out) {
    const scene::SceneOrigin* so = scene::find_scene_origin(world);
    const V3 sea = so != nullptr && so->space == scene::WorldSpace::Geodetic ? core::geo::to_local(core::geo::enu_frame_at(so->ecef), point) : V3{point.x, point.y, point.z};
    const Vec3 local = so != nullptr ? scene::to_local(*so, point) : Vec3{static_cast<float>(point.x), static_cast<float>(point.y), static_cast<float>(point.z)};
    return sample_at(world, ocean, sea, local, seconds, kFloorSlack, out);
}

namespace {
template<class Sample> bool at_step(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, const Sample& sample) {
    sim::Clock clock;
    clock.base_hz = std::max<std::uint32_t>(1, base_hz);
    const double seconds = static_cast<double>(clock.elapsed_ns(step)) / static_cast<double>(sim::kNanosecondsPerSecond);
    if (world.writes(ecs::type_id<Water>()) && (world.writes(ecs::type_id<Ocean>()) || world.writes(ecs::type_id<WaterExcluder>()))) {
        const auto index = bodies(world);
        if (!index->grids.empty()) return sample(*index->at_step(world, step, base_hz), seconds);
    }
    return sample(ocean_at(world, step, base_hz), seconds);
}
}  // namespace

bool sample_water(ecs::World& world, Vec3 point, std::uint64_t step, std::uint32_t base_hz, SurfaceSample& out) {
    return at_step(world, step, base_hz, [&](const OceanBinding& ocean, double seconds) { return sample_surface(world, ocean, point, seconds, out); });
}

bool sample_water_world(ecs::World& world, const schema::Vec3d& point, std::uint64_t step, std::uint32_t base_hz, SurfaceSample& out) {
    return at_step(world, step, base_hz, [&](const OceanBinding& ocean, double seconds) { return sample_surface_world(world, ocean, point, seconds, out); });
}

namespace {
// a sea at a point between its stairs, with the two stairs after its lower one (what a prefetch builds)
struct SeaSource { SeaState lower, upper; float fraction = 0; double share = 0; SeaState ahead[2]; };

SeaSource stair_source(const Ocean& ocean, const SeaState& lower, const weather::Stairs& st, double share) {
    return {lower, sea_state(ocean, st.upper), st.fraction, share, {sea_state(ocean, st.ahead[0]), sea_state(ocean, st.ahead[1])}};
}

// every sea with a share at the point in sea_weights' order; `reach` adds the zones that many metres outside with no share
std::vector<SeaSource> sea_sources(ecs::World& world, const OceanBinding& b, const Ocean& ocean, const weather::Weather* w, std::uint64_t step, std::uint32_t base_hz, double x, double z, double reach) {
    const double y = static_cast<double>(b.level) + b.scene_zero.y;
    std::vector<SeaSource> sources;
    if (w != nullptr) sources.push_back(stair_source(ocean, b.state, weather::resolve_stairs(*w, step, base_hz), 1.0));
    else sources.push_back({b.state, b.state, 0.0f, 1.0, {b.state, b.state}});
    for (std::size_t i = 0; i < b.zones.size(); ++i) {
        const double share = weather::zone_weight(b.zones[i], x, y, z);
        if (!(share > 0) && !(reach > 0 && weather::zone_distance(b.zones[i], x, y, z) <= reach)) continue;
        for (SeaSource& s : sources) s.share *= 1.0 - share;
        const SeaState& lower = b.seas[std::min<std::size_t>(b.zone_sea[i], b.seas.size() - 1)];
        const weather::WeatherZone* zone = world.get_read<weather::WeatherZone>(b.zones[i].entity);
        // a zone past kMaxSeas reads the world's sea, as ocean_at maps it
        if (w == nullptr || zone == nullptr || !(lower == sea_state(ocean, b.zones[i].weather))) {
            SeaSource s = sources[0];
            s.share = share;
            sources.push_back(s);
            continue;
        }
        sources.push_back(stair_source(ocean, lower, weather::zone_stairs(*zone, *w, step, base_hz), share));
    }
    return sources;
}
}  // namespace

void prefetch_sea_point(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, Vec3 position, double reach) {
    const OceanBinding b = ocean_at(world, step, base_hz, false);
    const Ocean* ocean = b.present ? world.get_read<Ocean>(b.entity) : nullptr;
    if (ocean == nullptr) return;
    const scene::SceneOrigin* so = scene::find_scene_origin(world);
    const schema::Vec3d wp = (so != nullptr && so->space == scene::WorldSpace::Flat) ? scene::to_world(*so, position)
                                                                                      : schema::Vec3d{static_cast<double>(position.x), static_cast<double>(position.y), static_cast<double>(position.z)};
    const weather::Weather* w = ocean->weather == WeatherLink::Follow ? weather::find_weather(world) : nullptr;
    for (const SeaSource& s : sea_sources(world, b, *ocean, w, step, base_hz, wp.x, wp.z, reach))
        for (const SeaState* st : {&s.lower, &s.upper, &s.ahead[0], &s.ahead[1]}) prefetch_sampler(*st);
}

SeaPoint sea_point(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, Vec3 position) {
    SeaPoint out;
    const OceanBinding b = ocean_at(world, step, base_hz, false);
    const Ocean* ocean = b.present ? world.get_read<Ocean>(b.entity) : nullptr;
    if (ocean == nullptr) return out;
    out.present = true;
    const weather::Weather* w = ocean->weather == WeatherLink::Follow ? weather::find_weather(world) : nullptr;
    const scene::SceneOrigin* so = scene::find_scene_origin(world);
    const schema::Vec3d wp = (so != nullptr && so->space == scene::WorldSpace::Flat) ? scene::to_world(*so, position)
                                                                                      : schema::Vec3d{static_cast<double>(position.x), static_cast<double>(position.y), static_cast<double>(position.z)};
    const double x = wp.x, y = static_cast<double>(b.level), z = wp.z;
    // the sea state the weather resolved continuously at the point on the sea level makes, as a zone's border mixes it
    const SeaState here = w != nullptr ? sea_state(*ocean, weather::resolve_sky(world, step, base_hz, Vec3{position.x, b.level, position.z})) : sea_state(*ocean);
    out.significant_wave_height = growth_law_wave_height(here);
    out.whitecaps = whitecap_share(here.wind_speed);
    const std::vector<SeaSource> sources = sea_sources(world, b, *ocean, w, step, base_hz, x, z, 0);
    sim::Clock clock;
    clock.base_hz = std::max<std::uint32_t>(1, base_hz);
    const double seconds = static_cast<double>(clock.elapsed_ns(step)) / static_cast<double>(sim::kNanosecondsPerSecond);
    const auto height = [&](const SeaState& s) {
        const std::shared_ptr<const Sampler> sampler = sampler_for(s);
        ++out.seas;
        return static_cast<double>(sampler->sample(*sampler->phase_at(seconds), x, z).height);
    };
    double h = 0;
    for (const SeaSource& s : sources) {
        if (!(s.share > 0)) continue;
        double hs = height(s.lower);
        if (s.fraction > 0) hs += (height(s.upper) - hs) * static_cast<double>(s.fraction);
        h += s.share * hs;
    }
    h += surf_at(world, b.entity, surf_shape(*ocean, b), b.level, b.dry, seconds, static_cast<double>(position.x), static_cast<double>(position.z)).height;
    out.surface = static_cast<float>(y + h);
    out.dry = sea_kept_out(b, position, out.surface);
    return out;
}

namespace {
// a floating body of a step: its pose and physics state as the step starts, its points' range in the step's point list and in the
// sampled points; dry: every point's sphere above the crest bound (crest_bound)
struct Floating { ecs::Entity entity; scene::Transform transform; physics::BodyStateWorld state; std::size_t first = 0, count = 0, sampled = 0; bool dry = false; };
// the points a job samples at least: a few groups of the sampler's lanes
constexpr std::size_t kPointsPerJob = 16;
// the crest bound in significant wave heights: 12 standard deviations of the height (Hs is four)
constexpr float kCrestHs = 3;
}  // namespace

float crest_bound(const OceanBinding& ocean) {
    if (!ocean.present || !ocean.sampler) return 0;
    float hs = ocean.sampler->significant_wave_height();
    for (const std::shared_ptr<const Sampler>& s : ocean.samplers) if (s) hs = std::max(hs, s->significant_wave_height());
    return kCrestHs * hs + ocean.surf_bound;
}

void buoyancy_short_path(bool on) noexcept { g_short_path.store(on, std::memory_order_relaxed); }

void apply_buoyancy(ecs::World& world, std::uint64_t step, std::uint32_t base_hz, double seconds, float dt) {
    (void)dt;
    JAGE_PROFILE_ZONE("water.buoyancy", "water");
    const std::int64_t t0 = platform::monotonic_ns();
    std::vector<ecs::Entity> bodies;
    {
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Buoyant>(), ecs::type_id<physics::RigidBody>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks())
            for (std::uint32_t r = 0; r < v.count; ++r)
                if (v.enabled(r)) bodies.push_back(v.entities()[r]);
    }
    if (bodies.empty()) return;
    std::sort(bodies.begin(), bodies.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
    const OceanBinding ocean = ocean_at(world, step, base_hz);
    const bool has_sea = ocean.present && ocean.sampler;
    // a point whose sphere is above the crest bound is dry whatever the sea does there
    const double dry_above = static_cast<double>(ocean.level) + static_cast<double>(crest_bound(ocean));
    const bool short_path = has_sea && g_short_path.load(std::memory_order_relaxed);
    const scene::SceneOrigin* so = scene::find_scene_origin(world);
    const bool flat = scene::world_space(world) == scene::WorldSpace::Flat, flat_origin = flat && so != nullptr;
    // the floating bodies in entity order and every point of theirs in the sea's coordinates: a Flat world's own, the scene's elsewhere;
    // a dry body's points skip the sampler
    std::vector<Floating> floating;
    std::vector<V3> at_sea;
    std::vector<Vec3> at_local;
    std::vector<double> xs, zs;            // the sampled points in the sea's coordinates
    std::vector<double> scene_xs, scene_zs;  // and in the scene's, filled where they differ
    for (const ecs::Entity e : bodies) {
        const Buoyant& b = *world.get_read<Buoyant>(e);
        const scene::Transform t = *world.get_read<scene::Transform>(e);
        physics::BodyStateWorld st = physics::body_state_world(world, e);
        if (!flat) {
            const physics::BodyState l = physics::body_state(world, e);
            st.rotation = l.rotation;
            st.angular_velocity = l.angular_velocity;
        }
        if (!st.exists || st.motion != physics::MotionType::Dynamic || b.points.empty()) { world.get<Buoyant>(e)->submerged = 0; continue; }
        const scene::WorldPosition* wp = flat ? world.get_read<scene::WorldPosition>(e) : nullptr;
        const V3 body_pos = wp != nullptr ? V3{wp->ecef.x, wp->ecef.y, wp->ecef.z} : (flat_origin ? scene::to_world(*so, t.position) : V3{static_cast<double>(t.position.x), static_cast<double>(t.position.y), static_cast<double>(t.position.z)});
        const schema::Quat body_rot = st.rotation;
        Floating fl{e, t, st, at_sea.size(), b.points.size(), xs.size(), short_path};
        for (const BuoyancyPoint& bp : b.points) {
            const Vec3 off = rotate(body_rot, bp.position);
            const V3 pw{body_pos.x + static_cast<double>(off.x), body_pos.y + static_cast<double>(off.y), body_pos.z + static_cast<double>(off.z)};
            at_sea.push_back(pw);
            at_local.push_back(flat_origin ? scene::to_local(*so, pw) : Vec3{static_cast<float>(pw.x), static_cast<float>(pw.y), static_cast<float>(pw.z)});
            fl.dry = fl.dry && pw.y - ocean.scene_zero.y - static_cast<double>(std::max(0.01f, bp.radius)) > dry_above;
        }
        if (has_sea && !fl.dry)
            for (std::size_t i = fl.first; i < at_sea.size(); ++i) {
                xs.push_back(at_sea[i].x);
                zs.push_back(at_sea[i].z);
                if (!flat_origin) continue;
                scene_xs.push_back(static_cast<double>(at_local[i].x));
                scene_zs.push_back(static_cast<double>(at_local[i].z));
            }
        floating.push_back(fl);
    }
    const std::vector<std::shared_ptr<const std::vector<double>>> phases = !xs.empty() ? sea_phases(ocean, seconds) : std::vector<std::shared_ptr<const std::vector<double>>>{};
    const std::int64_t t1 = platform::monotonic_ns();
    // every point through the sampler at once, split over the workers (a point's bits do not depend on the split), then the lakes and
    // rivers over the same points
    std::vector<OceanSample> sea(xs.size());
    SurfShape surf;
    SurfTiles shore;
    const double surf_clock = surf_seconds(world, seconds);
    const std::span<const double> shore_x = flat_origin ? scene_xs : xs, shore_z = flat_origin ? scene_zs : zs;
    if (!xs.empty() && ocean.surf_bound > 0) {
        surf = surf_shape(*world.get_read<Ocean>(ocean.entity), ocean);
        shore = surf_tiles(world, ocean.entity, surf, ocean.level, ocean.dry, shore_x, shore_z);
    }
    if (!xs.empty()) {
        const auto run = [&](std::size_t b, std::size_t e) {
            sample_sea_many(ocean, phases, std::span<const double>(xs).subspan(b, e - b), std::span<const double>(zs).subspan(b, e - b), std::span<OceanSample>(sea).subspan(b, e - b));
            for (std::size_t i = b; i < e && !shore.of.empty(); ++i) {
                const SurfLift lift = surf_lift(shore.of[i].get(), surf, surf_clock, shore_x[i], shore_z[i], false);
                sea[i].height += static_cast<float>(lift.height);
                sea[i].velocity.y += static_cast<float>(lift.rate);
            }
        };
        if (jobs::started() && jobs::worker_count() > 1 && xs.size() >= 2 * kPointsPerJob) {
            jobs::Counter done;
            jobs::parallel_for(jobs::ParallelForDesc{"water.buoyancy.points", "water", xs.size(), kPointsPerJob, run, &done, nullptr, false});
            jobs::wait(done);
        } else {
            run(0, xs.size());
        }
    }
    const auto index = water::bodies(world);
    const auto& rows = index->rows;
    std::vector<SurfaceSample> lake(rows.empty() ? 0 : at_local.size());
    std::vector<std::uint8_t> in_water(lake.size(), 0);
    // each surf lake's points found together, their lifts kept by point
    std::vector<std::vector<SurfLift>> lifts(rows.size());
    for (std::size_t k : index->lakes) {
        if (!has_surf(rows[k])) continue;
        std::vector<std::size_t> points;
        std::vector<double> lx, lz;
        float still = 0;
        for (std::size_t i = 0; i < at_local.size(); ++i) {
            if (!in_lake(rows[k], at_local[i], kFloorSlack, still)) continue;
            points.push_back(i);
            lx.push_back(static_cast<double>(at_local[i].x));
            lz.push_back(static_cast<double>(at_local[i].z));
        }
        if (points.empty()) continue;
        lifts[k].resize(at_local.size());
        const SurfShape shape = surf_shape(rows[k].water, ocean, still);
        const SurfTiles tiles = surf_tiles(world, rows[k].entity, shape, still, nullptr, lx, lz);
        for (std::size_t n = 0; n < points.size(); ++n) lifts[k][points[n]] = surf_lift(tiles.of[n].get(), shape, surf_clock, lx[n], lz[n], false);
    }
    if (!lake.empty()) for (const Floating& fl : floating) {
        for (std::size_t i = fl.first; i < fl.first + fl.count; ++i) {
            const auto lift = [&](std::size_t k, float) { return lifts[k].empty() ? SurfLift{} : lifts[k][i]; };
            in_water[i] = sample_bodies(world, rows, at_local[i], kFloorSlack, lift, lake[i], index.get(), ocean.dry.get(), fl.entity) ? 1 : 0;
        }
    }
    const std::int64_t t2 = platform::monotonic_ns();
    // the forces in entity order, queued for the physics step
    for (const Floating& fl : floating) {
        const ecs::Entity e = fl.entity;
        Buoyant& b = *world.get<Buoyant>(e);
        const physics::BodyStateWorld& st = fl.state;
        const float per_point_mass = st.mass / static_cast<float>(b.points.size());
        float volume = 0, under = 0;
        for (std::size_t k = 0; k < fl.count; ++k) {
            const BuoyancyPoint& bp = b.points[k];
            const std::size_t i = fl.first + k;
            const V3 pw = at_sea[i];
            SurfaceSample s;
            bool found = false;
            // a dry point's sea is under its sphere (crest_bound): no lift and no drag, as sampling gives; a lake there still lifts it
            if (has_sea && !fl.dry && !sea_kept_out(ocean, at_local[i], ocean.level + sea[fl.sampled + k].height, e)) {
                s.height = ocean.level + sea[fl.sampled + k].height;
                s.velocity = sea[fl.sampled + k].velocity;
                found = true;
            }
            if (!lake.empty() && in_water[i] != 0 && (!found || lake[i].height >= s.height)) { s = lake[i]; found = true; }
            const double r = static_cast<double>(std::max(0.01f, bp.radius));
            const double full = 4.0 / 3.0 * kPi * r * r * r;
            volume += static_cast<float>(full);
            if (!found) continue;
            // the submerged cap of the point's sphere
            const double h = std::clamp(static_cast<double>(s.height) - (pw.y - ocean.scene_zero.y) + r, 0.0, 2.0 * r);
            if (h <= 0) continue;
            const double sub_volume = kPi * h * h * (3.0 * r - h) / 3.0;
            under += static_cast<float>(sub_volume);
            const float frac = static_cast<float>(sub_volume / full);
            const float lift = static_cast<float>(static_cast<double>(b.density) * static_cast<double>(kGravity) * sub_volume);
            const Vec3 v = flat ? physics::velocity_at_world(world, e, pw) : physics::velocity_at(world, e, at_local[i]);
            const Vec3 rel = sub(v, s.velocity);
            const float kd = per_point_mass * frac;
            const Vec3 f{-kd * b.drag * rel.x, lift - kd * b.vertical_drag * rel.y, -kd * b.drag * rel.z};
            if (flat) physics::add_force_at_world(world, e, f, pw);
            else physics::add_force_at(world, e, f, at_local[i]);
        }
        b.submerged = volume > 0 ? under / volume : 0;
        if (b.roll_limit > 0) {
            // roll about the hull's forward axis beyond the limit: a righting torque and extra damping of the roll rate
            const Vec3 forward = rotate(st.rotation, {0, 0, 1}), right = rotate(st.rotation, {1, 0, 0});
            const double roll = dm::asin(std::clamp(static_cast<double>(right.y), -1.0, 1.0)) * 180.0 / kPi;
            const double excess = std::fabs(roll) - static_cast<double>(b.roll_limit);
            if (excess > 0) {
                const float sign = roll > 0 ? 1.0f : -1.0f;
                const float torque = -sign * b.roll_stiffness * st.mass * kGravity * 0.1f * static_cast<float>(excess);
                const float rate = dot(st.angular_velocity, forward);
                physics::add_torque(world, e, scale(forward, torque - st.mass * 0.5f * rate));
            }
        }
    }
    const std::int64_t t3 = platform::monotonic_ns();
    g_buoyancy_ns.fetch_add(static_cast<std::uint64_t>(t3 - t0), std::memory_order_relaxed);
    g_time_terms_ns.fetch_add(static_cast<std::uint64_t>(t1 - t0), std::memory_order_relaxed);
    g_points_ns.fetch_add(static_cast<std::uint64_t>(t2 - t1), std::memory_order_relaxed);
    g_points.fetch_add(xs.size(), std::memory_order_relaxed);
    if (has_sea) g_dry_points.fetch_add(at_sea.size() - xs.size(), std::memory_order_relaxed);
    g_buoyancy_runs.fetch_add(1, std::memory_order_relaxed);
}

void buoyancy_stats(std::uint64_t& ns, std::uint64_t& runs) { ns = g_buoyancy_ns.load(); runs = g_buoyancy_runs.load(); }

BuoyancyCost buoyancy_cost() {
    BuoyancyCost c;
    c.runs = g_buoyancy_runs.load();
    c.total_ns = g_buoyancy_ns.load();
    c.time_terms_ns = g_time_terms_ns.load();
    c.points_ns = g_points_ns.load();
    c.points = g_points.load();
    c.dry_points = g_dry_points.load();
    c.forces_ns = c.total_ns > c.time_terms_ns + c.points_ns ? c.total_ns - c.time_terms_ns - c.points_ns : 0;
    return c;
}

}  // namespace jage::water

JAGE_SYSTEM("water.buoyancy", "water") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(-1100).writes<Buoyant>().reads<jage::scene::Transform, jage::physics::RigidBody, Ocean, Water, LakeOutline, jage::water::WaterExcluder, jage::weather::Weather, jage::weather::WeatherZone>().doc("buoyancy: forces at every Buoyant body's points from the deterministic water sampler, queued for the physics step that follows (manual 37)");
}

namespace jage::water {
namespace {
std::shared_ptr<void> attach(sim::Simulation& simulation) {
    sim::System s = sim::declared("water.buoyancy");
    s.user = &simulation;
    s.main = [](ecs::World& w, const sim::Tick& tick, void* user) {
        const auto* simulation = static_cast<sim::Simulation*>(user);
        const sim::Clock& clock = simulation->clock();
        apply_buoyancy(w, tick.step, clock.base_hz, static_cast<double>(clock.elapsed_ns(tick.step)) / 1e9, static_cast<float>(tick.dt));
    };
    std::string error;
    if (simulation.add(std::move(s), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "water", "water.buoyancy: " + error); return nullptr; }
    return std::shared_ptr<void>(new int(0), [](int* p) { delete p; });
}
}  // namespace
}  // namespace jage::water

static const jage::schema::Registration jage_water_registration{[] { jage::sim::register_world_systems(&jage::water::attach); }};
