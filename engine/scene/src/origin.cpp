#include "jage/scene/origin.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/sim/sim.hpp"

// Contraction off: derived Transform columns are hashed, so every operation rounds on its own.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

JAGE_SYSTEM("geo-transforms", "geo") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(999'999'999);  // after game systems, before `transform` composes LocalToWorld
    s.reads<jage::scene::WorldPosition>().writes<jage::scene::Transform>().doc(
        "writes the float Transform of every positioned entity relative to the origin (or in world axes on a Flat server); unchanged chunks are skipped");
}

namespace jage::scene {
namespace g = core::geo;

namespace {
double dbl(float v) noexcept { return static_cast<double>(v); }
float to_float(double v) noexcept {
    constexpr double kMax = static_cast<double>(std::numeric_limits<float>::max());
    if (v > kMax) return std::numeric_limits<float>::infinity();
    if (v < -kMax) return -std::numeric_limits<float>::infinity();
    return static_cast<float>(v);
}
g::Mat3d identity_mat3() noexcept {
    g::Mat3d m{};
    m.m[0] = 1;
    m.m[4] = 1;
    m.m[8] = 1;
    return m;
}

constinit thread_local std::uint64_t t_searches = 0;

// The archetypes of a world that have a singleton's type, kept per thread until the world makes another archetype. Of several rows every
// thread takes the first in the archetypes' order.
struct SingleSeen {
    std::uint64_t world = 0, structure = 0;
    std::size_t archetypes = 0, carriers = 0;
    std::array<const ecs::Archetype*, 4> carrier{};  // more of them: each lookup goes over all archetypes
};

template <typename T>
const T* find_single(const ecs::World& world) noexcept {
    thread_local std::array<SingleSeen, 4> seen;
    SingleSeen& s = seen[world.id() % seen.size()];
    const auto held = [&world](const ecs::Archetype& a) -> const T* {
        for (std::uint32_t c = 0; c < a.chunk_count(); ++c)
            if (a.chunk_rows(c) > 0) return world.get_read<T>(a.entity_at(c, 0));
        return nullptr;
    };
    if (s.world != world.id() || s.structure != world.structure() || s.archetypes != world.archetype_count() || s.carriers > s.carrier.size()) {
        ++t_searches;
        s = SingleSeen{world.id(), world.structure(), world.archetype_count(), 0, {}};
        const T* first = nullptr;
        for (const std::unique_ptr<ecs::Archetype>& a : world.archetypes()) {
            if (!a->has(ecs::type_id<T>())) continue;
            if (s.carriers < s.carrier.size()) s.carrier[s.carriers] = a.get();
            ++s.carriers;
            if (first == nullptr) first = held(*a);
        }
        return first;
    }
    for (std::size_t i = 0; i < s.carriers; ++i)
        if (const T* found = held(*s.carrier[i])) return found;
    return nullptr;
}
}  // namespace

g::LocalFrame frame_at(WorldSpace space, const core::Vec3d& origin) noexcept {
    if (space != WorldSpace::Flat) return g::enu_frame_at(origin);
    g::LocalFrame f{origin, {}};
    f.enu.m[0] = 1;   // east is x
    f.enu.m[5] = -1;  // north is -z
    f.enu.m[7] = 1;   // up is y
    return f;
}

bool authored_frame(WorldSpace space, const core::Vec3d& f) noexcept {
    if (space == WorldSpace::Flat) return true;
    return std::isfinite(f.x) && std::isfinite(f.y) && std::isfinite(f.z) && !(f.x == 0 && f.y == 0 && f.z == 0);
}

const SceneOrigin* find_scene_origin(const ecs::World& world) noexcept { return find_single<SceneOrigin>(world); }
std::uint64_t origin_searches() noexcept { return t_searches; }

WorldSpace world_space(const ecs::World& world) noexcept {
    if (const SceneOrigin* o = find_scene_origin(world)) return o->space;
    const WorldSpaceConfig* c = find_single<WorldSpaceConfig>(world);
    return c != nullptr ? c->space : WorldSpace::Local;
}

void set_world_space(ecs::World& world, WorldSpace space) {
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<WorldSpaceConfig>()}, {}, {}, {}, true});
    for (ecs::ChunkView& v : q.chunks())
        if (v.count > 0) {
            v.get<WorldSpaceConfig>()[0].space = space;
            return;
        }
    const ecs::Entity e = world.create<WorldSpaceConfig>();
    world.get<WorldSpaceConfig>(e)->space = space;
}

schema::Vec3 to_local(const SceneOrigin& origin, const core::Vec3d& world_pos) noexcept {
    if (origin.space == WorldSpace::Flat) {
        return {to_float(world_pos.x - origin.ecef.x), to_float(world_pos.y - origin.ecef.y), to_float(world_pos.z - origin.ecef.z)};
    }
    return scene::to_local(g::enu_frame_at(origin.ecef), world_pos);
}

schema::Vec3 to_local(const g::LocalFrame& level, const core::Vec3d& ecef) noexcept {
    const core::Vec3d l = g::to_local(level, ecef);
    return {to_float(l.x), to_float(l.y), to_float(l.z)};
}

schema::Quat to_local_rotation(const SceneOrigin& origin, const WorldPosition& wp) noexcept {
    if (origin.space == WorldSpace::Flat) {
        return {to_float(wp.rotation.x), to_float(wp.rotation.y), to_float(wp.rotation.z), to_float(wp.rotation.w)};
    }
    const g::LocalFrame f = g::enu_frame_at(origin.ecef);
    const g::LocalFrame here = g::enu_frame_at(wp.ecef);
    const core::Quatd q = g::normalize(g::mul(g::transfer_rotation(here, f), wp.rotation));
    return {to_float(q.x), to_float(q.y), to_float(q.z), to_float(q.w)};
}

core::Vec3d to_world(const SceneOrigin& origin, schema::Vec3 local_pos) noexcept {
    const core::Vec3d l{dbl(local_pos.x), dbl(local_pos.y), dbl(local_pos.z)};
    if (origin.space == WorldSpace::Flat) {
        return {origin.ecef.x + l.x, origin.ecef.y + l.y, origin.ecef.z + l.z};
    }
    return g::from_local(g::enu_frame_at(origin.ecef), l);
}

core::Quatd to_world_rotation(const SceneOrigin& origin, const core::Vec3d& world_pos, schema::Quat local_rot) noexcept {
    const core::Quatd q{dbl(local_rot.x), dbl(local_rot.y), dbl(local_rot.z), dbl(local_rot.w)};
    if (origin.space == WorldSpace::Flat) return g::normalize(q);
    const g::LocalFrame f = g::enu_frame_at(origin.ecef);
    const g::LocalFrame here = g::enu_frame_at(world_pos);
    return g::normalize(g::mul(g::transfer_rotation(f, here), q));
}

core::Vec3d to_world(const ecs::World& world, schema::Vec3 local_pos) noexcept {
    const SceneOrigin* o = find_scene_origin(world);
    return o != nullptr ? to_world(*o, local_pos) : core::Vec3d{dbl(local_pos.x), dbl(local_pos.y), dbl(local_pos.z)};
}

schema::Vec3 to_local(const ecs::World& world, const core::Vec3d& world_pos) noexcept {
    const SceneOrigin* o = find_scene_origin(world);
    return o != nullptr ? to_local(*o, world_pos) : schema::Vec3{to_float(world_pos.x), to_float(world_pos.y), to_float(world_pos.z)};
}

WorldPosition to_world(const SceneOrigin* origin, schema::Vec3 position, schema::Quat rotation) noexcept {
    WorldPosition at;
    if (origin != nullptr) {
        at.ecef = to_world(*origin, position);
        at.rotation = to_world_rotation(*origin, at.ecef, rotation);
    } else {
        at.ecef = {dbl(position.x), dbl(position.y), dbl(position.z)};
        at.rotation = {dbl(rotation.x), dbl(rotation.y), dbl(rotation.z), dbl(rotation.w)};
    }
    return at;
}

Transform to_local(const SceneOrigin* origin, const WorldPosition& at) noexcept {
    Transform t;
    if (origin != nullptr) {
        t.position = to_local(*origin, at.ecef);
        t.rotation = to_local_rotation(*origin, at);
    } else {
        t.position = {to_float(at.ecef.x), to_float(at.ecef.y), to_float(at.ecef.z)};
        t.rotation = {to_float(at.rotation.x), to_float(at.rotation.y), to_float(at.rotation.z), to_float(at.rotation.w)};
    }
    return t;
}

core::Vec3d to_world_direction(const ecs::World& world, schema::Vec3 local) noexcept {
    const core::Vec3d l{dbl(local.x), dbl(local.y), dbl(local.z)};
    const SceneOrigin* o = find_scene_origin(world);
    if (o == nullptr || o->space == WorldSpace::Flat) return l;
    g::LocalFrame f = g::enu_frame_at(o->ecef);
    f.origin = {};
    return g::from_local(f, l);
}

schema::Vec3 to_local_direction(const ecs::World& world, const core::Vec3d& direction) noexcept {
    const SceneOrigin* o = find_scene_origin(world);
    if (o == nullptr || o->space == WorldSpace::Flat) return {to_float(direction.x), to_float(direction.y), to_float(direction.z)};
    g::LocalFrame f = g::enu_frame_at(o->ecef);
    f.origin = {};
    return scene::to_local(f, direction);
}

bool root_place(const ecs::World& world, ecs::Entity root, WorldPosition& out) noexcept {
    if (const WorldPosition* wp = world.get_read<WorldPosition>(root)) {
        out = *wp;
        return true;
    }
    const Transform* t = world.get_read<Transform>(root);
    if (t == nullptr) return false;
    out = to_world(find_scene_origin(world), t->position, t->rotation);
    return true;
}

bool place_root(ecs::World& world, ecs::Entity root, const WorldPosition& at) noexcept {
    WorldPosition* wp = world.get<WorldPosition>(root);
    if (wp != nullptr) *wp = at;
    Transform* t = world.get<Transform>(root);
    if (t == nullptr) return wp != nullptr;
    const Transform local = to_local(find_scene_origin(world), at);
    t->position = local.position;
    t->rotation = local.rotation;
    return true;
}

bool place_root_local(ecs::World& world, ecs::Entity root, schema::Vec3 position, schema::Quat rotation) noexcept {
    if (world.has<WorldPosition>(root)) {
        const SceneOrigin* o = find_scene_origin(world);
        if (o == nullptr && world_space(world) == WorldSpace::Geodetic) return false;
        *world.get<WorldPosition>(root) = to_world(o, position, rotation);
    }
    Transform* t = world.get<Transform>(root);
    if (t == nullptr) return world.has<WorldPosition>(root);
    t->position = position;
    t->rotation = rotation;
    return true;
}

bool place_of(const ecs::World& world, ecs::Entity entity, schema::Vec3d& out) noexcept {
    if (world.has<ecs::Parent>(entity)) {
        const Transform* t = world.get_read<Transform>(entity);
        if (t == nullptr) return false;
        out = {dbl(t->position.x), dbl(t->position.y), dbl(t->position.z)};
        return true;
    }
    WorldPosition at;
    if (!root_place(world, entity, at)) return false;
    out = at.ecef;
    return true;
}

bool move_to(ecs::World& world, ecs::Entity entity, const schema::Vec3d& at) noexcept {
    if (world.has<ecs::Parent>(entity)) {
        Transform* t = world.get<Transform>(entity);
        if (t == nullptr) return false;
        t->position = {to_float(at.x), to_float(at.y), to_float(at.z)};
        return true;
    }
    WorldPosition now;
    if (!root_place(world, entity, now)) return false;
    now.ecef = at;
    return place_root(world, entity, now);
}

namespace {
core::Vec3d turned_by(const AffineTransform& a, const core::Vec3d& p) noexcept {
    const double* m = a.matrix;
    return {m[0] * p.x + m[3] * p.y + m[6] * p.z, m[1] * p.x + m[4] * p.y + m[7] * p.z, m[2] * p.x + m[5] * p.y + m[8] * p.z};
}
}  // namespace

bool carried_place(const ecs::World& world, ecs::Entity child, WorldPosition& out) noexcept {
    constexpr int kMostLevels = 1024;
    core::Vec3d p{};
    core::Quatd q{};
    ecs::Entity at = child;
    WorldPosition root;
    for (int level = 0; level < kMostLevels; ++level) {
        const Transform* t = world.get_read<Transform>(at);
        if (t == nullptr) return false;
        const core::Vec3d scaled{dbl(t->scale.x) * p.x, dbl(t->scale.y) * p.y, dbl(t->scale.z) * p.z};
        const AffineTransform* affine = world.get_read<AffineTransform>(at);  // it wins over the Transform
        const ecs::Entity up = ecs::parent_of(world, at);
        if (up.valid()) {
            const core::Quatd turn = g::normalize({dbl(t->rotation.x), dbl(t->rotation.y), dbl(t->rotation.z), dbl(t->rotation.w)});
            const core::Vec3d on = affine != nullptr ? turned_by(*affine, p) : g::rotate(turn, scaled);
            p = affine != nullptr ? core::Vec3d{affine->matrix[9] + on.x, affine->matrix[10] + on.y, affine->matrix[11] + on.z}
                                  : core::Vec3d{dbl(t->position.x) + on.x, dbl(t->position.y) + on.y, dbl(t->position.z) + on.z};
            q = g::mul(turn, q);
            at = up;
            continue;
        }
        if (!root_place(world, at, root)) return false;
        const core::Quatd turn = g::normalize(root.rotation);
        const SceneOrigin* o = find_scene_origin(world);
        const bool level_frames = world_space(world) == WorldSpace::Geodetic;
        const g::LocalFrame here = level_frames ? g::enu_frame_at(root.ecef) : g::LocalFrame{};
        core::Vec3d way = affine != nullptr ? turned_by(*affine, p) : g::rotate(turn, scaled);
        // an AffineTransform's axes are the origin's, a rotation's those of the level at the root
        if (level_frames) way = g::mul_transposed(g::engine_rotation(affine != nullptr && o != nullptr ? g::enu_frame_at(o->ecef) : here), way);
        out.ecef = {root.ecef.x + way.x, root.ecef.y + way.y, root.ecef.z + way.z};
        out.rotation = g::mul(turn, q);
        if (level_frames) out.rotation = g::mul(g::transfer_rotation(here, g::enu_frame_at(out.ecef)), out.rotation);
        out.rotation = g::normalize(out.rotation);
        return true;
    }
    return false;
}

void map_affine(AffineTransform& a, const g::Mat3d& turn, const core::Vec3d& to) noexcept {
    for (int col = 0; col < 9; col += 3) {
        const core::Vec3d axis = g::mul(turn, core::Vec3d{a.matrix[col], a.matrix[col + 1], a.matrix[col + 2]});
        a.matrix[col] = axis.x;
        a.matrix[col + 1] = axis.y;
        a.matrix[col + 2] = axis.z;
    }
    a.matrix[9] = to.x;
    a.matrix[10] = to.y;
    a.matrix[11] = to.z;
}

bool from_authored(const ecs::World& world, const core::Vec3d& authored, schema::Vec3& position, schema::Quat& rotation) noexcept {
    const SceneOrigin* o = find_scene_origin(world);
    if (o == nullptr || !authored_frame(o->space, o->frame_ecef)) return false;
    if (o->space == WorldSpace::Flat) {  // authored in the world's coordinates, whatever the frame says
        position = to_local(*o, authored);
        return true;
    }
    if (std::memcmp(&o->frame_ecef, &o->ecef, sizeof o->ecef) == 0) return false;
    const g::LocalFrame from = g::enu_frame_at(o->frame_ecef), to = g::enu_frame_at(o->ecef);
    const core::Vec3d p = g::transfer(from, to, authored);
    const core::Quatd q = g::normalize(g::mul(g::transfer_rotation(from, to), {dbl(rotation.x), dbl(rotation.y), dbl(rotation.z), dbl(rotation.w)}));
    position = {to_float(p.x), to_float(p.y), to_float(p.z)};
    rotation = {to_float(q.x), to_float(q.y), to_float(q.z), to_float(q.w)};
    return true;
}

void place_authored(ecs::World& world, ecs::Entity root, const core::Vec3d* exact) noexcept {
    const SceneOrigin* o = find_scene_origin(world);
    // a template's root keeps its authored offset: its copies are placed, not the template
    if (o == nullptr || world.has<ecs::Parent>(root) || world.has<PrefabTemplate>(root)) return;
    if (world.has<WorldPosition>(root)) {
        lead_transform(world, root);
    } else if (const Transform* t = world.get_read<Transform>(root)) {
        Transform at = *t;
        if (!from_authored(world, exact != nullptr ? *exact : core::Vec3d{dbl(t->position.x), dbl(t->position.y), dbl(t->position.z)}, at.position, at.rotation)) return;
        *world.get<Transform>(root) = at;
    }
    if (AffineTransform* a = world.get<AffineTransform>(root)) {
        const WorldPosition* wp = world.get_read<WorldPosition>(root);
        const core::Vec3d was{a->matrix[9], a->matrix[10], a->matrix[11]};
        if (o->space == WorldSpace::Flat) {
            map_affine(*a, identity_mat3(), g::sub(wp != nullptr ? wp->ecef : was, o->ecef));
        } else {
            const g::LocalFrame from = g::enu_frame_at(o->frame_ecef), to = g::enu_frame_at(o->ecef);
            map_affine(*a, g::to_matrix(g::transfer_rotation(from, to)), wp != nullptr ? g::to_local(to, wp->ecef) : g::transfer(from, to, was));
        }
    }
}

void GridFrame::update(const ecs::World& world) noexcept {
    const SceneOrigin* o = find_scene_origin(world);
    const bool level = o != nullptr && o->space != WorldSpace::Flat;
    const core::Vec3d ecef = o != nullptr ? o->ecef : core::Vec3d{};
    const core::Vec3d frame = level && authored_frame(o->space, o->frame_ecef) ? o->frame_ecef : ecef;
    const auto same = [](const core::Vec3d& a, const core::Vec3d& b) { return a.x == b.x && a.y == b.y && a.z == b.z; };
    if (level == level_ && same(ecef, ecef_) && same(frame, frame_)) return;
    level_ = level;
    ecef_ = ecef;
    frame_ = frame;
    moved_ = level && !same(ecef, frame);
    if (!level) return;
    authored_ = g::enu_frame_at(frame);
    now_ = moved_ ? g::enu_frame_at(ecef) : authored_;
}

core::Vec3d GridFrame::from_local(schema::Vec3 position) const noexcept {
    const core::Vec3d l{dbl(position.x), dbl(position.y), dbl(position.z)};
    if (!level_) return {ecef_.x + l.x, ecef_.y + l.y, ecef_.z + l.z};
    return moved_ ? g::transfer(now_, authored_, l) : l;
}

core::Vec3d GridFrame::from_world(const core::Vec3d& place) const noexcept { return level_ ? g::to_local(authored_, place) : place; }
core::Vec3d GridFrame::to_world(const core::Vec3d& authored) const noexcept { return level_ ? g::from_local(authored_, authored) : authored; }

core::Quatd GridFrame::to_world_rotation(const core::Vec3d& place, schema::Quat authored) const noexcept {
    const core::Quatd q{dbl(authored.x), dbl(authored.y), dbl(authored.z), dbl(authored.w)};
    return level_ ? g::normalize(g::mul(g::transfer_rotation(authored_, g::enu_frame_at(place)), q)) : q;
}

namespace {
// How a root's Transform differs from the one its WorldPosition names under the origin `o`, null for a world without one.
struct Apart {
    schema::Vec3 position{};
    schema::Quat rotation{};
    bool moved = false, turned = false;
};
Apart apart(const SceneOrigin* o, const Transform& t, const WorldPosition& now) noexcept {
    Apart out;
    const schema::Quatd& r = now.rotation;
    out.position = o != nullptr ? to_local(*o, now.ecef) : schema::Vec3{to_float(now.ecef.x), to_float(now.ecef.y), to_float(now.ecef.z)};
    out.rotation = o != nullptr ? to_local_rotation(*o, now) : schema::Quat{to_float(r.x), to_float(r.y), to_float(r.z), to_float(r.w)};
    out.moved = out.position.x != t.position.x || out.position.y != t.position.y || out.position.z != t.position.z;
    out.turned = out.rotation.x != t.rotation.x || out.rotation.y != t.rotation.y || out.rotation.z != t.rotation.z || out.rotation.w != t.rotation.w;
    return out;
}
WorldPosition followed(const SceneOrigin* o, const Apart& a, const Transform& t, WorldPosition at) noexcept {
    if (a.moved) at.ecef = o != nullptr ? to_world(*o, t.position) : core::Vec3d{dbl(t.position.x), dbl(t.position.y), dbl(t.position.z)};
    if (!a.turned && (o == nullptr || o->space == WorldSpace::Flat)) return at;
    at.rotation = o != nullptr ? to_world_rotation(*o, at.ecef, t.rotation) : schema::Quatd{dbl(t.rotation.x), dbl(t.rotation.y), dbl(t.rotation.z), dbl(t.rotation.w)};
    return at;
}
bool transform_apart(const ecs::World& world, ecs::Entity root, Apart& out) noexcept {
    const Transform* t = world.get_read<Transform>(root);
    const WorldPosition* now = world.get_read<WorldPosition>(root);
    if (t == nullptr || now == nullptr || world.has<ecs::Parent>(root)) return false;
    const SceneOrigin* o = find_scene_origin(world);
    if (o == nullptr && world_space(world) == WorldSpace::Geodetic) return false;
    out = apart(o, *t, *now);
    return true;
}
// Calls fn(row, transform, place) for the rows of a chunk of roots with both columns.
template <typename Fn>
void each_placed_row(ecs::ChunkView& chunk, std::span<const std::uint64_t> rows, Fn&& fn) {
    const auto* t = static_cast<const Transform*>(chunk.column_read(ecs::type_id<Transform>()));
    const auto* at = static_cast<const WorldPosition*>(chunk.column_read(ecs::type_id<WorldPosition>()));
    if (t == nullptr || at == nullptr || chunk.archetype->has(ecs::type_id<ecs::Parent>())) return;
    for (std::size_t w = 0; w < rows.size(); ++w)
        for (std::uint64_t m = rows[w]; m != 0; m &= m - 1) {
            const std::size_t r = w * 64 + static_cast<std::size_t>(std::countr_zero(m));
            if (r < chunk.count) fn(r, t[r], at[r]);
        }
}
}  // namespace

void lead_transform(ecs::World& world, ecs::Entity root) noexcept {
    Apart a;
    if (!world.has<WorldPosition>(root) || world_space(world) == WorldSpace::Local || !transform_apart(world, root, a) || (!a.moved && !a.turned)) return;
    Transform& t = *world.get<Transform>(root);
    t.position = a.position;
    t.rotation = a.rotation;
}

bool follow_transform(ecs::World& world, ecs::Entity root) noexcept {
    Apart a;
    if (!transform_apart(world, root, a)) return false;
    if (!a.moved && !a.turned) return true;
    const WorldPosition at = followed(find_scene_origin(world), a, *world.get_read<Transform>(root), *world.get_read<WorldPosition>(root));
    *world.get<WorldPosition>(root) = at;
    return true;
}

void lead_transforms(const ecs::World& world, ecs::ChunkView& chunk, std::span<const std::uint64_t> rows) noexcept {
    const SceneOrigin* o = find_scene_origin(world);
    const WorldSpace space = o != nullptr ? o->space : world_space(world);
    if (space == WorldSpace::Local || (o == nullptr && space == WorldSpace::Geodetic)) return;
    Transform* out = nullptr;
    each_placed_row(chunk, rows, [&](std::size_t r, const Transform& t, const WorldPosition& at) {
        const Apart a = apart(o, t, at);
        if (!a.moved && !a.turned) return;
        if (out == nullptr) out = static_cast<Transform*>(chunk.column(ecs::type_id<Transform>()));
        out[r].position = a.position;
        out[r].rotation = a.rotation;
    });
}

void follow_transforms(const ecs::World& world, ecs::ChunkView& chunk, std::span<const std::uint64_t> rows) noexcept {
    const SceneOrigin* o = find_scene_origin(world);
    if (o == nullptr && world_space(world) == WorldSpace::Geodetic) return;
    WorldPosition* out = nullptr;
    each_placed_row(chunk, rows, [&](std::size_t r, const Transform& t, const WorldPosition& at) {
        const Apart a = apart(o, t, at);
        if (!a.moved && !a.turned) return;
        if (out == nullptr) out = static_cast<WorldPosition*>(chunk.column(ecs::type_id<WorldPosition>()));
        out[r] = followed(o, a, t, at);
    });
}

void sync_world_transforms(ecs::World& world) {
    JAGE_PROFILE_ZONE("geo-transforms", "geo");
    const SceneOrigin* origin = find_scene_origin(world);
    const WorldSpace space = origin != nullptr ? origin->space : world_space(world);
    if (origin == nullptr && space != WorldSpace::Flat) return;
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<WorldPosition>(), ecs::type_id<Transform>()}, {ecs::type_id<ecs::Parent>()}, {}, {}, true});
    const g::LocalFrame frame = origin != nullptr && space == WorldSpace::Geodetic ? g::enu_frame_at(origin->ecef) : g::LocalFrame{};
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const WorldPosition> pos = v.get_read<WorldPosition>();
        const std::span<Transform> tr = v.get<Transform>();
        if (origin == nullptr) {
            for (std::uint32_t i = 0; i < v.count; ++i) {
                tr[i].position = {to_float(pos[i].ecef.x), to_float(pos[i].ecef.y), to_float(pos[i].ecef.z)};
                tr[i].rotation = {to_float(pos[i].rotation.x), to_float(pos[i].rotation.y), to_float(pos[i].rotation.z), to_float(pos[i].rotation.w)};
            }
        } else if (space == WorldSpace::Flat) {
            for (std::uint32_t i = 0; i < v.count; ++i) {
                tr[i].position = {to_float(pos[i].ecef.x - origin->ecef.x), to_float(pos[i].ecef.y - origin->ecef.y), to_float(pos[i].ecef.z - origin->ecef.z)};
                tr[i].rotation = {to_float(pos[i].rotation.x), to_float(pos[i].rotation.y), to_float(pos[i].rotation.z), to_float(pos[i].rotation.w)};
            }
        } else {
            for (std::uint32_t i = 0; i < v.count; ++i) {
                const core::Vec3d l = g::to_local(frame, pos[i].ecef);
                tr[i].position = {to_float(l.x), to_float(l.y), to_float(l.z)};
                const g::LocalFrame here = g::enu_frame_at(pos[i].ecef);
                const core::Quatd rq = g::normalize(g::mul(g::transfer_rotation(here, frame), pos[i].rotation));
                tr[i].rotation = {to_float(rq.x), to_float(rq.y), to_float(rq.z), to_float(rq.w)};
            }
        }
    }
}

OriginMap origin_map(WorldSpace space, const core::Vec3d& from, const core::Vec3d& to) noexcept {
    if (space == WorldSpace::Flat) return {space, identity_mat3(), g::sub(from, to), {0, 0, 0, 1}};
    const g::LocalFrame a = g::enu_frame_at(from), b = g::enu_frame_at(to);
    return {space, g::mul(g::engine_rotation(b), g::transpose(g::engine_rotation(a))), g::transfer(a, b, core::Vec3d{}), g::transfer_rotation(a, b)};
}

core::Vec3d OriginMap::point(const core::Vec3d& p) const noexcept { return g::add(g::mul(axes, p), offset); }
core::Vec3d OriginMap::before(const core::Vec3d& mapped) const noexcept { return g::mul_transposed(axes, g::sub(mapped, offset)); }

schema::Vec3 OriginMap::point(schema::Vec3 p) const noexcept {
    const core::Vec3d q = point(core::Vec3d{dbl(p.x), dbl(p.y), dbl(p.z)});
    return {static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z)};
}

schema::Vec3 OriginMap::direction(schema::Vec3 d) const noexcept {
    const core::Vec3d q = g::mul(axes, core::Vec3d{dbl(d.x), dbl(d.y), dbl(d.z)});
    return {static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z)};
}

schema::Quat OriginMap::rotation(schema::Quat q) const noexcept {
    const core::Quatd r = g::normalize(g::mul(turn, core::Quatd{dbl(q.x), dbl(q.y), dbl(q.z), dbl(q.w)}));
    return {static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.z), static_cast<float>(r.w)};
}

namespace {
std::vector<OriginFollower>& origin_followers() {
    static std::vector<OriginFollower> all;
    return all;
}
}  // namespace

bool add_origin_follower(OriginFollower follower) {
    origin_followers().push_back(follower);
    return true;
}

void run_origin_followers(ecs::World& world, const OriginMap& map) {
    for (const OriginFollower follower : origin_followers()) follower(world, map);
}

namespace {
std::vector<PlaceMapper>& place_mappers() {
    static std::vector<PlaceMapper> all;
    return all;
}
}  // namespace

bool add_place_mapper(PlaceMapper mapper) {
    place_mappers().push_back(mapper);
    return true;
}

void map_places(ecs::World& world, ecs::Entity entity, std::span<const ecs::TypeId> written, bool child, const OriginMap* map, std::vector<std::string>& names) {
    for (const PlaceMapper mapper : place_mappers()) mapper(world, entity, written, child, map, names);
}

OriginWatch::OriginWatch(ecs::World& world)
    : query_(std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<SceneOrigin>()}, {}, {}, {}, true})), world_(&world), restores_(world.restores()) {}
OriginWatch::~OriginWatch() = default;

bool OriginWatch::moved() {
    restored_ = world_->restores() != restores_;
    restores_ = world_->restores();
    for (ecs::ChunkView& v : query_->chunks()) {
        if (v.count == 0) continue;
        const SceneOrigin& so = v.get_read<SceneOrigin>()[0];
        const core::Vec3d now{so.ecef.x, so.ecef.y, so.ecef.z};
        const WorldSpace now_space = so.space;
        frame_ = now_space == WorldSpace::Flat ? core::Vec3d{} : core::Vec3d{so.frame_ecef.x, so.frame_ecef.y, so.frame_ecef.z};
        const bool had = have_;
        const core::Vec3d before = kept_;
        const WorldSpace before_space = space_;
        kept_ = now;
        space_ = now_space;
        have_ = true;
        if (!had || (std::memcmp(&before, &now, sizeof now) == 0 && before_space == now_space)) return false;
        map_ = origin_map(now_space, before, now);
        return true;
    }
    return false;
}

core::Vec3d OriginWatch::map(const core::Vec3d& kept) const noexcept { return map_.point(kept); }
schema::Vec3 OriginWatch::map(schema::Vec3 kept) const noexcept { return map_.point(kept); }
schema::Vec3 OriginWatch::map_direction(schema::Vec3 kept) const noexcept { return map_.direction(kept); }
schema::Quat OriginWatch::map_rotation(schema::Quat kept) const noexcept { return map_.rotation(kept); }

void OriginWatch::map_matrix(float m[16]) const noexcept {
    // columns 0 to 2 turn, column 3 is a point
    for (int c = 0; c < 4; ++c) {
        const schema::Vec3 v{m[c * 4], m[c * 4 + 1], m[c * 4 + 2]};
        const schema::Vec3 o = c == 3 ? map(v) : map_direction(v);
        m[c * 4] = o.x;
        m[c * 4 + 1] = o.y;
        m[c * 4 + 2] = o.z;
    }
}

}  // namespace jage::scene
