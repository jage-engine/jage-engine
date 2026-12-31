// The spline components, their per-world derivations, the follower and the static colliders of sweeps (manual 36).
#include <algorithm>
#include <cmath>
#include <iterator>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "detail.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/sim/sim.hpp"
#include "jage/spline/mouth.hpp"

using SplineColliders = jage::spline::SweepColliders;
using SplineArrayPlacement = jage::spline::ArrayPlacement;
using SplineArrayAlign = jage::spline::ArrayAlign;
using SplineCountAnchor = jage::spline::CountAnchor;
using SplineCorridorMode = jage::spline::CorridorMode;
using SplineCorridorShape = jage::spline::CorridorShape;
using SplineLoopMode = jage::spline::LoopMode;
using Spline = jage::spline::Spline;
using SplineSweep = jage::spline::SplineSweep;
using SplineArray = jage::spline::SplineArray;
using SplineCorridor = jage::spline::SplineCorridor;
using SplineFollower = jage::spline::SplineFollower;
using SplineMouthKind = jage::spline::MouthKind;
using SplineMouth = jage::spline::SplineMouth;

JAGE_ENUM(SplineColliders, {"None", 0}, {"Static", 1});
JAGE_ENUM(SplineArrayPlacement, {"Interval", 0}, {"Count", 1}, {"Positions", 2});
JAGE_ENUM(SplineArrayAlign, {"Frame", 0}, {"Upright", 1});
JAGE_ENUM(SplineCountAnchor, {"Between", 0}, {"Inclusive", 1}, {"Start", 2});
JAGE_ENUM(SplineCorridorMode, {"Flatten", 0}, {"Carve", 1}, {"Raise", 2});
JAGE_ENUM(SplineCorridorShape, {"Smooth", 0}, {"Linear", 1}, {"Sharp", 2});
JAGE_ENUM(SplineMouthKind, {"River", 0}, {"Lake", 1}, {"Sea", 2});
JAGE_ENUM(SplineLoopMode, {"Clamp", 0}, {"Loop", 1}, {"PingPong", 2});

using JageHardwareStation = jage::spline::JageHardwareStation;
JAGE_COMPONENT_IMPL(JageHardwareStation, 1) {
    b.doc("A camera pose on the scene's hardware test spline (manual 26)");
    JAGE_FIELD(order).doc("Unique order along the flight, lowest first");
    JAGE_FIELD(travel_seconds).range(0.01, 120).doc("Time to fly from the previous station, ignored at the first");
    JAGE_FIELD(settle_seconds).range(0, 120).doc("Time to wait after loading before sampling");
    JAGE_FIELD(hold_seconds).range(0, 120).doc("Time to sample at this pose, zero for a waypoint");
}

JAGE_COMPONENT_IMPL(Spline, 1) {
    b.client_chunk();
    b.doc("a curve through control points in the entity's space (manual 36)");
    JAGE_FIELD(points).doc("control points in the entity's space; the curve passes through all of them");
    JAGE_FIELD(closed).doc("wraps the last point to the first");
    JAGE_FIELD(tension).range(0, 1).doc("cardinal tangent scale: 0.5 is Catmull-Rom, 0 straight chords between points");
    JAGE_FIELD(samples_per_segment).range(4, 512).doc("density of the arc-length table per segment");
}
JAGE_COMPONENT_IMPL(SplineSweep, 1) {
    b.client_chunk();
    b.doc("a cross-section extruded along the entity's Spline on rotation-minimising frames (manual 36)");
    JAGE_FIELD(profile).doc("the section as a polyline in the frame's right (x) and up (y) plane; empty: a flat 4 m ribbon");
    JAGE_FIELD(profile_closed).doc("closes the polyline into a tube; a closed profile faces outward whatever its winding");
    JAGE_FIELD(material).doc("the material of the swept surface");
    JAGE_FIELD(step).min(0.01).doc("metres between rings");
    JAGE_FIELD(u_scale).min(0.001).doc("metres per UV unit across the profile");
    JAGE_FIELD(v_scale).min(0.001).doc("metres per UV unit downstream; V is the distance from the start over this, so UV-space flow follows the curve");
    JAGE_FIELD(start).min(0).doc("start of the arc window in metres");
    JAGE_FIELD(end).min(0).doc("end of the arc window in metres; 0: the whole curve");
    JAGE_FIELD(colliders).doc("Static: the swept mesh is the shape data of the entity's Mesh collider");
    JAGE_FIELD(layers).mask_of("render_layers").doc("rendering layer mask");
    JAGE_FIELD(cast_shadows).doc("the swept surface casts shadows");
    JAGE_FIELD(crease_angle).range(0, 180).doc("degrees: a profile corner that turns more than this is faceted instead of smoothed");
    JAGE_FIELD(caps).doc("flat end caps on a closed profile");
    JAGE_FIELD(widths).doc("metres per control point, one per Spline point: the profile's x is scaled to this width, linear in arc length between points; empty: the profile as authored");
    JAGE_FIELD(rolls).doc("degrees per control point, one per Spline point: the section turns about the curve's tangent, right side up, linear in arc length between points; empty: no roll");
}
JAGE_COMPONENT_IMPL(SplineArray, 1) {
    b.client_chunk();
    b.doc("a module repeated along the entity's Spline: one combined mesh drawn by the renderer, never entities (manual 36)");
    JAGE_FIELD(mesh).doc("the module's mesh asset");
    JAGE_FIELD(material).doc("the module's material");
    JAGE_FIELD(placement).doc("Interval every N metres, Count exactly N modules with the spacing solved, Positions at surveyed arc lengths");
    JAGE_FIELD(interval).min(0.001).doc("Interval: metres between modules");
    JAGE_FIELD(count).doc("Count: exactly this many modules, whatever the length");
    JAGE_FIELD(positions).doc("Positions: arc lengths in metres from the start");
    JAGE_FIELD(start).min(0).doc("start of the arc window in metres");
    JAGE_FIELD(end).min(0).doc("end of the arc window in metres; 0: the whole curve");
    JAGE_FIELD(offset).doc("offset in frame space: x right, y up, z along the curve");
    JAGE_FIELD(align).doc("Frame: the module follows the frame; Upright: only its heading, it stands up on a slope");
    JAGE_FIELD(anchor).doc("Count: Between puts the modules strictly inside the window, Inclusive on both ends, Start from the start");
    JAGE_FIELD(min_spacing).min(0).doc("Count: the plausible spacing band's low end in metres; outside the band spline.info warns and the count stays");
    JAGE_FIELD(max_spacing).min(0).doc("Count: the plausible spacing band's high end in metres");
    JAGE_FIELD(prefab).doc("prefabs/<name>: modules that are interactable entities, placed by the scene instead of drawn here");
    JAGE_FIELD(layers).mask_of("render_layers").doc("rendering layer mask");
    JAGE_FIELD(cast_shadows).doc("the modules cast shadows");
}
JAGE_COMPONENT_IMPL(SplineCorridor, 1) {
    b.doc("the ground clamped against a road, river or trail along the entity's Spline; applying it twice changes nothing (manual 36)");
    JAGE_FIELD(width).min(0).doc("full width of the bed in metres");
    JAGE_FIELD(shoulder).min(0).doc("metres on each side of the bed over which the ground is cut or filled to the envelope");
    JAGE_FIELD(shape).doc("how early the shoulder lets go of the side slope: Smooth, Linear or Sharp");
    JAGE_FIELD(mode).doc("Flatten cuts and fills, Carve only cuts, Raise only fills");
    JAGE_FIELD(depth).doc("metres below (Carve) or above (Raise) the curve");
    JAGE_FIELD(side_slope).min(0).doc("metres of rise per metre out from the bed at its edge; 1 is 45 degrees");
    JAGE_FIELD(step).min(0.1).doc("metres between centreline samples");
    JAGE_FIELD(start).min(0).doc("start of the arc window in metres");
    JAGE_FIELD(end).min(0).doc("end of the arc window in metres; 0: the whole curve");
    JAGE_FIELD(widths).doc("metres per control point: full width of the bed, linear in arc length between points; empty: width everywhere. With width 0 and no widths the bed takes the SplineSweep's widths, met where the banks reach the curve's height");
    JAGE_FIELD(depths).doc("metres per control point below (Carve) or above (Raise) the curve; empty: depth everywhere");
    JAGE_FIELD(shoulders).doc("metres per control point on each side of the bed; empty: shoulder everywhere");
    JAGE_FIELD(side_slopes).doc("metres of rise per metre out from the bed, per control point; empty: side_slope everywhere");
    JAGE_FIELD(bowls).doc("per control point: 0 a flat bed, 1 a round one that reaches the curve's height at its edges; empty: flat");
    JAGE_FIELD(leans).doc("per control point: where a round bed is deepest across, -1 its left edge, 0 the middle, 1 its right edge; empty: the middle");
    JAGE_FIELD(drops).doc("per control point: 1 keeps the bed level from this point and level to the next with a sudden drop halfway between, 0 slopes; empty: slopes");
    JAGE_FIELD(softness).min(0).doc("metres over which the bed's edge and the crest of the cut are rounded; terrain only, 0 keeps the edges");
    JAGE_FIELD(noise).min(0).doc("metres the bed's edge and the bank wander to each side of the drawn line; terrain only. Under a river's own width they only wander inwards, so the water ends in the bank");
    JAGE_FIELD(noise_scale).min(0.1).doc("metres from one bulge of the edge to the next");
    JAGE_FIELD(bed_layer).doc("the world's terrain layer laid over the bed; empty: the ground keeps its own");
    JAGE_FIELD(shoulder_layer).doc("the terrain layer of the strip beside the bed; empty: the ground keeps its own");
    JAGE_FIELD(bank_layer).doc("the terrain layer from the strip up to where the cut or fill meets the ground; empty: the ground keeps its own");
    JAGE_FIELD(shoulder_strip).min(0).doc("metres beside the bed that take the shoulder's layer, inside the shoulder");
    JAGE_FIELD(bed_blend).min(0).doc("metres over which the bed's layer goes over at the bed's edge");
    JAGE_FIELD(shoulder_blend).min(0).doc("metres over which the shoulder's layer goes over at the strip's outer edge");
    JAGE_FIELD(bank_blend).min(0).doc("metres before the crest of the bank over which its layer goes over into the ground");
    JAGE_FIELD(bed_layers).doc("terrain layers per control point, one going over into the next between them; empty: bed_layer everywhere");
    JAGE_FIELD(shoulder_layers).doc("terrain layers per control point; empty: shoulder_layer everywhere");
    JAGE_FIELD(bank_layers).doc("terrain layers per control point; empty: bank_layer everywhere");
    JAGE_FIELD(bed_blends).doc("metres per control point; empty: bed_blend everywhere");
    JAGE_FIELD(shoulder_blends).doc("metres per control point; empty: shoulder_blend everywhere");
    JAGE_FIELD(bank_blends).doc("metres per control point; empty: bank_blend everywhere");
    JAGE_FIELD(clear_plants).doc("no vegetation cells in the bed and where a carved bed lies under the curve's height; they come back when the corridor moves away");
    JAGE_FIELD(world).doc("the world whose chunk terrain holds the ground this corridor replaced (written by spline.corridor.apply terrain); empty: none");
}
JAGE_COMPONENT_IMPL(SplineMouth, 1) {
    b.doc("the river along the entity's Spline ends in another river, a lake or the sea at one water height (manual 36, Mouths and joins)");
    JAGE_FIELD(target).doc("the receiving water by stable id: a river (Spline and SplineSweep), a lake (Water) or an Ocean");
    JAGE_FIELD(kind).read_only().doc("what receives the river; written by spline.mouth");
    JAGE_FIELD(level).read_only().doc("world metres: the height both waters share at the end");
    JAGE_FIELD(end).read_only().doc("world metres: the river's last point, on the receiver's wetted edge; in the sea where the river was drawn to");
    JAGE_FIELD(left).read_only().doc("world metres: the left wet bank beside the end, looking downstream");
    JAGE_FIELD(right).read_only().doc("world metres: the right wet bank beside the end");
    JAGE_FIELD(downstream).read_only().doc("the level direction the river arrives in, of length 1");
    JAGE_FIELD(edge_left).read_only().doc("world metres: where the left bank's line meets the receiver's edge");
    JAGE_FIELD(edge_right).read_only().doc("world metres: where the right bank's line meets the receiver's edge");
}
JAGE_COMPONENT_IMPL(SplineFollower, 1) {
    b.doc("moves its entity along another entity's Spline each simulation step, writing the Transform (manual 36)");
    JAGE_FIELD(spline).doc("the entity whose Spline to follow; the follower rides in the space that entity's Transform maps into, so siblings share a parent");
    JAGE_FIELD(speed).doc("metres per second along the curve; negative runs backwards");
    JAGE_FIELD(distance).read_only().doc("metres from the start of the curve; written by the system");
    JAGE_FIELD(loop).doc("Clamp stops at the ends, Loop wraps, PingPong turns round");
    JAGE_FIELD(orient).doc("faces the tangent: -z forward, +y up, yaw and pitch from the deterministic atan2");
    JAGE_FIELD(forward).read_only().doc("the travel direction PingPong is going; written by the system");
}

namespace jage::spline {

void link_spline_components() noexcept {}

namespace {

using namespace detail;

std::uint64_t mix(std::uint64_t h, const void* data, std::size_t size) noexcept { return core::xxh64(data, size, h); }
template <typename T> std::uint64_t mix(std::uint64_t h, const T& v) noexcept { return core::xxh64(&v, sizeof v, h); }

struct Entry {
    std::uint64_t hash = 0;
    Curve curve;
    bool has_frames = false;
    FrameTable frames;
    std::shared_ptr<const SweepMesh> sweep;  // built from sweep_key; sweep_points and sweep_shape say what a range rebuild may keep
    std::uint64_t sweep_key = 0, sweep_params = 0, sweep_shape = 0;
    std::vector<Vec3> sweep_points;
};
struct Table {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, Entry> entries;            // by entity id
    std::unordered_map<std::uint64_t, std::uint64_t> colliders;  // entity id to the hash its collider data was built from
    std::uint64_t collider_builds = 0;
    std::uint64_t world_id = 0;
    SweepBuilds sweep_builds;
};
// never destroyed: a World that outlives the statics of this file still calls release from its destructor
struct Tables {
    std::mutex mutex;
    std::unordered_map<const ecs::World*, std::unique_ptr<Table>> map;
};
Tables& tables() {
    static Tables* t = new Tables;
    return *t;
}

Table& table(const ecs::World& world) {
    Tables& all = tables();
    const std::lock_guard<std::mutex> lock(all.mutex);
    auto& slot = all.map[&world];
    if (!slot) {
        slot = std::make_unique<Table>();
        slot->world_id = world.id();
    }
    return *slot;
}

Entry* entry_of(ecs::World& world, ecs::Entity entity) {
    const Spline* s = world.alive(entity) ? world.get_read<Spline>(entity) : nullptr;
    if (s == nullptr) return nullptr;
    Table& t = table(world);
    const std::lock_guard<std::mutex> lock(t.mutex);
    Entry& e = t.entries[entity.id()];
    const std::uint64_t h = spline_hash(*s);
    if (e.hash != h || e.curve.points().size() != s->points.size()) {
        e.curve = Curve::from(*s);
        e.hash = h;
        e.has_frames = false;
    }
    return &e;
}

Vec3d rotate(Quat q, Vec3d v) noexcept {
    const Vec3d u{static_cast<double>(q.x), static_cast<double>(q.y), static_cast<double>(q.z)};
    const double s = static_cast<double>(q.w);
    const Vec3d c1 = cross(u, v);
    const Vec3d c2 = cross(u, c1);
    return v + (c1 * (2 * s) + c2 * 2.0);
}

// The follower's pose in the space the spline entity's Transform maps into.
struct Pose { Vec3 position; Quat rotation; };

struct FollowerState {
    ecs::Query query;
    explicit FollowerState(ecs::World& w) : query(w, ecs::QueryDesc{{ecs::type_id<SplineFollower>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false}) {}
};

void follow(ecs::World& w, const sim::Tick& tick, void* user) {
    JAGE_PROFILE_ZONE("spline.follow", "spline");
    FollowerState& state = *static_cast<FollowerState*>(user);
    std::vector<ecs::Entity> followers;
    for (ecs::ChunkView& v : state.query.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (v.enabled(r)) followers.push_back(v.entities()[r]);
    for (const ecs::Entity e : followers) {
        SplineFollower& f = *w.get<SplineFollower>(e);
        const ecs::Entity target = ecs::Entity::from_id(f.spline.id);
        Entry* entry = f.spline.id != 0 ? entry_of(w, target) : nullptr;
        if (entry == nullptr || entry->curve.empty()) continue;
        const Curve& curve = entry->curve;
        const Advance a = advance_follower(f.distance, f.forward, static_cast<double>(f.speed) * tick.dt, f.loop, curve.length(), curve.closed());
        const Curve::Sample s = curve.evaluate(a.distance);
        const scene::Transform* spline_tr = w.get_read<scene::Transform>(target);
        // the spline's own Transform maps its space into the space the follower is written in
        Vec3d position = s.position, tangent = s.tangent;
        if (spline_tr != nullptr) {
            const Vec3d scaled{position.x * static_cast<double>(spline_tr->scale.x), position.y * static_cast<double>(spline_tr->scale.y), position.z * static_cast<double>(spline_tr->scale.z)};
            position = to_double(spline_tr->position) + rotate(spline_tr->rotation, scaled);
            tangent = normalize(rotate(spline_tr->rotation, tangent));
        }
        scene::Transform& t = *w.get<scene::Transform>(e);
        const Vec3 p = to_float(position);
        if (t.position.x != p.x || t.position.y != p.y || t.position.z != p.z) t.position = p;
        if (f.orient && !is_zero(tangent)) {
            const Quat q = tangent_quat(tangent);
            if (t.rotation.x != q.x || t.rotation.y != q.y || t.rotation.z != q.z || t.rotation.w != q.w) t.rotation = q;
        }
        if (f.distance != a.distance) f.distance = a.distance;
        if (f.forward != a.forward) f.forward = a.forward;
    }
}

struct SystemsState {
    std::unique_ptr<FollowerState> follower;
};

}  // namespace

Advance advance_follower(double distance, bool forward, double delta, LoopMode loop, double length, bool closed) noexcept {
    Advance r;
    r.distance = distance;
    r.forward = forward;
    if (!(length > 0)) return r;
    double p = distance + (forward ? delta : -delta);
    if (loop == LoopMode::Loop || closed) {
        r.wrapped = p >= length || p < 0;
        p -= std::floor(p / length) * length;
        if (p >= length) p = 0;
        r.distance = p;
        return r;
    }
    if (loop == LoopMode::PingPong) {
        // each end touched in a step is an arrival; a long step on a short curve reflects more than once
        for (int guard = 0; (p > length || p < 0) && guard < 64; ++guard) {
            if (p > length) { p = 2 * length - p; r.forward = false; r.arrived_end = true; }
            else { p = -p; r.forward = true; r.arrived_start = true; }
        }
        r.distance = std::clamp(p, 0.0, length);
        return r;
    }
    if (p <= 0) { r.arrived_start = distance > 0; p = 0; }
    else if (p >= length) { r.arrived_end = distance < length; p = length; }
    r.distance = p;
    return r;
}

std::uint64_t spline_hash(const Spline& s) noexcept {
    std::uint64_t h = mix(0, s.points.data(), s.points.size() * sizeof(Vec3));
    h = mix(h, s.closed);
    h = mix(h, s.tension);
    return mix(h, s.samples_per_segment);
}

std::uint64_t sweep_hash(const SplineSweep& s) noexcept {
    std::uint64_t h = mix(0, s.profile.data(), s.profile.size() * sizeof(Vec2));
    h = mix(h, s.profile_closed);
    h = mix(h, s.material.id);
    for (const float v : {s.step, s.u_scale, s.v_scale, s.start, s.end, s.crease_angle}) h = mix(h, v);
    h = mix(h, static_cast<std::uint8_t>(s.colliders));
    h = mix(h, s.layers);
    h = mix(h, s.cast_shadows);
    h = mix(h, s.caps);
    h = s.widths.empty() ? h : mix(h, s.widths.data(), s.widths.size() * sizeof(float));
    return s.rolls.empty() ? h : mix(h, s.rolls.data(), s.rolls.size() * sizeof(float));
}

std::uint64_t array_hash(const SplineArray& a) noexcept {
    std::uint64_t h = mix(0, a.mesh.id);
    h = mix(h, a.material.id);
    h = mix(h, static_cast<std::uint8_t>(a.placement));
    h = mix(h, a.interval);
    h = mix(h, a.count);
    h = mix(h, a.positions.data(), a.positions.size() * sizeof(float));
    for (const float v : {a.start, a.end, a.offset.x, a.offset.y, a.offset.z, a.min_spacing, a.max_spacing}) h = mix(h, v);
    h = mix(h, static_cast<std::uint8_t>(a.align));
    h = mix(h, static_cast<std::uint8_t>(a.anchor));
    h = mix(h, a.prefab.hash);
    h = mix(h, a.layers);
    return mix(h, a.cast_shadows);
}

const Curve* curve_of(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity entity) {
    const Entry* e = entry_of(world, entity);
    return e != nullptr ? &e->curve : nullptr;
}

const FrameTable* frames_of(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity entity) {
    Entry* e = entry_of(world, entity);
    if (e == nullptr) return nullptr;
    Table& t = table(world);
    const std::lock_guard<std::mutex> lock(t.mutex);
    if (!e->has_frames) {
        e->frames = build_frame_table(e->curve);
        e->has_frames = true;
    }
    return &e->frames;
}

std::shared_ptr<const SweepMesh> sweep_of(ecs::World& world, ecs::Entity entity) {
    const SplineSweep* sweep = world.alive(entity) ? world.get_read<SplineSweep>(entity) : nullptr;
    Entry* e = sweep != nullptr ? entry_of(world, entity) : nullptr;
    if (e == nullptr) return nullptr;
    const Spline& spline = *world.get_read<Spline>(entity);
    Table& t = table(world);
    const std::lock_guard<std::mutex> lock(t.mutex);
    const std::uint64_t params = sweep_hash(*sweep), key = mix(e->hash, params);
    if (e->sweep != nullptr && e->sweep_key == key) return e->sweep;
    std::uint64_t shape = mix(0, spline.closed);
    shape = mix(shape, spline.tension);
    shape = mix(shape, spline.samples_per_segment);
    const SweepParams p = sweep_params(*sweep);
    auto mesh = std::make_shared<SweepMesh>();
    // only control points moved: the rings of their windows, which rebuild_sweep_range widens to the whole mesh where it must
    if (e->sweep != nullptr && e->sweep_params == params && e->sweep_shape == shape && e->sweep_points.size() == spline.points.size()) {
        double from = 0, to = -1;
        for (std::size_t i = 0; i < spline.points.size(); ++i) {
            const Vec3 a = e->sweep_points[i], b = spline.points[i];
            if (a.x == b.x && a.y == b.y && a.z == b.z) continue;
            const auto [lo, hi] = point_window(e->curve, i);
            from = to < from ? lo : std::min(from, lo);
            to = std::max(to, hi);
        }
        SweepRebuild r = rebuild_sweep_range(*e->sweep, e->curve, p, from, std::max(from, to));
        *mesh = std::move(r.mesh);
        ++(r.full_rebuild ? t.sweep_builds.full : t.sweep_builds.ranged);
        t.sweep_builds.rings += r.rings_rebuilt;
    } else {
        *mesh = sweep_mesh(e->curve, p);
        ++t.sweep_builds.full;
        t.sweep_builds.rings += mesh->ring_count;
    }
    e->sweep = std::move(mesh);
    e->sweep_key = key;
    e->sweep_params = params;
    e->sweep_shape = shape;
    e->sweep_points.assign(spline.points.begin(), spline.points.end());
    return e->sweep;
}

SweepBuilds sweep_builds(ecs::World& world) {
    Table& t = table(world);
    const std::lock_guard<std::mutex> lock(t.mutex);
    return t.sweep_builds;
}

void update_colliders(ecs::World& world) {
    JAGE_PROFILE_ZONE("spline.colliders", "spline");
    Table& t = table(world);
    ecs::Query sweeps(world, ecs::QueryDesc{{ecs::type_id<Spline>(), ecs::type_id<SplineSweep>()}, {}, {}, {}, false});
    std::vector<ecs::Entity> seen;
    for (ecs::ChunkView& v : sweeps.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) if (v.enabled(r)) seen.push_back(v.entities()[r]);
    for (const ecs::Entity e : seen) {
        const Spline* spline = world.get_read<Spline>(e);
        const SplineSweep* sweep = world.get_read<SplineSweep>(e);
        if (sweep->colliders != SweepColliders::Static) continue;
        const std::uint64_t h = mix(spline_hash(*spline), sweep_hash(*sweep));
        const auto it = t.colliders.find(e.id());
        if (it != t.colliders.end() && it->second == h) continue;
        const std::shared_ptr<const SweepMesh> mesh = sweep_of(world, e);
        if (mesh == nullptr) continue;
        physics::ShapeData data;
        data.points = mesh->positions;
        data.indices = mesh->indices;
        physics::set_shape_data(world, e, std::move(data));
        t.colliders[e.id()] = h;
        ++t.collider_builds;
    }
    // sweeps that went back to None or lost their component give the collider data back; dead entities leave the caches
    std::vector<std::uint64_t> gone;
    for (const auto& [id, hash] : t.colliders) {
        (void)hash;
        const ecs::Entity e = ecs::Entity::from_id(id);
        const SplineSweep* sweep = world.alive(e) ? world.get_read<SplineSweep>(e) : nullptr;
        if (sweep == nullptr || sweep->colliders != SweepColliders::Static) gone.push_back(id);
    }
    for (const std::uint64_t id : gone) {
        const ecs::Entity e = ecs::Entity::from_id(id);
        if (world.alive(e)) physics::clear_shape_data(world, e);
        t.colliders.erase(id);
    }
    const std::lock_guard<std::mutex> lock(t.mutex);
    for (auto it = t.entries.begin(); it != t.entries.end();) it = world.alive(ecs::Entity::from_id(it->first)) ? std::next(it) : t.entries.erase(it);
}

void release(ecs::World& world) {
    Tables& all = tables();
    std::unique_ptr<Table> gone;
    {
        const std::lock_guard<std::mutex> lock(all.mutex);
        const auto it = all.map.find(&world);
        if (it == all.map.end()) return;
        gone = std::move(it->second);
        all.map.erase(it);
    }
}

bool world_alive(std::uint64_t world_id) noexcept {
    Tables& all = tables();
    const std::lock_guard<std::mutex> lock(all.mutex);
    for (const auto& [w, t] : all.map) {
        (void)w;
        if (t->world_id == world_id) return true;
    }
    return false;
}

std::vector<Validation> validate_components(const EntityComponents& c) {
    std::vector<Validation> out;
    auto add = [&](std::vector<Validation> more) { out.insert(out.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end())); };
    if (c.spline == nullptr) {
        if (c.sweep != nullptr || c.array != nullptr || c.corridor != nullptr) out.push_back({"spline-missing", "SplineSweep, SplineArray and SplineCorridor follow the Spline on their own entity, and this entity has none."});
        if (c.follower != nullptr && !c.follower_target) out.push_back({"follower-target-missing", "SplineFollower: spline names no entity with a Spline."});
        return out;
    }
    const Curve curve = Curve::from(*c.spline);
    if (c.spline->points.size() < 2) out.push_back({"spline-points", format("Spline: %zu point(s); a curve needs at least 2.", c.spline->points.size())});
    if (c.spline->closed && c.spline->points.size() < 3) out.push_back({"spline-closed-points", format("Spline: closed with %zu point(s); a closed curve needs at least 3.", c.spline->points.size())});
    if (c.sweep != nullptr) {
        add(validate_sweep(curve, sweep_params(*c.sweep)));
        if (c.sweep->colliders == SweepColliders::Static && !c.mesh_collider)
            out.push_back({"collider-missing", "SplineSweep: colliders is Static but the entity has no Collider with the Mesh shape, so the swept mesh has no body to be the shape of; add a Collider (shape Mesh)."});
    }
    if (c.array != nullptr) add(validate_array(curve, array_params(*c.array)));
    if (c.corridor != nullptr) {
        add(validate_corridor(corridor_centreline(curve, *c.corridor, c.sweep), {}, *c.corridor));
        add(validate_corridor_points(c.spline->points.size(), *c.corridor, c.sweep));
    }
    if (c.follower != nullptr && !c.follower_target) out.push_back({"follower-target-missing", "SplineFollower: spline names no entity with a Spline."});
    return out;
}

std::vector<Validation> validate_entity(ecs::World& world, ecs::Entity entity) {
    EntityComponents c;
    c.spline = world.get_read<Spline>(entity);
    c.sweep = world.get_read<SplineSweep>(entity);
    c.array = world.get_read<SplineArray>(entity);
    c.corridor = world.get_read<SplineCorridor>(entity);
    c.follower = world.get_read<SplineFollower>(entity);
    const physics::Collider* col = world.get_read<physics::Collider>(entity);
    c.mesh_collider = col != nullptr && col->shape == physics::ShapeKind::Mesh;
    if (c.follower != nullptr) {
        const ecs::Entity target = ecs::Entity::from_id(c.follower->spline.id);
        c.follower_target = c.follower->spline.id != 0 && world.alive(target) && world.has<Spline>(target);
    }
    std::vector<Validation> v = validate_components(c);
    // a corridor needs grids to name, which the entity cannot: its parameter checks are all validate_components can make
    std::erase_if(v, [](const Validation& x) { return x.code == "no-grids" || x.code == "misses-grid"; });
    return v;
}

Stats stats(ecs::World& world) {
    Stats s;
    auto count = [&](ecs::TypeId type) {
        std::uint32_t n = 0;
        ecs::Query q(world, ecs::QueryDesc{{type}, {}, {}, {}, true});
        for (ecs::ChunkView& v : q.chunks()) n += v.count;
        return n;
    };
    s.splines = count(ecs::type_id<Spline>());
    s.sweeps = count(ecs::type_id<SplineSweep>());
    s.arrays = count(ecs::type_id<SplineArray>());
    s.corridors = count(ecs::type_id<SplineCorridor>());
    s.followers = count(ecs::type_id<SplineFollower>());
    Table& t = table(world);
    s.collider_builds = t.collider_builds;
    return s;
}

}  // namespace jage::spline

JAGE_SYSTEM("spline.follow", "spline") {
    s.group(jage::schema::SystemGroup::Simulation).order(300).reads<Spline>().writes<jage::scene::Transform, SplineFollower>().doc("moves every SplineFollower along its spline at its speed and writes the Transform, the distance and the direction (manual 36)");
}
JAGE_SYSTEM("spline.colliders", "spline") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(-2000).reads<Spline, SplineSweep>().doc("hands the swept mesh of every SplineSweep with Static colliders to physics as its Mesh collider's shape data, before physics steps (manual 36)");
}

namespace jage::spline {
namespace {
std::shared_ptr<void> attach(sim::Simulation& simulation) {
    auto state = std::make_shared<SystemsState>();
    state->follower = std::make_unique<FollowerState>(simulation.world());
    sim::System follower = sim::declared("spline.follow");
    follower.main = &follow;
    follower.user = state->follower.get();
    sim::System colliders = sim::declared("spline.colliders");
    colliders.main = [](ecs::World& w, const sim::Tick&, void*) { update_colliders(w); };
    std::string error;
    if (simulation.add(std::move(follower), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "spline", "spline.follow: " + error); return nullptr; }
    if (simulation.add(std::move(colliders), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "spline", "spline.colliders: " + error); return nullptr; }
    // the caches go with the simulation's world, so the next world at the same address starts empty
    return std::shared_ptr<void>(new int(0), [state, w = &simulation.world()](int* p) { release(*w); delete p; });
}
}  // namespace
}  // namespace jage::spline

static const jage::schema::Registration jage_spline_registration{[] { jage::sim::register_world_systems(&jage::spline::attach); }};
// a world destroyed without a Simulation to end its caches takes them along
static const jage::schema::Registration jage_spline_world_hook{[] { jage::ecs::on_world_destroy(&jage::spline::release); }};
