// The script ABI of physics (manual 35, "C#"): forces, body state, queries, character moves, events, sync and step.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <span>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/physics/joints.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/physical_animation.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/scripting/text_output.hpp"

namespace jage::physics {
namespace detail {
void raycast_all_into(ecs::World& world, Vec3 origin, Vec3 direction, float max_distance, const QueryFilter& filter, std::vector<Hit>& out);
void overlap_into(ecs::World& world, const QueryShape& shape, Vec3 center, const QueryFilter& filter, std::vector<Hit>& out);
const std::vector<Hit>& closest_points_list(ecs::World& world, const QueryShape& shape, Vec3 center, float max_distance, const QueryFilter& filter);
const std::vector<Hit>& closest_points_of_list(ecs::World& world, ecs::Entity body, float max_distance, const QueryFilter& filter);
}  // namespace detail
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

ecs::World* world_of(JageWorld* w) { return w != nullptr ? &scripting::world_of(w) : nullptr; }
Vec3 v3(const float* p) { return p != nullptr ? Vec3{p[0], p[1], p[2]} : Vec3{}; }
Vec3d v3d(const double* p) { return p != nullptr ? Vec3d{p[0], p[1], p[2]} : Vec3d{}; }
Quat q4(const float* p) { return p != nullptr ? Quat{p[0], p[1], p[2], p[3]} : Quat{}; }
void put(float* out, Vec3 v) { out[0] = v.x; out[1] = v.y; out[2] = v.z; }
void put_d(double* out, const Vec3d& v) { out[0] = v.x; out[1] = v.y; out[2] = v.z; }
std::string hex(std::uint64_t v) { char b[24]; std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(v)); return b; }
Value vec(Vec3 v) { return Value(Array{Value(static_cast<double>(v.x)), Value(static_cast<double>(v.y)), Value(static_cast<double>(v.z))}); }

bool finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

// zero layers or zero flags are the C++ default filter, so a zeroed record queries like QueryFilter{}
QueryFilter filter_of(std::uint32_t layers, std::uint32_t flags, std::uint64_t ignore) {
    QueryFilter f;
    if ((layers & kAllLayers) != 0) f.layers = static_cast<std::uint16_t>(layers);
    if (flags == 16u) flags |= 7u;
    if (flags != 0) {
        f.statics = (flags & 1u) != 0;
        f.kinematics = (flags & 2u) != 0;
        f.dynamics = (flags & 4u) != 0;
        f.triggers = (flags & 8u) != 0;
        f.plane_2d = (flags & 16u) != 0;
    }
    f.ignore = ignore != 0 ? ecs::Entity::from_id(ignore) : ecs::Entity{};
    return f;
}

void put_hit(const Hit& h, std::uint64_t* entities, float* values) {
    if (entities != nullptr) { entities[0] = h.entity.id(); entities[1] = h.body.id(); }
    if (values != nullptr) { values[0] = h.distance; put(values + 1, h.point); put(values + 4, h.normal); }
}

bool between_steps(ecs::World& w) { return script_may_query(w); }

ecs::World* readable(JageWorld* world) {
    ecs::World* w = world_of(world);
    return w != nullptr && between_steps(*w) ? w : nullptr;
}

std::int32_t physics_apply_hit(JageWorld* world, std::uint64_t character, const std::uint8_t* bone, std::uint32_t length, const float* point, const float* impulse) {
    auto* w = world_of(world);
    if (!w || !bone || !length || !point || !impulse || !between_steps(*w)) return 0;
    return apply_hit(*w, ecs::Entity::from_id(character), {reinterpret_cast<const char*>(bone), length}, v3(point), v3(impulse)) ? 1 : 0;
}

std::int32_t physics_force(JageWorld* world, std::uint64_t body, std::uint32_t kind, std::uint32_t mode, const float* vector, const float* point) {
    ecs::World* w = world_of(world);
    const ecs::Entity e = ecs::Entity::from_id(body);
    if (w == nullptr || !w->has<RigidBody>(e) || kind > 2 || mode > 3 || vector == nullptr) return 0;
    const ForceMode m = static_cast<ForceMode>(mode);
    if (kind == 0) add_force(*w, e, v3(vector), m);
    else if (kind == 1) add_force_at(*w, e, v3(vector), v3(point), m);
    else add_torque(*w, e, v3(vector), m);
    return 1;
}

std::int32_t physics_state(JageWorld* world, std::uint64_t body, float* out) {
    ecs::World* w = readable(world);
    if (w == nullptr || out == nullptr) return 0;
    const BodyState s = body_state(*w, ecs::Entity::from_id(body));
    std::fill(out, out + 22, 0.0f);
    if (!s.exists) return 0;
    out[0] = static_cast<float>(s.motion);
    out[1] = s.mass;
    put(out + 2, s.center_of_mass);
    put(out + 5, s.position);
    out[8] = s.rotation.x; out[9] = s.rotation.y; out[10] = s.rotation.z; out[11] = s.rotation.w;
    put(out + 12, s.linear_velocity);
    put(out + 15, s.angular_velocity);
    put(out + 18, s.inertia);
    out[21] = s.sleeping ? 1.0f : 0.0f;
    return 1;
}

void physics_velocity_at(JageWorld* world, std::uint64_t body, const float* point, float* out) {
    ecs::World* w = readable(world);
    if (out == nullptr) return;
    put(out, w != nullptr ? velocity_at(*w, ecs::Entity::from_id(body), v3(point)) : Vec3{});
}

std::int32_t physics_raycast(JageWorld* world, const float* origin, const float* direction, float max_distance, std::uint32_t layers, std::uint32_t flags, std::uint64_t ignore, std::uint64_t* hit_entities, float* hit_values) {
    ecs::World* w = world_of(world);
    Hit h;
    if (w == nullptr || !between_steps(*w) || !raycast(*w, v3(origin), v3(direction), max_distance, h, filter_of(layers, flags, ignore))) return 0;
    put_hit(h, hit_entities, hit_values);
    return 1;
}

QueryShape shape_of(std::uint32_t shape, const float* size, const float* rotation) {
    QueryShape s;
    s.kind = static_cast<QueryShapeKind>(std::min<std::uint32_t>(shape, 2));
    s.size = size != nullptr ? v3(size) : Vec3{1, 1, 1};
    s.rotation = q4(rotation);
    return s;
}

std::int32_t physics_sweep(JageWorld* world, std::uint32_t shape, const float* size, const float* rotation, const float* origin, const float* direction, float max_distance, std::uint32_t layers, std::uint32_t flags, std::uint64_t ignore,
                           std::uint64_t* hit_entities, float* hit_values) {
    ecs::World* w = world_of(world);
    Hit h;
    if (w == nullptr || !between_steps(*w) || !sweep(*w, shape_of(shape, size, rotation), v3(origin), v3(direction), max_distance, h, filter_of(layers, flags, ignore))) return 0;
    put_hit(h, hit_entities, hit_values);
    return 1;
}

std::uint32_t physics_overlap(JageWorld* world, std::uint32_t shape, const float* size, const float* rotation, const float* center, std::uint32_t layers, std::uint32_t flags, std::uint64_t ignore, std::uint64_t* out, std::uint32_t capacity) {
    ecs::World* w = world_of(world);
    const QueryShape s = shape_of(shape, size, rotation);
    if (w == nullptr || !between_steps(*w) || !finite(s.size) || !finite(v3(center))) return 0;
    const std::vector<Hit> hits = overlap(*w, s, v3(center), filter_of(layers, flags, ignore));
    for (std::size_t i = 0; out != nullptr && i < hits.size() && i < capacity; ++i) out[i] = hits[i].entity.id();
    return static_cast<std::uint32_t>(hits.size());
}

std::uint32_t physics_overlap_snapshot(JageWorld* world, std::uint32_t shape, const float* size, const float* rotation, const float* center, std::uint32_t layers, std::uint32_t flags, std::uint64_t ignore, void** data) {
    std::vector<std::uint64_t> ids;
    const QueryShape s = shape_of(shape, size, rotation);
    if (ecs::World* w = world_of(world); w != nullptr && between_steps(*w) && finite(s.size) && finite(v3(center)))
        for (const Hit& hit : overlap(*w, s, v3(center), filter_of(layers, flags, ignore))) ids.push_back(hit.entity.id());
    return static_cast<std::uint32_t>(scripting::owned_array<std::uint64_t>(ids, data));
}

static_assert(sizeof(JagePhysicsQueryFilter) == 24 && sizeof(JagePhysicsRayQuery) == 56 && sizeof(JagePhysicsShapeQuery) == 88);
static_assert(sizeof(JagePhysicsHit) == 64 && offsetof(JagePhysicsHit, stable_id) == 48 && sizeof(JagePhysicsQueryResult) == 72);

QueryFilter filter_of(const JagePhysicsQueryFilter& in) {
    QueryFilter f = filter_of(in.layers, in.flags, in.ignore);
    f.ignore_also = in.ignore_also != 0 ? ecs::Entity::from_id(in.ignore_also) : ecs::Entity{};
    return f;
}

JagePhysicsHit hit_of(const Hit& h) {
    JagePhysicsHit o{};
    o.collider = h.entity.id();
    o.body = h.body.id();
    o.distance = h.distance;
    o.point_x = h.point.x; o.point_y = h.point.y; o.point_z = h.point.z;
    o.normal_x = h.normal.x; o.normal_y = h.normal.y; o.normal_z = h.normal.z;
    o.stable_id = h.stable_id;
    o.chunk = h.chunk;
    return o;
}

JagePhysicsQueryResult result_of(bool found, const Hit& h) {
    JagePhysicsQueryResult r{};
    r.hit = hit_of(found ? h : Hit{});
    r.found = found ? 1u : 0u;
    return r;
}

bool valid_ray(const JagePhysicsRayQuery& q) {
    return finite({q.origin_x, q.origin_y, q.origin_z}) && finite({q.direction_x, q.direction_y, q.direction_z}) && std::isfinite(q.max_distance) && q.max_distance >= 0;
}

bool valid_shape(const JagePhysicsShapeQuery& q) {
    return q.shape <= 2 && finite({q.size_x, q.size_y, q.size_z}) && finite({q.origin_x, q.origin_y, q.origin_z});
}

bool valid_sweep(const JagePhysicsShapeQuery& q) {
    return valid_shape(q) && finite({q.direction_x, q.direction_y, q.direction_z}) && std::isfinite(q.max_distance) && q.max_distance >= 0;
}

QueryShape shape_of(const JagePhysicsShapeQuery& q) {
    return {static_cast<QueryShapeKind>(q.shape), {q.size_x, q.size_y, q.size_z}, {q.rotation_x, q.rotation_y, q.rotation_z, q.rotation_w}};
}

std::uint32_t physics_raycast_batch(JageWorld* world, const JagePhysicsRayQuery* queries, std::uint32_t count, JagePhysicsQueryResult* out, std::uint32_t capacity) {
    const std::uint32_t n = std::min(count, capacity);
    ecs::World* w = n != 0 && queries != nullptr && out != nullptr ? readable(world) : nullptr;
    if (w == nullptr) return 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const JagePhysicsRayQuery& q = queries[i];
        Hit hit;
        const bool found = valid_ray(q) && raycast(*w, {q.origin_x, q.origin_y, q.origin_z}, {q.direction_x, q.direction_y, q.direction_z}, q.max_distance, hit, filter_of(q.filter));
        out[i] = result_of(found, hit);
    }
    return n;
}

std::uint32_t physics_raycast_any_batch(JageWorld* world, const JagePhysicsRayQuery* queries, std::uint32_t count, std::uint8_t* out, std::uint32_t capacity) {
    const std::uint32_t n = std::min(count, capacity);
    ecs::World* w = n != 0 && queries != nullptr && out != nullptr ? readable(world) : nullptr;
    if (w == nullptr) return 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const JagePhysicsRayQuery& q = queries[i];
        Hit hit;
        const bool found = valid_ray(q) && raycast(*w, {q.origin_x, q.origin_y, q.origin_z}, {q.direction_x, q.direction_y, q.direction_z}, q.max_distance, hit, filter_of(q.filter));
        out[i] = found ? std::uint8_t{1} : std::uint8_t{0};
    }
    return n;
}

std::uint32_t physics_sweep_batch(JageWorld* world, const JagePhysicsShapeQuery* queries, std::uint32_t count, JagePhysicsQueryResult* out, std::uint32_t capacity) {
    const std::uint32_t n = std::min(count, capacity);
    ecs::World* w = n != 0 && queries != nullptr && out != nullptr ? readable(world) : nullptr;
    if (w == nullptr) return 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const JagePhysicsShapeQuery& q = queries[i];
        Hit hit;
        const bool found = valid_sweep(q) && sweep(*w, shape_of(q), {q.origin_x, q.origin_y, q.origin_z}, {q.direction_x, q.direction_y, q.direction_z}, q.max_distance, hit, filter_of(q.filter));
        out[i] = result_of(found, hit);
    }
    return n;
}

// the queries an all-hits batch processes: those whose total and whole hit slot fit; stride 0 counts only
std::uint32_t slots(std::uint32_t count, const JagePhysicsHit* hits, std::uint32_t capacity, std::uint32_t stride, const std::uint32_t* totals, std::uint32_t total_capacity) {
    if (totals == nullptr) return 0;
    const std::uint32_t n = std::min(count, total_capacity);
    if (stride == 0) return n;
    return hits != nullptr ? std::min(n, capacity / stride) : 0;
}

void write_hits(std::span<const Hit> found, JagePhysicsHit* hits, std::uint32_t stride, std::uint32_t i, std::uint32_t* totals) {
    totals[i] = static_cast<std::uint32_t>(found.size());
    const std::size_t offset = std::size_t{i} * stride;
    for (std::size_t k = 0; k < found.size() && k < stride; ++k) hits[offset + k] = hit_of(found[k]);
}

std::uint32_t physics_raycast_all_batch(JageWorld* world, const JagePhysicsRayQuery* queries, std::uint32_t count, JagePhysicsHit* hits, std::uint32_t hit_capacity,
                                        std::uint32_t hits_per_query, std::uint32_t* totals, std::uint32_t total_capacity) {
    const std::uint32_t n = queries != nullptr ? slots(count, hits, hit_capacity, hits_per_query, totals, total_capacity) : 0;
    ecs::World* w = n != 0 ? readable(world) : nullptr;
    if (w == nullptr) return 0;
    thread_local std::vector<Hit> found;
    for (std::uint32_t i = 0; i < n; ++i) {
        const JagePhysicsRayQuery& q = queries[i];
        totals[i] = 0;
        if (!valid_ray(q)) continue;
        detail::raycast_all_into(*w, {q.origin_x, q.origin_y, q.origin_z}, {q.direction_x, q.direction_y, q.direction_z}, q.max_distance, filter_of(q.filter), found);
        write_hits(found, hits, hits_per_query, i, totals);
    }
    return n;
}

std::uint32_t physics_overlap_batch(JageWorld* world, const JagePhysicsShapeQuery* queries, std::uint32_t count, JagePhysicsHit* hits, std::uint32_t hit_capacity,
                                    std::uint32_t hits_per_query, std::uint32_t* totals, std::uint32_t total_capacity) {
    const std::uint32_t n = queries != nullptr ? slots(count, hits, hit_capacity, hits_per_query, totals, total_capacity) : 0;
    ecs::World* w = n != 0 ? readable(world) : nullptr;
    if (w == nullptr) return 0;
    thread_local std::vector<Hit> found;
    for (std::uint32_t i = 0; i < n; ++i) {
        const JagePhysicsShapeQuery& q = queries[i];
        totals[i] = 0;
        if (!valid_shape(q)) continue;
        detail::overlap_into(*w, shape_of(q), {q.origin_x, q.origin_y, q.origin_z}, filter_of(q.filter), found);
        write_hits(found, hits, hits_per_query, i, totals);
    }
    return n;
}

std::uint32_t physics_raycast_body_batch(JageWorld* world, const std::uint64_t* bodies, const JagePhysicsRayQuery* queries, std::uint32_t count, JagePhysicsQueryResult* out, std::uint32_t capacity) {
    const std::uint32_t n = std::min(count, capacity);
    ecs::World* w = n != 0 && bodies != nullptr && queries != nullptr && out != nullptr ? readable(world) : nullptr;
    if (w == nullptr) return 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const JagePhysicsRayQuery& q = queries[i];
        Hit hit;
        const bool found = valid_ray(q) && raycast_body(*w, ecs::Entity::from_id(bodies[i]), {q.origin_x, q.origin_y, q.origin_z}, {q.direction_x, q.direction_y, q.direction_z}, q.max_distance, hit, filter_of(q.filter));
        out[i] = result_of(found, hit);
    }
    return n;
}

std::uint32_t physics_closest_points_batch(JageWorld* world, const JagePhysicsShapeQuery* queries, std::uint32_t count, JagePhysicsHit* hits, std::uint32_t hit_capacity,
                                           std::uint32_t hits_per_query, std::uint32_t* totals, std::uint32_t total_capacity) {
    const std::uint32_t n = queries != nullptr ? slots(count, hits, hit_capacity, hits_per_query, totals, total_capacity) : 0;
    ecs::World* w = n != 0 ? readable(world) : nullptr;
    if (w == nullptr) return 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const JagePhysicsShapeQuery& q = queries[i];
        totals[i] = 0;
        if (!valid_shape(q) || !std::isfinite(q.max_distance) || q.max_distance < 0) continue;
        write_hits(detail::closest_points_list(*w, shape_of(q), {q.origin_x, q.origin_y, q.origin_z}, q.max_distance, filter_of(q.filter)), hits, hits_per_query, i, totals);
    }
    return n;
}

std::uint32_t physics_closest_points_body(JageWorld* world, std::uint64_t body, float max_distance, const JagePhysicsQueryFilter* filter, JagePhysicsHit* hits, std::uint32_t capacity) {
    ecs::World* w = readable(world);
    if (w == nullptr || !std::isfinite(max_distance) || max_distance < 0) return 0;
    const std::vector<Hit>& found = detail::closest_points_of_list(*w, ecs::Entity::from_id(body), max_distance, filter != nullptr ? filter_of(*filter) : QueryFilter{});
    for (std::size_t k = 0; hits != nullptr && k < found.size() && k < capacity; ++k) hits[k] = hit_of(found[k]);
    return static_cast<std::uint32_t>(found.size());
}

std::uint32_t physics_shape_triangles(JageWorld* world, std::uint64_t entity, float* out, std::uint32_t capacity) {
    ecs::World* w = readable(world);
    if (w == nullptr) return 0;
    thread_local std::vector<Vec3> triangles;
    triangles.clear();
    if (!shape_triangles(*w, ecs::Entity::from_id(entity), triangles)) return 0;
    for (std::size_t k = 0; out != nullptr && k < triangles.size() && k < capacity; ++k) put(out + 3 * k, triangles[k]);
    return static_cast<std::uint32_t>(triangles.size());
}

// physics_move writes nine floats and one id, physics_move_pinch ten floats and three ids (the table is append only)
std::uint32_t move_row(JageWorld* world, const float* in, std::uint32_t flags, std::uint64_t ignore, float* out, std::uint64_t* bodies, bool pinch) {
    ecs::World* w = world_of(world);
    if (w == nullptr || in == nullptr || !between_steps(*w)) return 0;
    MoveSettings s;
    s.radius = in[6];
    s.height = in[7];
    s.max_slope = in[8];
    s.step_height = in[9];
    s.ground_snap = in[10];
    s.skin = in[11];
    s.statics_only = (flags & 1u) != 0;
    s.filter.ignore = ignore != 0 ? ecs::Entity::from_id(ignore) : ecs::Entity{};
    const MoveResult r = move(*w, v3(in), v3(in + 3), s);
    const auto id = [](ecs::Entity e) -> std::uint64_t { return e.valid() ? e.id() : 0; };
    if (out != nullptr) { put(out, r.position); put(out + 3, r.ground_normal); put(out + 6, r.ground_velocity); }
    if (bodies != nullptr) bodies[0] = id(r.ground);
    if (pinch && out != nullptr) out[9] = r.pinch_depth;
    if (pinch && bodies != nullptr) { bodies[1] = id(r.pinch_floor); bodies[2] = id(r.pinch_body); }
    return (r.grounded ? 1u : 0u) | (r.stepped ? 2u : 0u) | (pinch && r.pinched ? 4u : 0u);
}

std::uint32_t physics_move(JageWorld* world, const float* in, std::uint32_t flags, std::uint64_t ignore, float* out, std::uint64_t* ground) {
    return move_row(world, in, flags, ignore, out, ground, false);
}

std::uint32_t physics_move_pinch(JageWorld* world, const float* in, std::uint32_t flags, std::uint64_t ignore, float* out, std::uint64_t* bodies) {
    return move_row(world, in, flags, ignore, out, bodies, true);
}

std::uint32_t physics_events(scripting::TextOutput out, JageWorld* world) {
    ecs::World* w = world_of(world);
    Array list;
    if (w != nullptr)
        for (const ContactEvent& e : take_events(*w)) {
            static constexpr const char* kKinds[] = {"collision_enter", "collision_exit", "trigger_enter", "trigger_exit", "joint_break"};
            list.emplace_back(Value(Object{{"kind", Value(kKinds[static_cast<int>(e.kind)])}, {"a", Value(hex(e.a.id()))}, {"b", Value(hex(e.b.id()))}, {"point", vec(e.point)}, {"normal", vec(e.normal)}, {"speed", Value(static_cast<double>(e.speed))}}));
        }
    const std::string text = core::json::write(Value(std::move(list)));
    return out.copy(text);
}

// physics_motor_step reads five floats, physics_motor_step_turn six (the table is append only)
std::int32_t motor_row(JageWorld* world, std::uint64_t character, const float* input, std::uint32_t gait, std::int32_t jump, float dt, bool side) {
    ecs::World* w = world_of(world);
    if (w == nullptr) return 0;
    MotorInput in;
    if (input != nullptr) { in.x = input[0]; in.y = input[1]; in.yaw = input[2]; in.speed_bonus = input[3]; in.jump_bonus = input[4]; in.turn_side = side ? input[5] : 0; }
    in.gait = static_cast<Gait>(std::min<std::uint32_t>(gait, 3));
    in.jump = jump != 0;
    return motor_step(*w, ecs::Entity::from_id(character), in, dt) ? 1 : 0;
}

std::int32_t physics_motor_step(JageWorld* world, std::uint64_t character, const float* input, std::uint32_t gait, std::int32_t jump, float dt) {
    return motor_row(world, character, input, gait, jump, dt, false);
}

std::int32_t physics_motor_step_turn(JageWorld* world, std::uint64_t character, const float* input, std::uint32_t gait, std::int32_t jump, float dt) {
    return motor_row(world, character, input, gait, jump, dt, true);
}

std::int32_t physics_follow_step(JageWorld* world, std::uint64_t camera, float dt) {
    ecs::World* w = world_of(world);
    return w != nullptr && follow_step(*w, ecs::Entity::from_id(camera), dt) ? 1 : 0;
}

void physics_sync(JageWorld* world) { if (ecs::World* w = world_of(world)) sync(*w); }
void physics_step(JageWorld* world, float dt) { if (ecs::World* w = world_of(world)) step(*w, dt); }
void physics_release(JageWorld* world) { if (ecs::World* w = world_of(world); w != nullptr && between_steps(*w)) release(*w); }

std::int32_t physics_set_shape_data(JageWorld* world, std::uint64_t entity, const float* points, std::uint32_t point_count, const std::uint32_t* indices, std::uint32_t index_count, const float* heights, std::uint32_t samples, float spacing) {
    ecs::World* w = world_of(world);
    const ecs::Entity e = ecs::Entity::from_id(entity);
    if (w == nullptr || !w->alive(e)) return 0;
    ShapeData d;
    for (std::uint32_t i = 0; points != nullptr && i < point_count; ++i) d.points.push_back(v3(points + 3 * i));
    if (indices != nullptr) d.indices.assign(indices, indices + index_count);
    if (heights != nullptr && samples != 0) d.heights.assign(heights, heights + std::size_t{samples} * samples);
    d.samples = samples;
    d.spacing = spacing > 0 ? spacing : 1;
    set_shape_data(*w, e, std::move(d));
    return 1;
}

void put_material(const MaterialAt& m, float weight, JagePhysicsMaterial& out) {
    out.material = m.material;
    out.surface = m.values.surface.hash;
    out.friction = m.values.friction;
    out.restitution = m.values.restitution;
    out.weight = weight;
    out.reserved = 0;
}

Hit hit_of(const JagePhysicsHit& h) {
    Hit r;
    r.entity = h.collider != 0 ? ecs::Entity::from_id(h.collider) : ecs::Entity{};
    r.body = h.body != 0 ? ecs::Entity::from_id(h.body) : ecs::Entity{};
    r.distance = h.distance;
    r.point = {h.point_x, h.point_y, h.point_z};
    r.normal = {h.normal_x, h.normal_y, h.normal_z};
    r.stable_id = h.stable_id;
    r.chunk = h.chunk;
    return r;
}

std::int32_t physics_material_of(JageWorld* world, const JagePhysicsHit* hit, JagePhysicsMaterial* out) {
    ecs::World* w = world_of(world);
    if (w == nullptr || hit == nullptr || out == nullptr || !between_steps(*w)) return 0;
    put_material(material_of(*w, hit_of(*hit)), 1, *out);
    return 1;
}

// the ground under a move's result: a short ray down from the capsule's lowest point, onto the ground body or the statics
std::int32_t physics_ground_material(JageWorld* world, const float* position, std::uint64_t ground, JagePhysicsMaterial* out) {
    ecs::World* w = world_of(world);
    if (w == nullptr || position == nullptr || out == nullptr || !between_steps(*w)) return 0;
    const Vec3 p = v3(position);
    const Vec3 from{p.x, p.y + 0.1f, p.z};
    Hit h;
    QueryFilter f;
    bool found = false;
    if (ground != 0) found = raycast_body(*w, ecs::Entity::from_id(ground), from, {0, -1, 0}, 0.5f, h, f);
    else { f.kinematics = f.dynamics = false; found = raycast(*w, from, {0, -1, 0}, 0.5f, h, f); }
    if (!found) { put_material(MaterialAt{}, 0, *out); return 0; }
    put_material(material_of(*w, h), 1, *out);
    return 1;
}

std::uint32_t physics_terrain_materials(JageWorld* world, double x, double z, JagePhysicsMaterial* out) {
    ecs::World* w = world_of(world);
    if (w == nullptr || out == nullptr || !between_steps(*w)) return 0;
    const TerrainMaterials m = terrain_materials(*w, x, z);
    for (std::uint32_t i = 0; i < m.count; ++i) put_material(MaterialAt{m.material[i], material_values(m.material[i])}, m.weight[i], out[i]);
    return m.count;
}

void put_contact(const ContactRecord& r, JagePhysicsContact& c) {
    c = JagePhysicsContact{};
    c.step = r.step;
    c.a = r.a.valid() ? r.a.id() : 0;
    c.b = r.b.valid() ? r.b.id() : 0;
    c.stable_a = r.stable_a;
    c.stable_b = r.stable_b;
    c.material_a = r.material_a;
    c.material_b = r.material_b;
    c.chunk_a = r.chunk_a;
    c.chunk_b = r.chunk_b;
    c.kind = static_cast<std::uint32_t>(r.kind);
    c.point_x = r.point.x; c.point_y = r.point.y; c.point_z = r.point.z;
    c.normal_x = r.normal.x; c.normal_y = r.normal.y; c.normal_z = r.normal.z;
    c.speed = r.speed;
}

std::uint32_t physics_read_contacts(JageWorld* world, std::uint64_t* cursor, JagePhysicsContact* out, std::uint32_t capacity, std::uint32_t* missed) {
    if (missed != nullptr) *missed = 0;
    ecs::World* w = world_of(world);
    if (w == nullptr || cursor == nullptr || (out == nullptr && capacity != 0) || !between_steps(*w)) return 0;
    thread_local std::vector<ContactRecord> records;
    records.resize(capacity);
    const std::uint32_t n = read_contacts(*w, *cursor, records, missed);
    for (std::uint32_t i = 0; i < n; ++i) put_contact(records[i], out[i]);
    return n;
}

std::uint32_t physics_active_contacts(JageWorld* world, float min_tangential_speed, JagePhysicsContact* out, std::uint32_t capacity) {
    ecs::World* w = world_of(world);
    if (w == nullptr || (out == nullptr && capacity != 0) || !between_steps(*w)) return 0;
    thread_local std::vector<ActiveContact> active;
    active.resize(capacity);
    const std::uint32_t total = active_contacts(*w, std::isfinite(min_tangential_speed) ? min_tangential_speed : 0.0f, active);
    for (std::uint32_t i = 0; i < total && i < capacity; ++i) {
        const ActiveContact& a = active[i];
        JagePhysicsContact& c = out[i];
        c = JagePhysicsContact{};
        c.a = a.a.valid() ? a.a.id() : 0;
        c.b = a.b.valid() ? a.b.id() : 0;
        c.stable_a = a.stable_a;
        c.stable_b = a.stable_b;
        c.material_a = a.material_a;
        c.material_b = a.material_b;
        c.chunk_a = a.chunk_a;
        c.chunk_b = a.chunk_b;
        c.point_x = a.point.x; c.point_y = a.point.y; c.point_z = a.point.z;
        c.normal_x = a.normal.x; c.normal_y = a.normal.y; c.normal_z = a.normal.z;
        c.speed = a.normal_speed;
        c.tangential_speed = a.tangential_speed;
    }
    return total;
}

void physics_set_contact_log(JageWorld* world, std::uint32_t capacity) {
    if (ecs::World* w = world_of(world); w != nullptr && between_steps(*w)) set_contact_log(*w, capacity);
}

void physics_gravity(JageWorld* world, float* out) {
    if (out == nullptr) return;
    const ecs::World* w = world != nullptr ? world_of(world) : nullptr;
    const Vec3 g = w != nullptr ? gravity(*w) : project_gravity();
    out[0] = g.x;
    out[1] = g.y;
    out[2] = g.z;
}

std::int32_t physics_joint_state(JageWorld* world, std::uint64_t joint, float* out) {
    ecs::World* w = readable(world);
    if (w == nullptr || out == nullptr) return 0;
    const JointState s = joint_state(*w, ecs::Entity::from_id(joint));
    out[0] = s.position;
    out[1] = s.force;
    out[2] = s.torque;
    return s.active ? 1 : 0;
}

std::int32_t physics_raycast_world(JageWorld* world, const double* origin, const float* direction, double max_distance, std::uint32_t layers, std::uint32_t flags, std::uint64_t ignore, std::uint64_t* hit_entities, double* hit_point_dist, float* hit_normal) {
    ecs::World* w = world_of(world);
    HitWorld h;
    if (w == nullptr || origin == nullptr || direction == nullptr || !between_steps(*w) || !raycast_world(*w, v3d(origin), v3(direction), max_distance, h, filter_of(layers, flags, ignore))) return 0;
    if (hit_entities != nullptr) { hit_entities[0] = h.entity.id(); hit_entities[1] = h.body.id(); }
    if (hit_point_dist != nullptr) { hit_point_dist[0] = h.distance; put_d(hit_point_dist + 1, h.point); }
    if (hit_normal != nullptr) put(hit_normal, h.normal);
    return 1;
}

std::int32_t physics_sweep_world(JageWorld* world, std::uint32_t shape, const float* size, const float* rotation, const double* origin, const float* direction, double max_distance, std::uint32_t layers, std::uint32_t flags, std::uint64_t ignore,
                                 std::uint64_t* hit_entities, double* hit_point_dist, float* hit_normal) {
    ecs::World* w = world_of(world);
    HitWorld h;
    if (w == nullptr || origin == nullptr || direction == nullptr || !between_steps(*w) || !sweep_world(*w, shape_of(shape, size, rotation), v3d(origin), v3(direction), max_distance, h, filter_of(layers, flags, ignore))) return 0;
    if (hit_entities != nullptr) { hit_entities[0] = h.entity.id(); hit_entities[1] = h.body.id(); }
    if (hit_point_dist != nullptr) { hit_point_dist[0] = h.distance; put_d(hit_point_dist + 1, h.point); }
    if (hit_normal != nullptr) put(hit_normal, h.normal);
    return 1;
}

std::uint32_t physics_overlap_world_snapshot(JageWorld* world, std::uint32_t shape, const float* size, const float* rotation, const double* center, std::uint32_t layers, std::uint32_t flags, std::uint64_t ignore, void** data) {
    std::vector<std::uint64_t> ids;
    if (ecs::World* w = world_of(world); w != nullptr && center != nullptr && between_steps(*w))
        for (const HitWorld& hit : overlap_world(*w, shape_of(shape, size, rotation), v3d(center), filter_of(layers, flags, ignore))) ids.push_back(hit.entity.id());
    return static_cast<std::uint32_t>(scripting::owned_array<std::uint64_t>(ids, data));
}

void physics_velocity_at_world(JageWorld* world, std::uint64_t body, const double* point, float* out) {
    ecs::World* w = world_of(world);
    if (out == nullptr) return;
    put(out, w != nullptr && point != nullptr ? velocity_at_world(*w, ecs::Entity::from_id(body), v3d(point)) : Vec3{});
}

std::int32_t physics_force_at_world(JageWorld* world, std::uint64_t body, std::uint32_t mode, const float* force, const double* point) {
    ecs::World* w = world_of(world);
    const ecs::Entity e = ecs::Entity::from_id(body);
    if (w == nullptr || !w->has<RigidBody>(e) || mode > 3 || force == nullptr || point == nullptr) return 0;
    add_force_at_world(*w, e, v3(force), v3d(point), static_cast<ForceMode>(mode));
    return 1;
}

void fill(JageApi& t) {
    t.physics_joint_state = &physics_joint_state;
    t.physics_gravity = &physics_gravity;
    t.physics_apply_hit = &physics_apply_hit;
    t.physics_material_of = &physics_material_of;
    t.physics_ground_material = &physics_ground_material;
    t.physics_terrain_materials = &physics_terrain_materials;
    t.physics_read_contacts = &physics_read_contacts;
    t.physics_active_contacts = &physics_active_contacts;
    t.physics_set_contact_log = &physics_set_contact_log;
    t.physics_force = &physics_force;
    t.physics_state = &physics_state;
    t.physics_velocity_at = &physics_velocity_at;
    t.physics_raycast = &physics_raycast;
    t.physics_sweep = &physics_sweep;
    t.physics_overlap = &physics_overlap;
    t.physics_overlap_snapshot = &physics_overlap_snapshot;
    t.physics_move = &physics_move;
    t.physics_events = &scripting::TextCalls<&physics_events>::copy;
    t.physics_events_snapshot = &scripting::TextCalls<&physics_events>::snapshot;
    t.physics_sync = &physics_sync;
    t.physics_step = &physics_step;
    t.physics_motor_step = &physics_motor_step;
    t.physics_motor_step_turn = &physics_motor_step_turn;
    t.physics_follow_step = &physics_follow_step;
    t.physics_release = &physics_release;
    t.physics_set_shape_data = &physics_set_shape_data;
    t.physics_move_pinch = &physics_move_pinch;
    t.physics_raycast_batch = &physics_raycast_batch;
    t.physics_raycast_any_batch = &physics_raycast_any_batch;
    t.physics_raycast_all_batch = &physics_raycast_all_batch;
    t.physics_sweep_batch = &physics_sweep_batch;
    t.physics_overlap_batch = &physics_overlap_batch;
    t.physics_raycast_body_batch = &physics_raycast_body_batch;
    t.physics_closest_points_batch = &physics_closest_points_batch;
    t.physics_closest_points_body = &physics_closest_points_body;
    t.physics_shape_triangles = &physics_shape_triangles;
    t.physics_raycast_world = &physics_raycast_world;
    t.physics_sweep_world = &physics_sweep_world;
    t.physics_overlap_world_snapshot = &physics_overlap_world_snapshot;
    t.physics_velocity_at_world = &physics_velocity_at_world;
    t.physics_force_at_world = &physics_force_at_world;
}

const schema::Registration g_abi{[] { scripting::provide(&fill); }};

}  // namespace
}  // namespace jage::physics
