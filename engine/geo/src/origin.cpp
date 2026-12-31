#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/geo/geo.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/sim/run.hpp"

// Contraction off: the Transform columns are hashed, so every operation rounds on its own.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

using WorldOrigin = jage::geo::WorldOrigin;
JAGE_COMPONENT_IMPL(WorldOrigin, 2) {
    JAGE_FIELD(ecef).ecef().doc("the floating origin in double metres; float positions are relative to its frame");
    JAGE_FIELD(frame_ecef).ecef().doc("the ECEF frame the document's scene coordinates are authored in; the editor writes it with ecef, no origin move changes it");
    JAGE_FIELD(focus).doc("entity whose WorldPosition the origin follows (own ship, camera); empty: fixed");
    JAGE_FIELD(shift_distance).min(0).doc("metres from the origin at which the origin moves onto the focus");
    JAGE_FIELD(shifts).read_only().doc("how often the origin moved");
    JAGE_FIELD(shifted_at).read_only().doc("base step of the last move");
    JAGE_FIELD(request).ecef().doc("a host's target, applied at the start of the next step");
    JAGE_FIELD(requested).doc("true while a request is pending");
    JAGE_FIELD(space).doc("coordinate space of the floating origin: Flat or Geodetic");
}
JAGE_MIGRATION(WorldOrigin, 1)(jage::core::json::Value& o) {
    using jage::core::json::Value;
    if (o.find("frame_ecef") != nullptr) return;
    const Value* ecef = o.find("ecef");
    o.set("frame_ecef", ecef != nullptr ? Value(*ecef) : Value(jage::core::json::Array{Value(6378137.0), Value(0.0), Value(0.0)}));
}

namespace jage::geo {
namespace g = core::geo;

void link_components() noexcept {}

g::LocalFrame origin_frame(const WorldOrigin& o) noexcept { return g::enu_frame_at(o.ecef); }
namespace {
// saturates to infinity beyond float's range instead of an undefined conversion; NaN stays
float to_float(double v) noexcept {
    constexpr double kMax = static_cast<double>(std::numeric_limits<float>::max());
    if (v > kMax) return std::numeric_limits<float>::infinity();
    if (v < -kMax) return -std::numeric_limits<float>::infinity();
    return static_cast<float>(v);
}
bool same_bits(const core::Vec3d& a, const core::Vec3d& b) noexcept { return std::memcmp(&a, &b, sizeof a) == 0; }
// The matrix carries the shear, a WorldPosition supplies the translation when present.
void map_affine_roots(ecs::World& world, const OriginShift& shift) {
    ecs::Query roots(world, ecs::QueryDesc{{ecs::type_id<scene::AffineTransform>()}, {ecs::type_id<ecs::Parent>(), ecs::type_id<WorldOrigin>(), ecs::type_id<scene::PrefabTemplate>()}, {}, {}, true});
    const g::Mat3d turn = g::to_matrix(shift.rotation());
    for (ecs::ChunkView& v : roots.chunks()) {
        const auto matrices = v.get<scene::AffineTransform>();
        const auto places = v.get_read<WorldPosition>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            scene::AffineTransform& a = matrices[i];
            const core::Vec3d at = places.empty() ? shift.map(core::Vec3d{a.matrix[9], a.matrix[10], a.matrix[11]})
                                   : shift.space == WorldSpace::Flat ? g::sub(places[i].ecef, shift.to.origin) : g::to_local(shift.to, places[i].ecef);
            scene::map_affine(a, turn, at);
        }
    }
}
constexpr std::string_view kNoFrame = "the WorldOrigin has no authored frame_ecef: write the ECEF frame its document was authored in (manual 18, \"The authored frame\")";
}  // namespace

bool authored_frame(const schema::Vec3d& f) noexcept { return scene::authored_frame(WorldSpace::Geodetic, f); }

schema::Vec3 to_render(const g::LocalFrame& origin, const core::Vec3d& ecef) noexcept {
    const core::Vec3d l = g::to_local(origin, ecef);
    return {to_float(l.x), to_float(l.y), to_float(l.z)};
}
core::Quatd local_rotation(const g::LocalFrame& origin, const WorldPosition& p) noexcept {
    const g::LocalFrame here = g::enu_frame_at(p.ecef);
    return g::normalize(g::mul(g::transfer_rotation(here, origin), p.rotation));
}
WorldPosition from_geodetic(const g::Geodetic& at, double heading_deg) noexcept {
    // heading clockwise from north: a rotation of -heading about +y turns forward -z toward east
    double s = 0, c = 0;
    g::sincosd(-heading_deg / 2, s, c);
    WorldPosition p;
    p.ecef = g::to_ecef(at);
    p.rotation = {0, s, 0, c};
    return p;
}
g::Geodetic geodetic(const WorldPosition& p) noexcept { return g::to_geodetic(p.ecef); }

bool rebase_origin_immediate(ecs::World& world, const core::Vec3d& target_ecef) {
    scene::link_builtin_components();
    ecs::Query origins(world, ecs::QueryDesc{{ecs::type_id<WorldOrigin>()}, {}, {}, {}, true});
    ecs::Entity origin_entity = ecs::kNullEntity;
    for (ecs::ChunkView& v : origins.chunks()) {
        if (v.count > 0) {
            origin_entity = v.entities()[0];
            break;
        }
    }
    if (!origin_entity.valid()) {
        origin_entity = world.create<WorldOrigin>();
        WorldOrigin& created = *world.get<WorldOrigin>(origin_entity);
        const bool in_flat = scene::world_space(world) == WorldSpace::Flat;
        created.space = in_flat ? WorldSpace::Flat : WorldSpace::Geodetic;
        created.ecef = in_flat ? core::Vec3d{} : core::Vec3d{6378137.0, 0.0, 0.0};
        created.frame_ecef = created.ecef;
    }
    if (const WorldOrigin& held = *world.get_read<WorldOrigin>(origin_entity); !scene::authored_frame(held.space, held.frame_ecef)) {
        core::emit(core::Severity::Error, "geo", std::string(kNoFrame));
        return false;
    }
    if (!world.has<scene::SceneOrigin>(origin_entity)) (void)world.add(origin_entity, ecs::type_id<scene::SceneOrigin>());
    WorldOrigin& wo = *world.get<WorldOrigin>(origin_entity);
    const core::Vec3d before_ecef = wo.ecef;
    const bool flat = wo.space == WorldSpace::Flat;
    OriginShift shift;
    shift.space = wo.space;
    shift.from = flat ? scene::frame_at(WorldSpace::Flat, before_ecef) : g::enu_frame_at(before_ecef);
    shift.to = flat ? g::LocalFrame{target_ecef, {}} : g::enu_frame_at(target_ecef);
    const bool moved = !same_bits(before_ecef, target_ecef);
    wo.ecef = target_ecef;
    wo.request = {};
    wo.requested = false;
    if (moved) ++wo.shifts;

    scene::SceneOrigin& scene_origin = *world.get<scene::SceneOrigin>(origin_entity);
    scene_origin.ecef = wo.ecef;
    scene_origin.frame_ecef = wo.space == WorldSpace::Flat ? schema::Vec3d{} : wo.frame_ecef;
    scene_origin.moves = wo.shifts;
    scene_origin.space = wo.space;
    scene::sync_world_transforms(world);
    if (moved) {
        const core::Quatd turn = shift.rotation();
        ecs::Query loose(world, ecs::QueryDesc{{ecs::type_id<scene::Transform>()}, {ecs::type_id<WorldPosition>(), ecs::type_id<ecs::Parent>(), ecs::type_id<WorldOrigin>(), ecs::type_id<scene::PrefabTemplate>()}, {}, {}, true});
        for (ecs::ChunkView& v : loose.chunks()) {
            const std::span<scene::Transform> tr = v.get<scene::Transform>();
            for (std::uint32_t i = 0; i < v.count; ++i) {
                const core::Vec3d p = shift.map(core::Vec3d{static_cast<double>(tr[i].position.x), static_cast<double>(tr[i].position.y), static_cast<double>(tr[i].position.z)});
                tr[i].position = {to_float(p.x), to_float(p.y), to_float(p.z)};
                if (flat) continue;
                const schema::Quat& r = tr[i].rotation;
                const core::Quatd q = g::normalize(g::mul(turn, core::Quatd{static_cast<double>(r.x), static_cast<double>(r.y), static_cast<double>(r.z), static_cast<double>(r.w)}));
                tr[i].rotation = {to_float(q.x), to_float(q.y), to_float(q.z), to_float(q.w)};
            }
        }
        map_affine_roots(world, shift);
        scene::run_origin_followers(world, scene::origin_map(wo.space, before_ecef, target_ecef));
    }
    return true;
}

core::Vec3d OriginShift::map(const core::Vec3d& old_local) const noexcept {
    if (space == WorldSpace::Flat) return g::add(old_local, g::sub(from.origin, to.origin));
    return g::transfer(from, to, old_local);
}
core::Vec3d OriginShift::map_direction(const core::Vec3d& old_local) const noexcept {
    if (space == WorldSpace::Flat) return old_local;
    return g::mul(g::engine_rotation(to), g::mul_transposed(g::engine_rotation(from), old_local));
}
core::Quatd OriginShift::rotation() const noexcept {
    if (space == WorldSpace::Flat) return {0, 0, 0, 1};
    return g::transfer_rotation(from, to);
}
void OriginShift::matrix(float out[16]) const noexcept {
    if (space == WorldSpace::Flat) {
        const core::Vec3d t = g::sub(from.origin, to.origin);
        for (int i = 0; i < 16; ++i) out[i] = 0;
        out[0] = 1;
        out[5] = 1;
        out[10] = 1;
        out[12] = to_float(t.x);
        out[13] = to_float(t.y);
        out[14] = to_float(t.z);
        out[15] = 1;
        return;
    }
    const g::Mat3d r = g::mul(g::engine_rotation(to), g::transpose(g::engine_rotation(from)));
    const core::Vec3d t = map(core::Vec3d{});
    for (int col = 0; col < 3; ++col) {
        for (int row = 0; row < 3; ++row) out[col * 4 + row] = static_cast<float>(r.m[row * 3 + col]);
        out[col * 4 + 3] = 0;
    }
    out[12] = static_cast<float>(t.x);
    out[13] = static_cast<float>(t.y);
    out[14] = static_cast<float>(t.z);
    out[15] = 1;
}

JAGE_SYSTEM("geo-origin", "geo") {
    s.group(schema::SystemGroup::Simulation).order(std::numeric_limits<std::int32_t>::min());
    s.reads<WorldOrigin, WorldPosition>().writes<WorldOrigin, scene::SceneOrigin, scene::Transform, scene::AffineTransform>().doc(
        "moves the floating origin onto the focus or a requested position, writes every root transform and the SceneOrigin in the new frame, tells the listeners; main thread, first in the step");
}

FloatingOrigin::FloatingOrigin(sim::Simulation& sim, const core::Vec3d& start, double shift_distance, WorldSpace space) : sim_(sim), world_(sim.world()) {
    scene::link_builtin_components();  // Transform's registration lives in a static library object nothing else may reference
    origins_ = std::make_unique<ecs::Query>(world_, ecs::QueryDesc{{ecs::type_id<WorldOrigin>()}, {}, {}, {}, true});
    positioned_ = std::make_unique<ecs::Query>(
        world_, ecs::QueryDesc{{ecs::type_id<WorldPosition>(), ecs::type_id<scene::Transform>()}, {ecs::type_id<ecs::Parent>()}, {}, {}, true});
    loose_ = std::make_unique<ecs::Query>(world_, ecs::QueryDesc{{ecs::type_id<scene::Transform>()}, {ecs::type_id<WorldPosition>(), ecs::type_id<ecs::Parent>(), ecs::type_id<WorldOrigin>(), ecs::type_id<scene::PrefabTemplate>()}, {}, {}, true});
    if (!entity().valid()) {
        const ecs::Entity e = world_.create<WorldOrigin>();
        WorldOrigin& o = *world_.get<WorldOrigin>(e);
        o.ecef = start;
        o.frame_ecef = start;
        o.shift_distance = shift_distance;
        o.space = space == WorldSpace::Local ? WorldSpace::Geodetic : space;
    }
    if (const WorldOrigin held = state(); !scene::authored_frame(held.space, held.frame_ecef)) {
        ok_ = false;
        error_ = std::string(kNoFrame);
        core::emit(core::Severity::Error, "geo", error_);
        return;
    }
    if (!world_.has<scene::SceneOrigin>(entity())) (void)world_.add(entity(), ecs::type_id<scene::SceneOrigin>());
    const WorldOrigin st = state();
    space_ = st.space == WorldSpace::Local ? WorldSpace::Geodetic : st.space;
    origin_ecef_ = st.ecef;
    stamp(world_, entity());
    frame_ = space_ == WorldSpace::Flat ? g::LocalFrame{origin_ecef_, {}} : frame();
    have_origin_ = true;
    announced_ = st.ecef;
    shifts_ = st.shifts;
    restores_ = world_.restores();

    sim::System origin = sim::declared("geo-origin");
    origin.main = &FloatingOrigin::origin_system;
    origin.user = this;
    if (sim_.add(origin, &error_) == sim::kNoSystem) ok_ = false;

    sim::System transforms = sim::declared("geo-transforms");
    transforms.query = positioned_.get();
    transforms.each = &FloatingOrigin::transform_system;
    transforms.user = this;
    if (ok_ && sim_.add(transforms, &error_) == sim::kNoSystem) ok_ = false;
}

std::unique_ptr<FloatingOrigin> FloatingOrigin::flat(sim::Simulation& sim, const core::Vec3d& start, double shift_distance) {
    return std::make_unique<FloatingOrigin>(sim, start, shift_distance, WorldSpace::Flat);
}

FloatingOrigin::~FloatingOrigin() = default;

ecs::Entity FloatingOrigin::entity() const {
    for (ecs::ChunkView& v : origins_->chunks())
        if (v.count > 0) return v.entities()[0];
    return ecs::kNullEntity;
}

WorldOrigin FloatingOrigin::state() const {
    const ecs::Entity e = entity();
    if (!e.valid()) return WorldOrigin{};
    return *world_.get_read<WorldOrigin>(e);
}

g::LocalFrame FloatingOrigin::frame() const { return origin_frame(state()); }

void FloatingOrigin::request(const core::Vec3d& ecef) {
    const ecs::Entity e = entity();
    if (!e.valid()) return;
    WorldOrigin& o = *world_.get<WorldOrigin>(e);
    o.request = ecef;
    o.requested = true;
}

void FloatingOrigin::set_focus(ecs::Entity focus) {
    const ecs::Entity e = entity();
    if (e.valid()) world_.get<WorldOrigin>(e)->focus.id = focus.valid() ? focus.id() : 0;
}

void FloatingOrigin::set_shift_distance(double metres) {
    const ecs::Entity e = entity();
    if (e.valid()) world_.get<WorldOrigin>(e)->shift_distance = metres < 0 ? 0 : metres;
}

std::uint32_t FloatingOrigin::add_listener(OriginListener fn, void* user) {
    const std::uint32_t id = next_listener_++;
    listeners_.push_back(Listener{id, fn, user});
    return id;
}

void FloatingOrigin::remove_listener(std::uint32_t id) {
    for (std::size_t i = 0; i < listeners_.size(); ++i)
        if (listeners_[i].id == id) { listeners_.erase(listeners_.begin() + static_cast<std::ptrdiff_t>(i)); return; }
}

void FloatingOrigin::write_chunk(ecs::ChunkView& v) const {
    const std::span<const WorldPosition> pos = v.get_read<WorldPosition>();
    const std::span<scene::Transform> tr = v.get<scene::Transform>();
    if (space_ == WorldSpace::Flat) {
        for (std::uint32_t i = 0; i < v.count; ++i) {
            tr[i].position = {to_float(pos[i].ecef.x - origin_ecef_.x), to_float(pos[i].ecef.y - origin_ecef_.y), to_float(pos[i].ecef.z - origin_ecef_.z)};
            tr[i].rotation = {to_float(pos[i].rotation.x), to_float(pos[i].rotation.y), to_float(pos[i].rotation.z), to_float(pos[i].rotation.w)};
        }
        return;
    }
    for (std::uint32_t i = 0; i < v.count; ++i) {
        tr[i].position = to_render(frame_, pos[i].ecef);
        const core::Quatd q = local_rotation(frame_, pos[i]);
        tr[i].rotation = {to_float(q.x), to_float(q.y), to_float(q.z), to_float(q.w)};
    }
}

void FloatingOrigin::sync_transforms() {
    JAGE_PROFILE_ZONE("geo-sync-transforms", "geo");
    const ecs::Entity e = entity();
    have_origin_ = e.valid() && scene::authored_frame(world_.get_read<WorldOrigin>(e)->space, world_.get_read<WorldOrigin>(e)->frame_ecef);
    if (!have_origin_) return;
    const WorldOrigin st = state();
    space_ = st.space == WorldSpace::Local ? WorldSpace::Geodetic : st.space;
    origin_ecef_ = st.ecef;
    frame_ = space_ == WorldSpace::Flat ? g::LocalFrame{origin_ecef_, {}} : origin_frame(st);
    for (ecs::ChunkView& v : positioned_->chunks()) write_chunk(v);
    stamp(world_, e);
}

void FloatingOrigin::stamp(ecs::World& w, ecs::Entity e) {
    const WorldOrigin& o = *w.get_read<WorldOrigin>(e);
    const WorldSpace sp = o.space == WorldSpace::Local ? WorldSpace::Geodetic : o.space;
    scene::SceneOrigin* s = w.get<scene::SceneOrigin>(e);
    if (s != nullptr) {
        s->frame_ecef = sp == WorldSpace::Flat ? schema::Vec3d{} : o.frame_ecef;
        s->ecef = o.ecef;
        s->moves = o.shifts;
        s->space = sp;
    }
    scene::set_world_space(w, sp);
}

void FloatingOrigin::origin_system(ecs::World& w, const sim::Tick& t, void* user) {
    FloatingOrigin& self = *static_cast<FloatingOrigin*>(user);
    const ecs::Entity e = self.entity();
    self.have_origin_ = e.valid();
    if (!self.have_origin_) return;
    const WorldOrigin& o = *w.get_read<WorldOrigin>(e);
    const WorldSpace sp = o.space == WorldSpace::Local ? WorldSpace::Geodetic : o.space;
    self.space_ = sp;
    const core::Vec3d before_ecef = o.ecef;
    g::LocalFrame before = sp == WorldSpace::Flat ? scene::frame_at(WorldSpace::Flat, before_ecef) : origin_frame(o);
    const bool restore = w.restores() != self.restores_, written = !same_bits(o.ecef, self.announced_);
    self.restores_ = w.restores();
    core::Vec3d target{};
    bool move = false;
    const scene::SceneOrigin* stamped = w.get_read<scene::SceneOrigin>(e);
    const bool mapped = o.shifts != self.shifts_ && stamped != nullptr && stamped->moves == o.shifts && same_bits(stamped->ecef, o.ecef);
    if (written && !restore && mapped) {
        // rebase_origin_immediate moved the origin and mapped the world with it: the listeners alone still hear of the move
        OriginShift told;
        told.step = t.step;
        told.space = sp;
        told.from = sp == WorldSpace::Flat ? g::LocalFrame{self.announced_, {}} : g::enu_frame_at(self.announced_);
        told.to = before;
        self.announced_ = o.ecef;
        self.origin_ecef_ = o.ecef;
        JAGE_PROFILE_ZONE("geo-origin-shift", "geo");
        for (const Listener& l : self.listeners_) l.fn(told, l.user);
    } else if (written && !restore) {
        // a hand-written origin is a move from the announced one: the roots are written in its frame like any other
        before = sp == WorldSpace::Flat ? g::LocalFrame{self.announced_, {}} : g::enu_frame_at(self.announced_);
        target = o.ecef;
        move = true;
    } else if (written) {
        // the listeners re-base onto a restored origin; the world is not written
        OriginShift restored;
        restored.step = t.step;
        restored.restored = true;
        restored.space = sp;
        restored.from = sp == WorldSpace::Flat ? g::LocalFrame{self.announced_, {}} : g::enu_frame_at(self.announced_);
        restored.to = before;
        self.announced_ = o.ecef;
        self.origin_ecef_ = o.ecef;
        JAGE_PROFILE_ZONE("geo-origin-shift", "geo");
        for (const Listener& l : self.listeners_) l.fn(restored, l.user);
    }
    self.shifts_ = o.shifts;
    if (!move && o.requested) {
        target = o.request;
        move = true;
    } else if (!move && o.focus.id != 0) {
        const ecs::Entity f = ecs::Entity::from_id(o.focus.id);
        if (w.alive(f))
            if (const WorldPosition* p = w.get_read<WorldPosition>(f); p != nullptr && g::length(g::sub(p->ecef, o.ecef)) > o.shift_distance) {
                target = p->ecef;
                move = true;
            }
    }
    if (!move) {
        self.frame_ = before;
        self.origin_ecef_ = o.ecef;
        return;
    }
    WorldOrigin& wo = *w.get<WorldOrigin>(e);  // the only write: a step without a move leaves the column's change version alone
    wo.ecef = target;
    wo.request = {};
    wo.requested = false;
    ++wo.shifts;
    wo.shifted_at = t.step;
    self.origin_ecef_ = wo.ecef;
    self.frame_ = sp == WorldSpace::Flat ? g::LocalFrame{wo.ecef, {}} : origin_frame(wo);
    self.announced_ = wo.ecef;
    self.shifts_ = wo.shifts;
    // every root in the new frame before any system of the step reads one, the SceneOrigin with them
    for (ecs::ChunkView& v : self.positioned_->chunks()) self.write_chunk(v);
    // a root without a WorldPosition (a camera, a body only physics moves) keeps its place on the ground: the same rigid map
    if (sp == WorldSpace::Flat) {
        const core::Vec3d delta = g::sub(before.origin, wo.ecef);
        for (ecs::ChunkView& v : self.loose_->chunks()) {
            const std::span<scene::Transform> tr = v.get<scene::Transform>();
            for (std::uint32_t i = 0; i < v.count; ++i) {
                tr[i].position = {
                    to_float(static_cast<double>(tr[i].position.x) + delta.x),
                    to_float(static_cast<double>(tr[i].position.y) + delta.y),
                    to_float(static_cast<double>(tr[i].position.z) + delta.z),
                };
            }
        }
    } else {
        const core::Quatd turn = g::transfer_rotation(before, self.frame_);
        for (ecs::ChunkView& v : self.loose_->chunks()) {
            const std::span<scene::Transform> tr = v.get<scene::Transform>();
            for (std::uint32_t i = 0; i < v.count; ++i) {
                const core::Vec3d p = g::transfer(before, self.frame_, core::Vec3d{static_cast<double>(tr[i].position.x), static_cast<double>(tr[i].position.y), static_cast<double>(tr[i].position.z)});
                const schema::Quat& r = tr[i].rotation;
                const core::Quatd q = g::normalize(g::mul(turn, core::Quatd{static_cast<double>(r.x), static_cast<double>(r.y), static_cast<double>(r.z), static_cast<double>(r.w)}));
                tr[i].position = {to_float(p.x), to_float(p.y), to_float(p.z)};
                tr[i].rotation = {to_float(q.x), to_float(q.y), to_float(q.z), to_float(q.w)};
            }
        }
    }
    stamp(w, e);
    OriginShift shift;
    shift.step = t.step;
    shift.space = sp;
    shift.from = before;
    shift.to = self.frame_;
    map_affine_roots(w, shift);
    scene::run_origin_followers(w, scene::origin_map(sp, before.origin, self.origin_ecef_));
    JAGE_PROFILE_ZONE("geo-origin-shift", "geo");  // the listeners: renderer and physics caches re-based at the step boundary
    for (const Listener& l : self.listeners_) l.fn(shift, l.user);
}

void FloatingOrigin::transform_system(ecs::World&, ecs::ChunkView& v, const sim::Tick&, void* user) {
    const FloatingOrigin& self = *static_cast<const FloatingOrigin*>(user);
    if (!self.have_origin_) return;
    // chunks whose positions changed since their transforms were written (a move wrote them all at the step's start)
    if (v.change_version(ecs::type_id<WorldPosition>()) < v.change_version(ecs::type_id<scene::Transform>())) return;
    self.write_chunk(v);
}

namespace {
class OriginHost final : public sim::ScenarioData {
public:
    std::unique_ptr<FloatingOrigin> origin;
};
std::unique_ptr<sim::ScenarioData> build_origin_host(sim::Simulation& sim, ecs::World& world, std::string& error) {
    auto d = std::make_unique<OriginHost>();
    const WorldSpace sp = scene::world_space(world);
    if (sp == WorldSpace::Flat) d->origin = FloatingOrigin::flat(sim);
    else d->origin = std::make_unique<FloatingOrigin>(sim);
    if (!d->origin->valid()) { error = d->origin->error(); return nullptr; }
    return d;
}
const sim::RunHostRegistration g_origin_host{sim::RunHost{kFloatingOriginHost, "the systems of a floating origin (play mode of a scene on the earth)", &build_origin_host}};
}  // namespace

}  // namespace jage::geo
