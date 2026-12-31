// Running tweens across a move of the origin: what a root's position and rotation tracks hold is in Transform coordinates.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>

#include "internal.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::tween::detail {
namespace {

constexpr double D(float f) noexcept { return static_cast<double>(f); }

// Where an entity stood in the old frame: the axes outside a track's mask are the entity's, not the track's.
struct Stood {
    core::Vec3d at{};
    schema::Quat rotation{};
};
Stood stood(const ecs::World& world, const scene::OriginMap& m, ecs::Entity e, const scene::Transform& t, bool root) {
    // the roots stand in the new frame already
    const ParentWorld pw = root ? ParentWorld{} : parent_world_of(world, e);
    const schema::Vec3 p = world_point(pw, t.position);
    const schema::Quat back{static_cast<float>(-m.turn.x), static_cast<float>(-m.turn.y), static_cast<float>(-m.turn.z), static_cast<float>(m.turn.w)};
    return {m.before({D(p.x), D(p.y), D(p.z)}), quat_normalize(quat_mul(back, world_rotation(pw, t.rotation)))};
}

schema::Vec3 mapped_point(const scene::OriginMap& m, schema::Vec3 v, std::uint8_t mask, const Stood& was) noexcept {
    const core::Vec3d q = m.point(core::Vec3d{(mask & kAxisX) != 0 ? D(v.x) : was.at.x, (mask & kAxisY) != 0 ? D(v.y) : was.at.y, (mask & kAxisZ) != 0 ? D(v.z) : was.at.z});
    return {static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z)};
}

// The same orientation in the new axes, of its two sets of angles the one nearest the old, whole turns kept.
schema::Quat mapped_degrees(const scene::OriginMap& m, schema::Quat deg, std::uint8_t mask, const Stood& stood_at) noexcept {
    if (mask != kAxisXYZ) {
        const schema::Vec3 all = merge_masked_euler(stood_at.rotation, {deg.x, deg.y, deg.z}, {deg.x, deg.y, deg.z}, mask);
        deg = {all.x, all.y, all.z, 0};
    }
    const schema::Vec3 e = quat_euler(m.rotation(euler_quat(D(deg.x), D(deg.y), D(deg.z))));
    const double old[3] = {D(deg.x), D(deg.y), D(deg.z)};
    const double sets[2][3] = {{D(e.x), D(e.y), D(e.z)}, {180.0 - D(e.x), D(e.y) + 180.0, D(e.z) + 180.0}};
    double off[2][3] = {}, sum[2] = {};
    for (int s = 0; s < 2; ++s)
        for (int i = 0; i < 3; ++i) {
            off[s][i] = std::remainder(sets[s][i] - old[i], 360.0);
            sum[s] += std::fabs(off[s][i]);
        }
    const double* d = sum[1] < sum[0] ? off[1] : off[0];
    return {static_cast<float>(old[0] + d[0]), static_cast<float>(old[1] + d[1]), static_cast<float>(old[2] + d[2]), 0};
}

void map_rotation(const scene::OriginMap& m, const TweenClock& c, schema::Quat& from, schema::Quat& to, const Stood& stood_at) noexcept {
    if (m.space == scene::WorldSpace::Flat) return;
    if ((c.flags & kFlagEuler) == 0) {
        from = m.rotation(from);
        to = m.rotation(to);
        return;
    }
    const schema::Quat was = from;
    from = mapped_degrees(m, from, c.axis_mask, stood_at);
    // an Incremental track adds its step in every loop, so the step stays what it was
    if (c.loop == static_cast<std::uint8_t>(Loop::Incremental)) to = {from.x + (to.x - was.x), from.y + (to.y - was.y), from.z + (to.z - was.z), 0};
    else to = mapped_degrees(m, to, c.axis_mask, stood_at);
}

// Whether a field track of a root's Transform holds a place: its position, one axis of it, or in a turning frame its rotation.
bool place_field(const TweenFieldTrack& k, bool turns) noexcept {
    const std::size_t at = k.offset, position = offsetof(scene::Transform, position);
    const auto kind = static_cast<schema::Kind>(k.kind);
    if (kind == schema::Kind::Quat && at == offsetof(scene::Transform, rotation)) return turns;
    return (kind == schema::Kind::Vec3 && at == position) || (kind == schema::Kind::F32 && at >= position && at < position + sizeof(schema::Vec3));
}

// A field track of a root's Transform: its position, one axis of it, or its rotation.
void map_field(const scene::OriginMap& m, TweenFieldTrack& k, const Stood& stood_at) noexcept {
    const std::size_t at = k.offset, position = offsetof(scene::Transform, position);
    const auto kind = static_cast<schema::Kind>(k.kind);
    if (kind == schema::Kind::Quat && at == offsetof(scene::Transform, rotation)) {
        if (m.space == scene::WorldSpace::Flat) return;
        for (double* v : {k.from, k.to}) {
            const schema::Quat q = m.rotation({static_cast<float>(v[0]), static_cast<float>(v[1]), static_cast<float>(v[2]), static_cast<float>(v[3])});
            v[0] = D(q.x);
            v[1] = D(q.y);
            v[2] = D(q.z);
            v[3] = D(q.w);
        }
        return;
    }
    const bool whole = kind == schema::Kind::Vec3 && at == position;
    if (!whole && (kind != schema::Kind::F32 || at < position || at >= position + sizeof(schema::Vec3))) return;
    const std::size_t axis = (at - position) / sizeof(float);
    for (double* v : {k.from, k.to}) {
        core::Vec3d p = whole ? core::Vec3d{v[0], v[1], v[2]} : stood_at.at;
        if (!whole) (axis == 0 ? p.x : axis == 1 ? p.y : p.z) = v[0];
        const core::Vec3d q = m.point(p);
        const double out[3] = {D(static_cast<float>(q.x)), D(static_cast<float>(q.y)), D(static_cast<float>(q.z))};
        if (whole) std::copy(out, out + 3, v);
        else v[0] = out[axis];
    }
}

// One entity's tracks; a null column is one the entity lacks or the caller leaves alone.
struct Tracks {
    TweenPosition* position = nullptr;
    TweenRotation* rotation = nullptr;
    TweenChannels* channels = nullptr;
    TweenFields* fields = nullptr;
};

void map_entity(const ecs::World& world, const scene::OriginMap* map, ecs::Entity e, const scene::Transform& t, bool root, const Tracks& k, std::vector<std::string>* names) {
    const auto mapped = [root](const TweenClock& c) { return root || (c.channel_flags & kChanWorld) != 0; };
    const bool turns = (map != nullptr ? map->space : scene::world_space(world)) != scene::WorldSpace::Flat;
    const auto name = [names](const char* field) {
        if (names != nullptr) names->emplace_back(field);
    };
    const Stood was = map != nullptr ? stood(world, *map, e, t, root) : Stood{};
    if (k.position != nullptr && mapped(k.position->clock)) {
        name("TweenPosition.from");
        name("TweenPosition.to");
        if (map != nullptr) {
            k.position->from = mapped_point(*map, k.position->from, k.position->clock.axis_mask, was);
            k.position->to = mapped_point(*map, k.position->to, k.position->clock.axis_mask, was);
        }
    }
    if (k.rotation != nullptr && mapped(k.rotation->clock) && turns) {
        name("TweenRotation.from");
        name("TweenRotation.to");
        if (map != nullptr) map_rotation(*map, k.rotation->clock, k.rotation->from, k.rotation->to, was);
    }
    if (k.channels != nullptr) {
        bool any = false;
        for (TweenChannelTrack& c : k.channels->tracks) {
            if (!mapped(c.clock)) continue;
            const bool rotation = c.lane == static_cast<std::uint8_t>(Lane::Rotation), position = c.lane == static_cast<std::uint8_t>(Lane::Position);
            any = any || position || (rotation && turns);
            if (map == nullptr) continue;
            if (rotation) map_rotation(*map, c.clock, c.from, c.to, was);
            if (!position) continue;
            const schema::Vec3 from = mapped_point(*map, {c.from.x, c.from.y, c.from.z}, c.clock.axis_mask, was);
            const schema::Vec3 to = mapped_point(*map, {c.to.x, c.to.y, c.to.z}, c.clock.axis_mask, was);
            c.from = {from.x, from.y, from.z, c.from.w};
            c.to = {to.x, to.y, to.z, c.to.w};
        }
        if (any) name("TweenChannels.tracks");
    }
    if (k.fields != nullptr && root) {
        bool any = false;
        for (TweenFieldTrack& f : k.fields->tracks) {
            if (f.type != ecs::type_id<scene::Transform>()) continue;
            any = any || place_field(f, turns);
            if (map != nullptr) map_field(*map, f, was);
        }
        if (any) name("TweenFields.tracks");
    }
}

void map_tracks(ecs::World& world, const scene::OriginMap& m) {
    JAGE_PROFILE_ZONE("tween.origin", "tween");
    ecs::QueryDesc d;
    d.any = {ecs::type_id<TweenPosition>(), ecs::type_id<TweenRotation>(), ecs::type_id<TweenChannels>(), ecs::type_id<TweenFields>()};
    d.include_disabled = true;
    ecs::Query q(world, d);
    for (ecs::ChunkView& v : q.chunks()) {
        const auto held = [&v](ecs::TypeId type) { return v.archetype->column_index(type) >= 0; };
        const bool root = !held(ecs::type_id<ecs::Parent>());
        if (held(ecs::type_id<scene::PrefabTemplate>())) continue;  // authored, as its Transform
        if (!root && !held(ecs::type_id<TweenWorldSpace>())) continue;
        const auto* tr = static_cast<const scene::Transform*>(v.column_read(ecs::type_id<scene::Transform>()));
        if (tr == nullptr) continue;
        const bool positions = held(ecs::type_id<TweenPosition>()), rotations = held(ecs::type_id<TweenRotation>());
        const bool channels = held(ecs::type_id<TweenChannels>()), fields = root && held(ecs::type_id<TweenFields>());
        const std::span<TweenPosition> pos = positions ? v.get<TweenPosition>() : std::span<TweenPosition>{};
        const std::span<TweenRotation> rot = rotations ? v.get<TweenRotation>() : std::span<TweenRotation>{};
        const std::span<TweenChannels> chan = channels ? v.get<TweenChannels>() : std::span<TweenChannels>{};
        const std::span<TweenFields> fld = fields ? v.get<TweenFields>() : std::span<TweenFields>{};
        for (std::uint32_t r = 0; r < v.count; ++r)
            map_entity(world, &m, v.entities()[r], tr[r], root, {positions ? &pos[r] : nullptr, rotations ? &rot[r] : nullptr, channels ? &chan[r] : nullptr, fields ? &fld[r] : nullptr}, nullptr);
    }
}

// The tracks of a record read under another origin: the entity's own, of the components the record wrote.
void map_record(ecs::World& world, ecs::Entity e, std::span<const ecs::TypeId> written, bool child, const scene::OriginMap* map, std::vector<std::string>& names) {
    const bool root = !child && !world.has<ecs::Parent>(e);
    if (!root && !world.has<TweenWorldSpace>(e)) return;
    const scene::Transform* t = world.get_read<scene::Transform>(e);
    if (t == nullptr) return;
    const auto wrote = [&](ecs::TypeId type) { return std::find(written.begin(), written.end(), type) != written.end() && world.has(e, type); };
    const scene::Transform at = *t;
    Tracks k;
    if (wrote(ecs::type_id<TweenPosition>())) k.position = world.get<TweenPosition>(e);
    if (wrote(ecs::type_id<TweenRotation>())) k.rotation = world.get<TweenRotation>(e);
    if (wrote(ecs::type_id<TweenChannels>())) k.channels = world.get<TweenChannels>(e);
    if (wrote(ecs::type_id<TweenFields>())) k.fields = world.get<TweenFields>(e);
    map_entity(world, map, e, at, root, k, &names);
}

[[maybe_unused]] const bool g_follower = scene::add_origin_follower(&map_tracks);
[[maybe_unused]] const bool g_mapper = scene::add_place_mapper(&map_record);

}  // namespace
}  // namespace jage::tween::detail
