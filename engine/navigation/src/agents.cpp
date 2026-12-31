// Agents: NavAgent rows, their corridors of stable polygon ids, the systems nav.follow, nav.steer and nav.move, the authority seam (manual 47, "Agents").
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <string>
#include <vector>
#include <unordered_map>

#include "world_impl.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/scene/origin.hpp"
#include "jage/sim/sim.hpp"

using NavFormation = jage::navigation::NavFormation;
using NavDrive = jage::navigation::NavDrive;
using NavAgentState = jage::navigation::NavAgentState;
using NavAgent = jage::navigation::NavAgent;
using NavPath = jage::navigation::NavPath;

JAGE_ENUM(NavDrive, {"Transform", 0}, {"Velocity", 1});
JAGE_ENUM(NavAgentState, {"Idle", 0}, {"Waiting", 1}, {"Moving", 2}, {"Arrived", 3}, {"NoPath", 4}, {"OffMesh", 5}, {"OnLink", 6});
JAGE_COMPONENT_IMPL(NavFormation, 1) {
    b.doc("on an agent, keep its destination at a moving slot in the leader's frame before local avoidance (manual 47)");
    JAGE_FIELD(leader).doc("the entity whose Transform anchors the slot, in the same coordinate system as the follower");
    JAGE_FIELD(offset).doc("metres in the leader's local axes, ignoring scale");
}
JAGE_COMPONENT_IMPL(NavAgent, 2) {
    b.doc("an agent that walks to its destination on the navigation mesh: nav.follow keeps its corridor, nav.move moves it (manual 47, \"Agents\")");
    JAGE_FIELD(profile).range(0, 7).doc("the agent profile whose mesh it walks");
    JAGE_FIELD(areas).doc("the areas it may walk, bit a for area a; 0: every area");
    JAGE_FIELD(speed).range(0, 1000).doc("metres per second at full pace");
    JAGE_FIELD(acceleration).range(0.01, 10000).doc("metres per second squared it speeds up and brakes with");
    JAGE_FIELD(angular_speed).range(0, 100000).doc("degrees per second it turns towards its motion");
    JAGE_FIELD(stopping_distance).range(0, 1000).doc("metres short of the destination it stops");
    JAGE_FIELD(repath_distance).range(0.01, 1000).doc("metres the destination moves before a new path is asked for");
    JAGE_FIELD(auto_brake).doc("slows down so it stops at the destination instead of passing it");
    JAGE_FIELD(rotate).doc("turns the entity towards its motion (Transform drive); with it off neither the entity nor yaw turns");
    JAGE_FIELD(avoidance).doc("steers round the other agents (ORCA) while it moves");
    JAGE_FIELD(priority).range(0, 99).doc("avoidance priority: a lower number yields nothing to a higher one, equal numbers share the avoidance");
    JAGE_FIELD(time_horizon).range(0.05, 60).doc("seconds ahead it avoids the other agents");
    JAGE_FIELD(drive).doc("Transform: navigation moves the entity; Velocity: navigation writes desired_velocity and the game's motor moves the body");
    JAGE_FIELD(hold).doc("the game holds it (a root, a stun, a swing): it stands with no desired velocity, keeps its path and never counts as stuck");
    JAGE_FIELD(has_destination).doc("whether it walks to destination; set by Nav.SetDestination, cleared by Nav.Stop");
    JAGE_FIELD(destination).range(-1e7, 1e7).doc("the point it walks to");
    JAGE_FIELD(state).read_only().doc("Idle, Waiting for a path, Moving, Arrived, NoPath, OffMesh or OnLink (crossing a link); written by navigation");
    JAGE_FIELD(partial).read_only().doc("the path ends short of the destination; written by navigation");
    JAGE_FIELD(replan).read_only().doc("a new path is asked for at the next follow: a tile under the corridor changed; written by navigation");
    JAGE_FIELD(waiting).read_only().doc("its NavPath request of path_tick is pending; written by navigation");
    JAGE_FIELD(path_tick).read_only().doc("the tick of its last path request; written by navigation");
    JAGE_FIELD(path_goal).read_only().doc("the destination its last path request was for; written by navigation");
    JAGE_FIELD(mesh_position).read_only().doc("its point on the mesh; written by navigation");
    JAGE_FIELD(polygon).read_only().doc("the stable id of the polygon under it; written by navigation");
    JAGE_FIELD(corner).read_only().doc("the next corner it walks to; written by navigation");
    JAGE_FIELD(remaining).read_only().doc("metres along the corners to the path's end; written by navigation");
    JAGE_FIELD(preferred_velocity).read_only().doc("towards the next corner, braked and within its acceleration; written by navigation");
    JAGE_FIELD(desired_velocity).read_only().doc("after steering: what it moves with, or what a Velocity drive's motor applies; written by navigation");
    JAGE_FIELD(velocity).read_only().doc("the last step's motion over its time; written by navigation");
    JAGE_FIELD(yaw).read_only().doc("degrees about +y from +z towards +x it faces; written by navigation");
    JAGE_FIELD(corridor).read_only().doc("the stable ids of the polygons from the one under it to the path's end; written by navigation");
    JAGE_FIELD(stuck_time).read_only().doc("seconds it has gained less than a quarter of the way it wants to go, held back by a crowd or an obstacle; a new path is asked for at each full second; written by navigation");
    JAGE_FIELD(passing).read_only().doc("held back for a second: it goes through the agents that stand until it is clear of them; written by navigation");
    JAGE_FIELD(links).read_only().doc("the links ahead on its corridor, the one it is on first; written by navigation");
    JAGE_FIELD(link_time).read_only().doc("seconds on the link it is on; written by navigation");
    JAGE_FIELD(link_done).read_only().doc("Nav.CompleteLink ended its Script traversal: it lands at the link's end in the next nav.move; written by navigation");
}
JAGE_MIGRATION(NavAgent, 1)(jage::core::json::Value&) {}

namespace jage::navigation {
namespace {

using scene::Transform;

std::atomic<AuthorityFn> g_authority{nullptr};

constexpr float kArrived = 1e-3f;      // metres short of the end that count as there
constexpr float kCornerReached = 0.01f;
constexpr std::size_t kShortcut = 8;     // polygons ahead on its corridor an agent looks for a shorter way into
constexpr float kStuckShare = 0.25f;   // of the step it was told: a body that gains less is stuck
constexpr double kStuckSeconds = 1;    // of being held back after which it asks for a new path, and again each time
constexpr float kPassingRoom = 1.5f;   // radii of two agents within which one that passes is not yet clear of one that stands
constexpr float kJumpHeight = 0.5f;    // metres a jump's arc rises over its higher end
constexpr std::uint32_t kVisited = 64;  // polygons a step may cross: what the walk along the surface opens at most
constexpr int kShorterWalks = 4;       // walks with a shortened step before one beyond the speed is refused

float len_xz(Vec3 v) { return std::sqrt(v.x * v.x + v.z * v.z); }
float dist_xz(Vec3 a, Vec3 b) { return len_xz(Vec3{b.x - a.x, 0, b.z - a.z}); }
float dist2(Vec3 a, Vec3 b) { const float x = b.x - a.x, y = b.y - a.y, z = b.z - a.z; return x * x + y * y + z * z; }

bool finite(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

NavQuery query_of(const NavAgent& a) {
    NavQuery q;
    q.profile = a.profile;
    q.areas = a.areas;
    return q;
}

// The polygons walked from the corridor's start replace its head up to the furthest one it shares (Detour's corridor merge on stable ids);
// false when they share none.
bool merge_start(schema::Buffer<std::uint64_t, 16>& corridor, std::span<const std::uint64_t> visited) {
    if (visited.empty()) return true;
    std::ptrdiff_t far_path = -1, far_visited = -1;
    for (std::ptrdiff_t i = static_cast<std::ptrdiff_t>(corridor.size()) - 1; i >= 0 && far_path < 0; --i)
        for (std::ptrdiff_t j = static_cast<std::ptrdiff_t>(visited.size()) - 1; j >= 0; --j)
            if (corridor[static_cast<std::size_t>(i)] == visited[static_cast<std::size_t>(j)]) { far_path = i; far_visited = j; break; }
    if (far_path < 0) return false;
    static thread_local std::vector<std::uint64_t> merged;
    merged.clear();
    for (std::ptrdiff_t j = static_cast<std::ptrdiff_t>(visited.size()) - 1; j >= far_visited; --j) merged.push_back(visited[static_cast<std::size_t>(j)]);
    for (std::size_t i = static_cast<std::size_t>(far_path) + 1; i < corridor.size(); ++i) merged.push_back(corridor[i]);
    corridor.assign(merged.data(), merged.data() + merged.size());
    return true;
}

float wrap_degrees(float d) {
    if (!(std::fabs(d) < 1e6f)) return 0;
    while (d > 180) d -= 360;
    while (d <= -180) d += 360;
    return d;
}

constexpr std::uint32_t kNeighbours = 8;
constexpr float kMaxReach = 64;  // metres an agent looks for neighbours, however fast it is

struct V2 {
    float x = 0, z = 0;
};
V2 operator+(V2 a, V2 b) { return {a.x + b.x, a.z + b.z}; }
V2 operator-(V2 a, V2 b) { return {a.x - b.x, a.z - b.z}; }
V2 operator*(V2 a, float s) { return {a.x * s, a.z * s}; }
float dot(V2 a, V2 b) { return a.x * b.x + a.z * b.z; }
float det(V2 a, V2 b) { return a.x * b.z - a.z * b.x; }
float abs_sq(V2 a) { return dot(a, a); }

// A half-plane of permitted velocities: left of the directed line through `point`.
struct Line {
    V2 point, direction;
};

constexpr float kEpsilon = 1e-5f;

// The velocity on line `i` nearest `want` within the speed circle and left of every earlier line; false when none (RVO2's linear programs,
// from van den Berg et al. 2011).
bool lp1(std::span<const Line> lines, std::size_t i, float radius, V2 want, bool direction_opt, V2& out) {
    const float d = dot(lines[i].point, lines[i].direction);
    const float disc = d * d + radius * radius - abs_sq(lines[i].point);
    if (disc < 0) return false;
    const float sq = std::sqrt(disc);
    float t_left = -d - sq, t_right = -d + sq;
    for (std::size_t j = 0; j < i; ++j) {
        const float den = det(lines[i].direction, lines[j].direction);
        const float num = det(lines[j].direction, lines[i].point - lines[j].point);
        if (std::fabs(den) <= kEpsilon) {
            if (num < 0) return false;
            continue;
        }
        const float t = num / den;
        if (den >= 0) t_right = std::min(t_right, t);
        else t_left = std::max(t_left, t);
        if (t_left > t_right) return false;
    }
    if (direction_opt) {
        out = lines[i].point + lines[i].direction * (dot(want, lines[i].direction) > 0 ? t_right : t_left);
    } else {
        const float t = dot(lines[i].direction, want - lines[i].point);
        out = lines[i].point + lines[i].direction * std::clamp(t, t_left, t_right);
    }
    return true;
}

// The index of the first line the result breaks; lines.size() when it keeps all.
std::size_t lp2(std::span<const Line> lines, float radius, V2 want, bool direction_opt, V2& out) {
    if (direction_opt) out = want * radius;
    else if (abs_sq(want) > radius * radius) out = want * (radius / std::sqrt(abs_sq(want)));
    else out = want;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (det(lines[i].direction, lines[i].point - out) > 0) {
            const V2 kept = out;
            if (!lp1(lines, i, radius, want, direction_opt, out)) {
                out = kept;
                return i;
            }
        }
    }
    return lines.size();
}

// When no velocity keeps every line: the one that breaks them least, from line `begin` on.
void lp3(std::span<const Line> lines, std::size_t begin, float radius, V2& out) {
    float distance = 0;
    static thread_local std::vector<Line> projected;
    for (std::size_t i = begin; i < lines.size(); ++i) {
        if (det(lines[i].direction, lines[i].point - out) <= distance) continue;
        projected.clear();
        for (std::size_t j = 0; j < i; ++j) {
            Line l;
            const float d = det(lines[i].direction, lines[j].direction);
            if (std::fabs(d) <= kEpsilon) {
                if (dot(lines[i].direction, lines[j].direction) > 0) continue;
                l.point = (lines[i].point + lines[j].point) * 0.5f;
            } else {
                l.point = lines[i].point + lines[i].direction * (det(lines[j].direction, lines[i].point - lines[j].point) / d);
            }
            const V2 dir = lines[j].direction - lines[i].direction;
            const float len = std::sqrt(abs_sq(dir));
            if (len <= 0) continue;
            l.direction = dir * (1.0f / len);
            projected.push_back(l);
        }
        const V2 kept = out;
        if (lp2(projected, radius, V2{-lines[i].direction.z, lines[i].direction.x}, true, out) < projected.size()) out = kept;
        distance = det(lines[i].direction, lines[i].point - out);
    }
}

// One agent as steering sees it at the tick's start.
struct Body {
    V2 position, velocity;
    float radius = 0;
    float foot = 0, head = 0;  // two bodies on different floors do not meet
    std::uint8_t priority = 50;
    bool steers = false;
    bool stands = false;
    std::uint64_t order = 0;  // entity id: the tie between equal distances
};

struct Grid {
    float cell = 4;
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells;
    static std::uint64_t key(std::int32_t x, std::int32_t z) { return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) | static_cast<std::uint32_t>(z); }
    std::int32_t at(float v) const { return core::saturate_cast<std::int32_t>(std::floor(v / cell)); }
};

// ORCA against the eight nearest neighbours in reach, then the velocity nearest the preferred one within the speed.
V2 orca(const Body& me, std::uint32_t self, std::span<const Body> bodies, const Grid& grid, float reach, V2 preferred, float max_speed, float horizon, float dt, bool passing, bool& clear) {
    clear = true;
    struct Near { float d2; std::uint64_t order; std::uint32_t index; };
    Near near[kNeighbours];
    std::uint32_t count = 0;
    const std::int32_t x0 = grid.at(me.position.x - reach), x1 = grid.at(me.position.x + reach), z0 = grid.at(me.position.z - reach), z1 = grid.at(me.position.z + reach);
    for (std::int32_t z = z0; z <= z1; ++z)
        for (std::int32_t x = x0; x <= x1; ++x) {
            const auto it = grid.cells.find(Grid::key(x, z));
            if (it == grid.cells.end()) continue;
            for (const std::uint32_t j : it->second) {
                if (j == self || bodies[j].foot >= me.head || bodies[j].head <= me.foot) continue;
                const float d2 = abs_sq(bodies[j].position - me.position);
                if (d2 > reach * reach) continue;
                if (passing && bodies[j].stands) {
                    const float room = kPassingRoom * (me.radius + bodies[j].radius);
                    clear = clear && d2 > room * room;
                    continue;
                }
                const Near n{d2, bodies[j].order, j};
                const auto before = [](const Near& a, const Near& b) { return a.d2 != b.d2 ? a.d2 < b.d2 : a.order < b.order; };
                if (count < kNeighbours) near[count++] = n;
                else if (before(n, near[count - 1])) near[count - 1] = n;
                else continue;
                std::sort(near, near + count, before);
            }
        }
    Line lines[kNeighbours];
    const float inv_tau = 1.0f / horizon;
    for (std::uint32_t k = 0; k < count; ++k) {
        const Body& o = bodies[near[k].index];
        const V2 p = o.position - me.position, v = me.velocity - o.velocity;
        const float d2 = abs_sq(p), r = me.radius + o.radius, r2 = r * r;
        Line line;
        V2 u;
        if (d2 > r2) {
            const V2 w = v - p * inv_tau;
            const float w2 = abs_sq(w), dot1 = dot(w, p);
            if (dot1 < 0 && dot1 * dot1 > r2 * w2) {
                const float wl = std::sqrt(w2);
                const V2 unit = w * (1.0f / wl);
                line.direction = V2{unit.z, -unit.x};
                u = unit * (r * inv_tau - wl);
            } else {
                const float leg = std::sqrt(d2 - r2);
                if (det(p, w) > 0) line.direction = V2{p.x * leg - p.z * r, p.x * r + p.z * leg} * (1.0f / d2);
                else line.direction = V2{p.x * leg + p.z * r, -p.x * r + p.z * leg} * (-1.0f / d2);
                u = line.direction * dot(v, line.direction) - v;
            }
        } else {
            const float inv_dt = 1.0f / dt;
            const V2 w = v - p * inv_dt;
            const float wl = std::sqrt(abs_sq(w));
            // two at one point and speed part along x, the one of the lower id towards +x
            const V2 unit = wl > 0 ? w * (1.0f / wl) : V2{me.order < o.order ? 1.0f : -1.0f, 0};
            line.direction = V2{unit.z, -unit.x};
            u = unit * (r * inv_dt - wl);
        }
        // a neighbour that does not steer leaves all avoidance to this agent; a lower priority number yields nothing to a higher one
        const float share = !o.steers ? 1.0f : me.priority < o.priority ? 0.0f : me.priority > o.priority ? 1.0f : 0.5f;
        line.point = me.velocity + u * share;
        lines[k] = line;
    }
    V2 out{};
    const std::span<const Line> ls(lines, count);
    const std::size_t broke = lp2(ls, max_speed, preferred, false, out);
    if (broke < count) lp3(ls, broke, max_speed, out);
    return out;
}

struct SteerState {
    std::vector<Body> bodies;
    std::unordered_map<std::uint64_t, std::uint32_t> index;  // entity id to body, looked up only
    Grid grid;
};

struct Row {
    ecs::Entity entity{};
    NavAgent* agent = nullptr;
    const NavPath* path = nullptr;
    const Transform* transform = nullptr;
    Transform* moved = nullptr;  // where the system moves the entity
    const Mesh* mesh = nullptr;
    bool asks = false;           // its NavPath row takes a new request after the jobs
    std::uint32_t body = 0;      // nav.steer: its place among the bodies
    float refused = 0;           // metres of a step a query answered beyond the agent's speed, warned after the jobs
    bool entered = false, left = false;  // this tick's link events of the row, about `crossed`
    NavPathLink crossed{};
};

// What a system writes of a row; a chunk without such a row is only read, so its columns do not count as changed.
enum Touch : std::uint8_t { kNothing = 0, kAgent = 1, kMoves = 2 };

struct AgentsState {
    ecs::World* world = nullptr;
    ecs::Query rows;
    ecs::Query formations;
    ecs::Query bare;  // agents without a NavPath row yet
    std::vector<Row> list;
    std::vector<ecs::Entity> adds;
    std::vector<std::uint8_t> touch;
    std::vector<std::pair<std::uint64_t, const Row*>> events;  // by stable id
    SteerState steer;
    explicit AgentsState(ecs::World& w)
        : world(&w),
          rows(w, ecs::QueryDesc{{ecs::type_id<NavAgent>(), ecs::type_id<NavPath>(), ecs::type_id<Transform>()}, {}, {}, {}, false}),
          formations(w, ecs::QueryDesc{{ecs::type_id<NavFormation>(), ecs::type_id<NavAgent>(), ecs::type_id<NavPath>(), ecs::type_id<Transform>()}, {}, {}, {}, false}),
          bare(w, ecs::QueryDesc{{ecs::type_id<NavAgent>()}, {ecs::type_id<NavPath>()}, {}, {}, false}) {}
};

// The rows with authority a system has to write, in chunk order; each job writes only its own row.
template <typename Fn> void gather(AgentsState& s, ecs::World& world, Fn touch) {
    s.list.clear();
    detail::NavWorld* w = detail::find_world(world);
    for (ecs::ChunkView& v : s.rows.chunks()) {
        const std::span<const ecs::Entity> entities = v.entities();
        std::uint8_t all = kNothing;
        s.touch.assign(v.count, kNothing);
        {
            const std::span<const NavAgent> agents = v.get_read<NavAgent>();
            for (std::uint32_t r = 0; r < v.count; ++r) {
                if (!v.enabled(r)) continue;
                const std::uint8_t t = touch(agents[r]);
                if (t == kNothing || !has_authority(world, entities[r])) continue;
                s.touch[r] = t;
                all |= t;
            }
        }
        if (all == kNothing) continue;
        // the writing views first: they may move the chunk off a snapshot's block
        const std::span<NavAgent> agents = v.get<NavAgent>();
        const std::span<Transform> moved = (all & kMoves) != 0 ? v.get<Transform>() : std::span<Transform>{};
        const std::span<const Transform> transforms = v.get_read<Transform>();
        const std::span<const NavPath> paths = v.get_read<NavPath>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (s.touch[r] == kNothing) continue;
            const std::uint32_t p = agents[r].profile;
            const Mesh* m = (w != nullptr && p < w->meshes.size() && !w->changing) ? w->meshes[p].get() : nullptr;
            s.list.push_back(Row{entities[r], &agents[r], &paths[r], &transforms[r], (s.touch[r] & kMoves) != 0 ? &moved[r] : nullptr, m, false, 0, 0, false, false, {}});
        }
    }
}

template <typename Fn> void run_rows(std::vector<Row>& list, const char* name, Fn fn) {
    if (list.size() > 1 && jobs::started() && jobs::worker_count() > 1) {
        jobs::Counter done;
        jobs::ParallelForDesc d;
        d.name = name;
        d.subsystem = "navigation";
        d.count = list.size();
        d.batch = 16;
        d.fn = [&list, &fn](std::size_t begin, std::size_t end) {
            for (std::size_t i = begin; i < end; ++i) fn(list[i]);
        };
        d.signal = &done;
        jobs::parallel_for(std::move(d));
        jobs::wait(done);
    } else {
        for (Row& r : list) fn(r);
    }
}

void stand(NavAgent& a) {
    a.preferred_velocity = Vec3{};
    a.desired_velocity = Vec3{};
}

// A step round a corner's other side leaves a way back through it at the corridor's start: the furthest of its next polygons that the
// first one steps into comes second. The next link's first polygon stays: the way leads over it.
void cut_detour(NavAgent& a, const Mesh& mesh) {
    std::size_t ahead = a.corridor.size();
    if (!a.links.empty()) ahead = std::min(ahead, static_cast<std::size_t>(std::find(a.corridor.begin(), a.corridor.end(), a.links[0].from) - a.corridor.begin()) + 1);
    for (std::size_t k = std::min(ahead, kShortcut); k-- > 2;) {
        if (!mesh.adjacent(StableId{a.corridor[0]}, StableId{a.corridor[k]})) continue;
        a.corridor.erase(a.corridor.begin() + 1, a.corridor.begin() + static_cast<std::ptrdiff_t>(k));
        return;
    }
}

// The step `speed` allows in `dt`, with the rounding of the coordinates it is measured in.
float step_limit(const NavAgent& a, Vec3 at, const detail::MeshFrame& mf, float dt) {
    const Vec3 at_m = mf.to_mesh_point(at);
    return a.speed * dt + 4 * std::numeric_limits<float>::epsilon() * std::max({1.0f, std::fabs(at.x), std::fabs(at.z), std::fabs(at_m.x), std::fabs(at_m.z)});
}

enum class Walk : std::uint8_t { Lost, Walked, Refused };

// A walk no longer than `limit`: a slide round a corner beyond it walks again shorter, else it is refused with its length in `answered`.
Walk walk(const NavAgent& a, const Mesh& mesh, const detail::MeshFrame& mf, Vec3 to, float limit, Vec3& end_mesh, Vec3& end_local, std::span<std::uint64_t> visited, std::uint32_t& n, float& answered) {
    const Vec3 from = a.mesh_position;
    const Vec3 from_m = mf.to_mesh_point(from);
    if (!mesh.move_along(StableId{a.polygon}, from_m, mf.to_mesh_point(to), query_of(a), end_mesh, visited, n) || n == 0) return Walk::Lost;
    end_local = mf.to_local_point(end_mesh);
    const float step = dist_xz(from, end_local);
    if (step <= limit) return Walk::Walked;
    float k = limit / step;
    for (int i = 0; i < kShorterWalks; ++i, k *= 0.5f) {
        const Vec3 shorter{from.x + (to.x - from.x) * k, from.y, from.z + (to.z - from.z) * k};
        if (!mesh.move_along(StableId{a.polygon}, from_m, mf.to_mesh_point(shorter), query_of(a), end_mesh, visited, n) || n == 0) return Walk::Lost;
        end_local = mf.to_local_point(end_mesh);
        if (dist_xz(from, end_local) <= limit) return Walk::Walked;
    }
    answered = step;
    return Walk::Refused;
}

// Moves the corridor's start along the surface to `to`: the agent's point and polygon follow; false when its polygon left the mesh.
bool track(NavAgent& a, const Mesh& mesh, const detail::MeshFrame& mf, Vec3 to, float limit, float& refused) {
    std::uint64_t visited[kVisited];
    std::uint32_t n = 0;
    Vec3 end_mesh{}, end_local{};
    const Walk w = walk(a, mesh, mf, to, limit, end_mesh, end_local, visited, n, refused);
    if (w != Walk::Walked) return w == Walk::Refused;
    if (!merge_start(a.corridor, std::span<const std::uint64_t>(visited, n)) && !a.corridor.empty()) {
        a.corridor.clear();
        a.replan = a.has_destination;
    }
    if (n > 1) cut_detour(a, mesh);
    a.polygon = visited[n - 1];
    float y = end_mesh.y;
    if (mesh.height(StableId{a.polygon}, end_mesh, y)) {
        end_mesh.y = y;
        end_local = mf.to_local_point(end_mesh);
    }
    a.mesh_position = end_local;
    return true;
}

void ask(Row& row, std::uint64_t tick) {
    NavAgent& a = *row.agent;
    row.asks = true;
    a.waiting = true;
    a.path_tick = tick;
    a.path_goal = a.destination;
    a.replan = false;
    if (a.corridor.empty()) a.state = NavAgentState::Waiting;
}

// Forgets the links behind the agent: those whose first polygon left the corridor.
void trim_links(NavAgent& a) {
    std::size_t behind = 0;
    while (behind < a.links.size() && std::find(a.corridor.begin(), a.corridor.end(), a.links[behind].from) == a.corridor.end()) ++behind;
    a.links.erase(a.links.begin(), a.links.begin() + static_cast<std::ptrdiff_t>(behind));
}

void adopt(NavAgent& a, const NavPath& p, const Mesh& mesh, const detail::MeshFrame& mf) {
    a.waiting = false;
    if (p.status != NavStatus::Complete || p.polygons.empty()) {
        a.corridor.clear();
        a.partial = false;
        a.state = NavAgentState::NoPath;
        return;
    }
    a.corridor.assign(p.polygons.data(), p.polygons.data() + p.polygons.size());
    a.partial = p.partial;
    a.links.assign(p.links.data(), p.links.data() + p.links.size());
    // the agent walked on while the request waited: start the corridor at its polygon
    const std::uint64_t here[] = {a.polygon};
    if (merge_start(a.corridor, here)) {
        trim_links(a);
        return;
    }
    // on an edge or a vertex the search may start from another polygon that holds the same point
    Vec3 on_mesh{};
    if (mesh.closest_point(StableId{a.corridor[0]}, mf.to_mesh_point(a.mesh_position), on_mesh)) {
        const Vec3 on = mf.to_local_point(on_mesh);
        if (dist_xz(on, a.mesh_position) <= kCornerReached && std::fabs(on.y - a.mesh_position.y) <= mesh.profile().climb) {
            a.polygon = a.corridor[0];
            return;
        }
    }
    a.corridor.clear();
    a.replan = true;
}

// Takes the nearest polygon at the body; another one than before asks for a path from there. False off the mesh.
bool place(NavAgent& a, const Mesh& mesh, const detail::MeshFrame& mf, Vec3 at) {
    NavHit hit;
    if (!mesh.sample(mf.to_mesh_point(at), query_of(a), hit)) {
        stand(a);
        a.polygon = 0;
        a.velocity = Vec3{};
        a.corridor.clear();
        a.state = NavAgentState::OffMesh;
        return false;
    }
    if (hit.polygon.value != a.polygon) {
        a.polygon = hit.polygon.value;
        a.corridor.clear();
        a.links.clear();
        a.replan = true;
    }
    a.mesh_position = mf.to_local_point(hit.point);
    return true;
}

// The pace `to_go` metres before its stop.
float pace_of(const NavAgent& a, float to_go) { return a.auto_brake ? std::min(a.speed, std::sqrt(2 * a.acceleration * std::max(0.0f, to_go))) : a.speed; }

// How far the last step brought it along the way it wanted to go: held back for a second by a crowd or an obstacle, it asks for a new path
// and passes the agents that stand.
void watch(NavAgent& a, float dt) {
    // the pace it walks at undisturbed, not the velocity a crowd has slowed it to
    const float told = len_xz(a.preferred_velocity);
    const float wanted = told > 0 ? std::min(pace_of(a, a.remaining - a.stopping_distance), a.acceleration * static_cast<float>(kStuckSeconds)) : 0;
    const float gained = told > 0 ? (a.velocity.x * a.preferred_velocity.x + a.velocity.z * a.preferred_velocity.z) / told : 0;
    if (gained >= kStuckShare * wanted) {
        a.stuck_time = 0;
        return;
    }
    const double before = a.stuck_time;
    a.stuck_time += static_cast<double>(dt);
    if (std::floor(before / kStuckSeconds) == std::floor(a.stuck_time / kStuckSeconds)) return;
    a.replan = true;
    a.passing = true;
}

float link_seconds(const NavAgent& a, const NavPathLink& l) {
    if (l.kind == NavLinkKind::Teleport) return 0;
    const float x = l.end.x - l.start.x, y = l.end.y - l.start.y, z = l.end.z - l.start.z;
    return std::sqrt(x * x + y * y + z * z) / std::max(a.speed, 0.01f);
}

// On the link's far side: its polygon, the corridor from there, the next link.
void leave_link(NavAgent& a) {
    const std::uint64_t to = a.links[0].to;
    a.polygon = to;  // 0: its tile was rebuilt meanwhile, nav.follow places the agent
    const std::uint64_t* at = std::find(a.corridor.begin(), a.corridor.end(), to);
    if (at != a.corridor.end()) {
        a.corridor.erase(a.corridor.begin(), at);
    } else {
        a.corridor.clear();
        a.replan = a.has_destination;
    }
    a.links.erase(a.links.begin());
    a.link_time = 0;
    a.link_done = false;
}

// A door's two sides end a radius before it, so its crossing leaves the mesh: the body goes on towards the far side on its own motor, its
// link_time running. True once it is there; pushed away from the door it is placed and asks anew.
bool cross_door(Row& row, const Mesh& mesh, float dt) {
    NavAgent& a = *row.agent;
    const NavPathLink l = a.links[0];
    const Vec3 at = row.transform->position, before = a.mesh_position;
    const float radius = mesh.profile().radius;
    a.mesh_position = at;
    a.velocity = dt > 0 ? Vec3{(at.x - before.x) / dt, (at.y - before.y) / dt, (at.z - before.z) / dt} : Vec3{};
    watch(a, dt);
    a.link_time += static_cast<double>(dt);
    const Vec3 gap{l.end.x - l.start.x, 0, l.end.z - l.start.z}, rest{l.end.x - at.x, 0, l.end.z - at.z};
    const float left = len_xz(rest);
    if (left > len_xz(gap) + 2 * radius || std::fabs(l.end.y - at.y) > mesh.profile().height) {
        a.links.clear();
        a.corridor.clear();
        a.link_time = 0;
        a.polygon = 0;
        a.replan = true;
        return true;
    }
    if (left <= 0.5f * radius || gap.x * rest.x + gap.z * rest.z <= 0) {
        leave_link(a);
        a.mesh_position = l.end;
        row.crossed = l;
        row.left = true;
        return true;
    }
    stand(a);
    if (a.hold) return false;
    a.preferred_velocity = Vec3{rest.x / left * a.speed, 0, rest.z / left * a.speed};
    a.desired_velocity = a.preferred_velocity;
    return false;
}

void follow(Row& row, const detail::MeshFrame& mf, std::uint64_t tick, float dt) {
    NavAgent& a = *row.agent;
    const NavPath& p = *row.path;
    const Mesh* mesh = row.mesh;
    // nav.move carries it over the link, or the game does and completes it
    if (a.state == NavAgentState::OnLink) {
        stand(a);
        return;
    }
    if (!a.has_destination) {
        stand(a);
        a.velocity = Vec3{};
        a.stuck_time = 0;
        a.passing = false;
        a.state = NavAgentState::Idle;
        return;
    }
    if (mesh == nullptr) {
        stand(a);
        a.state = NavAgentState::OffMesh;
        return;
    }
    const Vec3 at = row.transform->position;
    if (a.link_time > 0 && !a.links.empty() && !cross_door(row, *mesh, dt)) return;
    if (a.polygon == 0 || !mesh->resident(StableId{a.polygon})) {
        a.polygon = 0;
        if (!place(a, *mesh, mf, at)) return;
    } else if (a.drive == NavDrive::Velocity) {
        const Vec3 before = a.mesh_position;
        float refused = 0;
        const bool walked = track(a, *mesh, mf, at, std::numeric_limits<float>::infinity(), refused);
        if (!walked) a.polygon = 0;
        // a body that fell to another floor or was pushed over an edge left the point it walked to
        const bool left = dist_xz(a.mesh_position, at) > mesh->profile().radius || std::fabs(a.mesh_position.y - at.y) > mesh->profile().climb;
        if ((!walked || left) && !place(a, *mesh, mf, at)) return;
        a.velocity = dt > 0 ? Vec3{(a.mesh_position.x - before.x) / dt, (a.mesh_position.y - before.y) / dt, (a.mesh_position.z - before.z) / dt} : Vec3{};
    }
    watch(a, dt);
    if (a.waiting && p.tick != a.path_tick) {
        a.waiting = false;
        a.replan = true;
    }
    if (a.waiting && p.status != NavStatus::Pending) adopt(a, p, *mesh, mf);
    const bool moved = dist2(a.destination, a.path_goal) > a.repath_distance * a.repath_distance;
    if (!a.waiting && (a.replan || moved || (a.corridor.empty() && a.state != NavAgentState::NoPath))) ask(row, tick);
    if (a.corridor.empty()) {
        stand(a);
        return;
    }
    // the corridor's run up to the next link, which the agent enters within its radius of the start: crowding may hold it beside the point
    const NavPathLink* next = nullptr;
    std::size_t run = 0;
    const auto look = [&] {
        trim_links(a);
        next = a.links.empty() ? nullptr : &a.links[0];
        run = next == nullptr ? a.corridor.size() : static_cast<std::size_t>(std::find(a.corridor.begin(), a.corridor.end(), next->from) - a.corridor.begin()) + 1;
    };
    look();
    if (next != nullptr && !a.hold && a.polygon == next->from && dist_xz(a.mesh_position, next->start) <= mesh->profile().radius && std::fabs(a.mesh_position.y - next->start.y) <= mesh->profile().height) {
        row.entered = true;
        // it starts from where the agent stands; a door is walked through by the game's own motor
        const bool door = a.drive == NavDrive::Velocity && next->link.id == 0;
        a.links[0].start = a.mesh_position;
        row.crossed = a.links[0];
        stand(a);
        a.link_time = 0;
        a.link_done = false;
        a.corner = a.links[0].end;
        if (door) {
            a.state = NavAgentState::Moving;
            (void)cross_door(row, *mesh, dt);
        } else {
            a.state = NavAgentState::OnLink;
        }
        return;
    }
    Vec3 target = a.destination;
    if (next != nullptr) target = next->start;
    else if (Vec3 target_m{}; mesh->closest_point(StableId{a.corridor[a.corridor.size() - 1]}, mf.to_mesh_point(a.destination), target_m)) target = mf.to_local_point(target_m);
    // every corner to the run's end: a corridor has at most one a polygon beside its two ends
    static thread_local std::vector<Vec3> corners;
    if (corners.size() < run + 2) corners.resize(run + 2);
    const std::uint32_t n = mesh->corridor_corners(mf.to_mesh_point(a.mesh_position), mf.to_mesh_point(target), std::span<const std::uint64_t>(a.corridor.data(), run), std::span<Vec3>(corners.data(), run + 2));
    if (n == 0) {
        a.corridor.clear();
        a.replan = true;
        stand(a);
        return;
    }
    if (mf.shifted)
        for (std::uint32_t i = 0; i < n; ++i) corners[i] = mf.to_local_point(corners[i]);
    std::uint32_t k = 0;
    while (k + 1 < n && dist_xz(a.mesh_position, corners[k]) <= kCornerReached) ++k;
    float remaining = dist_xz(a.mesh_position, corners[k]);
    for (std::uint32_t i = k + 1; i < n; ++i) remaining += dist_xz(corners[i - 1], corners[i]);
    a.corner = corners[k];
    a.remaining = remaining;
    const float to_go = remaining - a.stopping_distance;
    if (next == nullptr && to_go <= kArrived) {
        stand(a);
        a.passing = false;
        // the old path's end is no arrival while the path to a goal that moved away is pending
        const bool reaches = dist_xz(target, a.destination) <= a.repath_distance && std::fabs(target.y - a.destination.y) <= mesh->profile().height;
        a.state = a.waiting && !reaches ? NavAgentState::Waiting : NavAgentState::Arrived;
        return;
    }
    a.state = NavAgentState::Moving;
    if (a.hold) {
        stand(a);
        return;
    }
    const Vec3 d{corners[k].x - a.mesh_position.x, 0, corners[k].z - a.mesh_position.z};
    const float dl = len_xz(d);
    // a link is walked up to without braking
    float pace = next != nullptr ? a.speed : pace_of(a, to_go);
    if (dt > 0) pace = std::min(pace, (next != nullptr ? remaining : to_go) / dt);
    Vec3 want = dl > 0 ? Vec3{d.x / dl * pace, 0, d.z / dl * pace} : Vec3{};
    // within the acceleration from the velocity it was told last (a Velocity drive's motor may lag it)
    const Vec3 last = a.desired_velocity;
    const Vec3 dv{want.x - last.x, 0, want.z - last.z};
    const float dvl = len_xz(dv), cap = a.acceleration * dt;
    if (dvl > cap && dvl > 0) want = Vec3{last.x + dv.x / dvl * cap, 0, last.z + dv.z / dvl * cap};
    // never faster than its speed, which the game may have lowered since
    const float wl = len_xz(want);
    if (wl > a.speed * (1 + 4 * std::numeric_limits<float>::epsilon())) want = Vec3{want.x / wl * a.speed, 0, want.z / wl * a.speed};
    a.preferred_velocity = want;
    a.desired_velocity = want;
}

void turn(NavAgent& a, Vec3 motion, float dt) {
    if (motion.x * motion.x + motion.z * motion.z <= 1e-6f) return;
    const float target = static_cast<float>(core::detmath::atan2(static_cast<double>(motion.x), static_cast<double>(motion.z)) * (180.0 / 3.14159265358979323846));
    const float diff = wrap_degrees(target - a.yaw), step = a.angular_speed * dt;
    a.yaw = wrap_degrees(a.yaw + std::clamp(diff, -step, step));
}

schema::Quat yaw_rotation(float degrees) {
    const double half = static_cast<double>(degrees) * (3.14159265358979323846 / 360.0);
    return schema::Quat{0, static_cast<float>(core::detmath::sin(half)), 0, static_cast<float>(core::detmath::cos(half))};
}

// Lands the agent at the link's end: its polygon, the corridor from there, the next link.
void land(Row& row, const NavPathLink& l, float dt) {
    NavAgent& a = *row.agent;
    const Vec3 before = a.mesh_position;
    leave_link(a);
    a.mesh_position = l.end;
    a.state = NavAgentState::Moving;
    a.velocity = (dt > 0 && l.kind != NavLinkKind::Teleport) ? Vec3{(l.end.x - before.x) / dt, (l.end.y - before.y) / dt, (l.end.z - before.z) / dt} : Vec3{};
    row.moved->position = l.end;
    row.left = true;
    row.crossed = l;
}

// One step over the link: Teleport at once, Jump on a parabola, Ladder and Custom straight at the agent's speed; Script waits for the game.
void traverse(Row& row, float dt) {
    NavAgent& a = *row.agent;
    if (a.links.empty()) {
        a.state = NavAgentState::Moving;
        return;
    }
    const NavPathLink l = a.links[0];
    if (l.traverse == NavLinkTraverse::Script) {
        a.velocity = Vec3{};
        if (a.link_done) land(row, l, dt);
        return;
    }
    const double duration = static_cast<double>(link_seconds(a, l));
    a.link_time += static_cast<double>(dt);
    if (a.link_time >= duration) {
        land(row, l, dt);
        if (a.rotate) row.moved->rotation = yaw_rotation(a.yaw);
        return;
    }
    const float s = static_cast<float>(a.link_time / duration);
    Vec3 at{l.start.x + (l.end.x - l.start.x) * s, l.start.y + (l.end.y - l.start.y) * s, l.start.z + (l.end.z - l.start.z) * s};
    if (l.kind == NavLinkKind::Jump) at.y += 4 * (std::fabs(l.end.y - l.start.y) * 0.5f + kJumpHeight) * s * (1 - s);
    const Vec3 before = a.mesh_position;
    a.velocity = dt > 0 ? Vec3{(at.x - before.x) / dt, (at.y - before.y) / dt, (at.z - before.z) / dt} : Vec3{};
    a.mesh_position = at;
    if (a.rotate) turn(a, a.velocity, dt);
    row.moved->position = at;
    if (a.rotate) row.moved->rotation = yaw_rotation(a.yaw);
}

void move(ecs::World& world, Row& row, const detail::MeshFrame& mf, float dt) {
    NavAgent& a = *row.agent;
    const Mesh* mesh = row.mesh;
    if (mesh == nullptr) return;
    if (a.state == NavAgentState::OnLink) {
        traverse(row, dt);
        return;
    }
    if (a.polygon == 0) return;
    if (a.drive == NavDrive::Velocity) {
        if (a.rotate) turn(a, a.desired_velocity, dt);
        return;
    }
    const Vec3 v = a.desired_velocity;
    if (v.x == 0 && v.z == 0) {
        a.velocity = Vec3{};
        return;
    }
    const Vec3 before = a.mesh_position;
    if (!track(a, *mesh, mf, Vec3{before.x + v.x * dt, before.y, before.z + v.z * dt}, step_limit(a, before, mf, dt), row.refused)) {
        a.polygon = 0;
        a.corridor.clear();
        a.velocity = Vec3{};
        return;
    }
    if (row.refused > 0) {
        a.velocity = Vec3{};
        return;
    }
    const Vec3 at = a.mesh_position;
    a.velocity = dt > 0 ? Vec3{(at.x - before.x) / dt, (at.y - before.y) / dt, (at.z - before.z) / dt} : Vec3{};
    float ground = at.y;
    const float climb = mesh->profile().climb;
    physics::QueryFilter filter;
    filter.layers = static_cast<std::uint16_t>(mesh->profile().layers & 0xffffu);
    filter.kinematics = false;
    filter.dynamics = false;
    filter.ignore = row.entity;
    filter.ignore_below = physics::parts_of(world, row.entity);
    physics::Hit hit;
    if (climb > 0 && physics::raycast(world, Vec3{at.x, at.y + climb, at.z}, Vec3{0, -1, 0}, 2 * climb, hit, filter)) ground = hit.point.y;
    if (a.rotate) turn(a, a.velocity, dt);
    Transform& t = *row.moved;
    t.position = Vec3{at.x, ground, at.z};
    if (a.rotate) t.rotation = yaw_rotation(a.yaw);
}

// The motor of a Velocity drive applies what it is told: a crowd's push ends at the mesh's edge, as nav.move ends it for the others.
void keep_on_mesh(Row& row, const Mesh& mesh, const detail::MeshFrame& mf, float dt) {
    NavAgent& a = *row.agent;
    const Vec3 v = a.desired_velocity, from = a.mesh_position, to{from.x + v.x * dt, from.y, from.z + v.z * dt};
    std::uint64_t visited[kVisited];
    std::uint32_t n = 0;
    Vec3 end_mesh{}, end{};
    if (dt <= 0) return;
    const Walk w = walk(a, mesh, mf, to, step_limit(a, from, mf, dt), end_mesh, end, visited, n, row.refused);
    if (w == Walk::Refused) a.desired_velocity = Vec3{};
    if (w != Walk::Walked || dist_xz(end, to) <= 1e-4f) return;
    a.desired_velocity = Vec3{(end.x - from.x) / dt, 0, (end.z - from.z) / dt};
    // the rounding of a step within the limit
    const float pace = len_xz(a.desired_velocity);
    if (pace > a.speed) a.desired_velocity = Vec3{a.desired_velocity.x / pace * a.speed, 0, a.desired_velocity.z / pace * a.speed};
}

bool zero(Vec3 v) { return v.x == 0 && v.y == 0 && v.z == 0; }

// The steps the jobs refused, counted and warned in row order.
void warn_refused(ecs::World& world, std::span<const Row> list, const char* system, float dt) {
    for (const Row& r : list) {
        if (r.refused <= 0) continue;
        detail::world_of(world).refused_steps += 1;
        char text[256];
        std::snprintf(text, sizeof text, "%s: entity %u was answered a step of %.2f m where its speed allows %.3f m; it stands this tick", system, r.entity.index,
                      static_cast<double>(r.refused), static_cast<double>(r.agent->speed * dt));
        core::emit(core::Severity::Warning, "navigation", text);
    }
}

// Every agent is a neighbour, sleeping ones too; only the rows of the list steer.
void run_steer_rows(AgentsState& s, ecs::World& world, SteerState& st, float dt) {
    if (st.grid.cells.size() > 4 * st.bodies.size() + 256) st.grid.cells.clear();
    st.bodies.clear();
    for (auto& [key, cell] : st.grid.cells) cell.clear();
    const detail::NavWorld* w = detail::find_world(world);
    if (w == nullptr) return;
    for (ecs::ChunkView& v : s.rows.chunks()) {
        const std::span<const NavAgent> agents = v.get_read<NavAgent>();
        const std::span<const Transform> transforms = v.get_read<Transform>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            const NavAgent& a = agents[r];
            if (!v.enabled(r) || a.profile >= w->meshes.size()) continue;
            const NavProfile& profile = w->meshes[a.profile]->profile();
            // a sleeping agent and a body the game moves stand where their Transform says
            const Vec3 at = a.has_destination && a.drive == NavDrive::Transform && a.polygon != 0 ? a.mesh_position : transforms[r].position;
            Body b;
            b.position = V2{at.x, at.z};
            b.velocity = V2{a.velocity.x, a.velocity.z};
            b.foot = at.y;
            b.head = at.y + profile.height;
            b.radius = profile.radius;
            b.priority = a.priority;
            b.steers = a.avoidance && !a.hold && a.state == NavAgentState::Moving;
            b.stands = !b.steers && a.velocity.x == 0 && a.velocity.z == 0;
            b.order = v.entities()[r].id();
            st.grid.cells[Grid::key(st.grid.at(b.position.x), st.grid.at(b.position.z))].push_back(static_cast<std::uint32_t>(st.bodies.size()));
            st.index[b.order] = static_cast<std::uint32_t>(st.bodies.size());
            st.bodies.push_back(b);
        }
    }
    for (Row& r : s.list) r.body = st.index.at(r.entity.id());
    st.index.clear();
    const std::span<const Body> bodies(st.bodies);
    const Grid& grid = st.grid;
    const detail::MeshFrame mf = detail::mesh_frame(world);
    run_rows(s.list, "nav.steer", [bodies, &grid, mf, dt](Row& r) {
        NavAgent& a = *r.agent;
        const Body& me = bodies[r.body];
        const float reach = std::min(kMaxReach, a.speed * a.time_horizon + 2 * me.radius + 1);
        bool clear = false;
        const V2 out = orca(me, r.body, bodies, grid, reach, V2{a.preferred_velocity.x, a.preferred_velocity.z}, a.speed, a.time_horizon, dt, a.passing, clear);
        a.desired_velocity = Vec3{out.x, 0, out.z};
        // a velocity that steering left alone follows the corridor; who walks through a door is off the mesh for that stretch
        if (a.drive == NavDrive::Velocity && a.link_time <= 0 && (out.x != a.preferred_velocity.x || out.z != a.preferred_velocity.z)) keep_on_mesh(r, *r.mesh, mf, dt);
        if (clear && a.stuck_time == 0) a.passing = false;
    });
    warn_refused(world, s.list, "nav.steer", dt);
}

// The rows' link events of this system, in (StableId, entity) order, behind those of the tick's systems before it.
void link_events(ecs::World& world, detail::NavWorld& w, AgentsState& s) {
    s.events.clear();
    for (const Row& r : s.list) {
        if (!r.entered && !r.left) continue;
        const ecs::StableId* stable = world.get_read<ecs::StableId>(r.entity);
        s.events.emplace_back(stable != nullptr ? stable->value : 0, &r);
    }
    std::sort(s.events.begin(), s.events.end(), [](const auto& x, const auto& y) { return x.first != y.first ? x.first < y.first : x.second->entity.id() < y.second->entity.id(); });
    for (const auto& [stable, r] : s.events) {
        const NavPathLink& l = r->crossed;
        if (r->entered) w.entered.push_back(NavLinkEntered{schema::EntityRef{r->entity.id()}, l.link, l.kind, l.traverse, l.start, l.end});
        if (r->left) w.left.push_back(NavLinkLeft{schema::EntityRef{r->entity.id()}, l.link, l.kind, l.end});
    }
}

void update_formations(ecs::World& world, AgentsState& s) {
    JAGE_PROFILE_ZONE("nav.formations", "navigation");
    for (ecs::ChunkView& v : s.formations.chunks()) {
        const auto slots = v.get_read<NavFormation>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            const auto follower = v.entities()[i];
            if (!has_authority(world, follower)) continue;
            const auto leader = ecs::Entity::from_id(slots[i].leader.id);
            const auto* t = leader != follower && world.alive(leader) ? world.get_read<Transform>(leader) : nullptr;
            if (t) {
                const auto goal = scene::Mat4::trs(t->position, t->rotation, {1, 1, 1}).transform_point(slots[i].offset);
                if (finite(goal)) {
                    (void)set_destination(world, follower, goal);
                    continue;
                }
            }
            if (world.get_read<NavAgent>(follower)->has_destination) (void)stop(world, follower);
        }
    }
}

void run_follow(ecs::World& world, const sim::Tick& tick, void* user) {
    JAGE_PROFILE_ZONE("nav.follow", "navigation");
    AgentsState& s = *static_cast<AgentsState*>(user);
    s.adds.clear();
    for (ecs::ChunkView& v : s.bare.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (has_authority(world, v.entities()[r])) s.adds.push_back(v.entities()[r]);
    for (const ecs::Entity e : s.adds) (void)world.add(e, ecs::type_id<NavPath>());
    update_formations(world, s);
    // an agent without a destination sleeps: nothing of its row is read further or written
    gather(s, world, [](const NavAgent& a) -> std::uint8_t {
        return a.has_destination || a.state != NavAgentState::Idle || !zero(a.preferred_velocity) || !zero(a.desired_velocity) || !zero(a.velocity) ? kAgent : kNothing;
    });
    const float dt = static_cast<float>(tick.dt);
    const std::uint64_t step = tick.step;
    const detail::MeshFrame mf = detail::mesh_frame(world);
    run_rows(s.list, "nav.follow", [mf, step, dt](Row& r) { follow(r, mf, step, dt); });
    for (const Row& r : s.list) {
        if (!r.asks) continue;
        const NavAgent& a = *world.get_read<NavAgent>(r.entity);
        (void)request_path(world, r.entity, a.mesh_position, a.destination, query_of(a), step);
    }
    detail::NavWorld* w = detail::find_world(world);
    if (w == nullptr) return;
    w->entered.clear();
    w->left.clear();
    link_events(world, *w, s);
}

void run_steer(ecs::World& world, const sim::Tick& tick, void* user) {
    JAGE_PROFILE_ZONE("nav.steer", "navigation");
    AgentsState& s = *static_cast<AgentsState*>(user);
    gather(s, world, [](const NavAgent& a) -> std::uint8_t { return a.avoidance && !a.hold && a.state == NavAgentState::Moving ? kAgent : kNothing; });
    std::erase_if(s.list, [](const Row& r) { return r.mesh == nullptr; });
    if (s.list.empty()) return;
    run_steer_rows(s, world, s.steer, static_cast<float>(tick.dt));
}

void run_move(ecs::World& world, const sim::Tick& tick, void* user) {
    JAGE_PROFILE_ZONE("nav.move", "navigation");
    AgentsState& s = *static_cast<AgentsState*>(user);
    gather(s, world, [](const NavAgent& a) -> std::uint8_t {
        if (a.state == NavAgentState::OnLink) return !a.links.empty() && a.links[0].traverse == NavLinkTraverse::Script && !a.link_done && zero(a.velocity) ? kNothing : kAgent | kMoves;
        const bool told = a.desired_velocity.x != 0 || a.desired_velocity.z != 0;
        if (a.drive == NavDrive::Velocity) return told && a.rotate ? kAgent : kNothing;
        return told ? kAgent | kMoves : zero(a.velocity) ? kNothing : kAgent;
    });
    const float dt = static_cast<float>(tick.dt);
    // a root with a WorldPosition is sent and kept by it: the agent walks from there, and it follows what the agent walked
    for (const Row& r : s.list)
        if (r.moved != nullptr) scene::lead_transform(world, r.entity);
    const detail::MeshFrame mf = detail::mesh_frame(world);
    run_rows(s.list, "nav.move", [&world, mf, dt](Row& r) { move(world, r, mf, dt); });
    for (const Row& r : s.list)
        if (r.moved != nullptr) (void)scene::follow_transform(world, r.entity);
    warn_refused(world, s.list, "nav.move", dt);
    detail::NavWorld* w = detail::find_world(world);
    if (w == nullptr) return;
    link_events(world, *w, s);
}

}  // namespace

void set_authority(AuthorityFn fn) noexcept { g_authority.store(fn, std::memory_order_release); }

bool has_authority(const ecs::World& world, ecs::Entity entity) noexcept {
    const AuthorityFn fn = g_authority.load(std::memory_order_acquire);
    return fn == nullptr || fn(world, entity);
}

bool set_destination(ecs::World& world, ecs::Entity entity, Vec3 point) {
    if (!world.alive(entity) || !has_authority(world, entity)) return false;
    if (!finite(point)) {
        core::emit(core::Severity::Error, "navigation", "set_destination: the point is not finite");
        return false;
    }
    // an agent without NavPath gets it from nav.follow, so a loop that sends agents on their way moves no row
    if (!world.has<NavAgent>(entity)) {
        if (world.in_command_scope()) {
            core::emit(core::Severity::Error, "navigation", "set_destination: the entity has no NavAgent and a chunk call cannot add one; add the component before the step (manual 47, \"Agents\")");
            return false;
        }
        for (const ecs::TypeId t : {ecs::type_id<NavAgent>(), ecs::type_id<NavPath>()})
            if (!world.add(entity, t)) return false;
    }
    NavAgent& a = *world.get<NavAgent>(entity);
    // a caller may follow a moving goal with a call a tick: nav.follow asks again past repath_distance
    a.destination = point;
    if (!a.has_destination) {
        a.has_destination = true;
        a.replan = true;
        if (a.state != NavAgentState::OnLink) {
            a.state = NavAgentState::Waiting;
            a.polygon = 0;  // it slept: nav.follow places it from its Transform
        }
    }
    return true;
}

bool warp(ecs::World& world, ecs::Entity entity, Vec3 point) {
    const NavAgent* row = world.get_read<NavAgent>(entity);
    if (row == nullptr || !has_authority(world, entity)) return false;
    if (!finite(point)) {
        core::emit(core::Severity::Error, "navigation", "warp: the point is not finite");
        return false;
    }
    NavHit hit;
    if (!sample(world, point, query_of(*row), hit)) return false;
    NavAgent* a = world.get<NavAgent>(entity);
    a->polygon = hit.polygon.value;
    a->mesh_position = hit.point;
    a->corridor.clear();
    a->links.clear();
    a->link_time = 0;
    a->link_done = false;
    if (a->state == NavAgentState::OnLink) a->state = a->has_destination ? NavAgentState::Waiting : NavAgentState::Idle;
    a->velocity = Vec3{};
    stand(*a);
    a->replan = a->has_destination;
    if (const Transform* t = world.get_read<Transform>(entity)) {
        if (world.has<ecs::Parent>(entity)) world.get<Transform>(entity)->position = hit.point;
        else if (!scene::place_root_local(world, entity, hit.point, t->rotation)) return false;
    }
    return true;
}

bool stop(ecs::World& world, ecs::Entity entity) {
    NavAgent* a = world.has<NavAgent>(entity) && has_authority(world, entity) ? world.get<NavAgent>(entity) : nullptr;
    if (a == nullptr) return false;
    a->has_destination = false;
    a->waiting = false;
    a->corridor.clear();
    a->links.clear();
    a->link_time = 0;
    a->link_done = false;
    a->partial = false;
    a->replan = false;
    a->velocity = Vec3{};
    a->stuck_time = 0;
    a->passing = false;
    stand(*a);
    a->state = NavAgentState::Idle;
    return true;
}

bool complete_link(ecs::World& world, ecs::Entity entity) {
    NavAgent* a = world.get<NavAgent>(entity);
    if (a == nullptr || a->state != NavAgentState::OnLink || a->links.empty() || a->links[0].traverse != NavLinkTraverse::Script) return false;
    a->link_done = true;
    return true;
}

namespace detail {

void tiles_changed(ecs::World& world, std::uint32_t profile, std::span<const UnitTile> left, bool arrived) {
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<NavAgent>()}, {}, {}, {}, true});
    const auto gone = [&](std::uint64_t id) {
        const StableId s{id};
        for (const UnitTile& t : left)
            if (t.profile == profile && t.x == s.x() && t.z == s.z() && t.layer == s.layer()) return true;
        return false;
    };
    // a sleeping agent is placed anew with its next destination: only agents with one are written
    std::vector<ecs::Entity> touched;
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const NavAgent> agents = v.get_read<NavAgent>();
        for (std::uint32_t r = 0; r < v.count; ++r) {
            const NavAgent& a = agents[r];
            if (a.profile != profile || !a.has_destination) continue;
            bool crossed = a.polygon != 0 && gone(a.polygon);
            for (std::size_t i = 0; !crossed && i < a.corridor.size(); ++i) crossed = gone(a.corridor[i]);
            const bool on_link = (a.state == NavAgentState::OnLink || a.link_time > 0) && !a.links.empty();
            crossed = crossed || (on_link && gone(a.links[0].to));
            if (crossed || (arrived && (a.partial || a.state == NavAgentState::NoPath))) touched.push_back(v.entities()[r]);
        }
    }
    for (const ecs::Entity e : touched) {
        NavAgent& a = *world.get<NavAgent>(e);
        const bool on_link = (a.state == NavAgentState::OnLink || a.link_time > 0) && !a.links.empty();
        bool crossed = a.polygon != 0 && gone(a.polygon);
        if (crossed) a.polygon = 0;
        for (std::size_t i = 0; !crossed && i < a.corridor.size(); ++i) crossed = gone(a.corridor[i]);
        if (on_link && gone(a.links[0].to)) {
            a.links[0].to = 0;  // the rebuilt tile numbers its polygons anew: it lands by its position
            crossed = true;
        }
        if (crossed) {
            a.corridor.clear();
            a.links.resize(on_link ? 1 : 0);
        }
        a.replan = true;
    }
}

void meshes_replaced(ecs::World& world) {
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<NavAgent>()}, {}, {}, {}, true});
    std::vector<ecs::Entity> touched;
    for (ecs::ChunkView& v : q.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (v.get_read<NavAgent>()[r].has_destination) touched.push_back(v.entities()[r]);
    for (const ecs::Entity e : touched) {
        NavAgent& a = *world.get<NavAgent>(e);
        a.polygon = 0;
        a.corridor.clear();
        a.links.clear();
        if (a.state == NavAgentState::OnLink) a.state = NavAgentState::Waiting;
        a.link_time = 0;
        a.link_done = false;
        a.replan = true;
    }
}

}  // namespace detail
}  // namespace jage::navigation

JAGE_SYSTEM("nav.follow", "navigation") {
    s.group(jage::schema::SystemGroup::Simulation).order(std::numeric_limits<std::int32_t>::max() - 103).reads<jage::scene::Transform, jage::ecs::StableId, NavFormation, jage::scene::SceneOrigin>().writes<NavAgent, NavPath>()
        .doc("keeps each agent's corridor, asks its NavPath row for a path when the destination moved or a tile under it changed, pulls its corners to the path's end or the next link, enters a link at its start and sets its preferred velocity (manual 47)");
}
JAGE_SYSTEM("nav.steer", "navigation") {
    s.group(jage::schema::SystemGroup::Simulation).order(std::numeric_limits<std::int32_t>::max() - 102).reads<jage::scene::Transform, jage::scene::SceneOrigin>().writes<NavAgent>()
        .doc("steers each moving agent round its eight nearest neighbours of the tick's start positions with reciprocal velocity obstacles (ORCA) into its desired velocity (manual 47)");
}
JAGE_SYSTEM("nav.move", "navigation") {
    s.group(jage::schema::SystemGroup::Simulation).order(std::numeric_limits<std::int32_t>::max() - 101).reads<jage::ecs::StableId, jage::scene::SceneOrigin>().writes<NavAgent, jage::scene::Transform, jage::scene::WorldPosition>()
        .doc("moves each Transform-driven agent along the mesh by its desired velocity, its height from a statics ray within its climb, and turns it; carries agents over Auto links and lands completed Script ones (manual 47)");
}

namespace jage::navigation {
namespace {

std::shared_ptr<void> attach(sim::Simulation& simulation) {
    auto state = std::make_shared<AgentsState>(simulation.world());
    const auto add = [&](const char* name, void (*fn)(ecs::World&, const sim::Tick&, void*)) {
        sim::System sys = sim::declared(name);
        sys.main = fn;
        sys.user = state.get();
        sys.should_run = [](void* user) { return has_mesh(*static_cast<AgentsState*>(user)->world); };
        std::string error;
        if (simulation.add(std::move(sys), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "navigation", std::string(name) + ": " + error); return false; }
        return true;
    };
    if (!add("nav.follow", &run_follow) || !add("nav.steer", &run_steer) || !add("nav.move", &run_move)) return nullptr;
    return state;
}

bool agent_has_places(const NavAgent& a) noexcept {
    return a.has_destination || a.state != NavAgentState::Idle || a.polygon != 0 || !a.corridor.empty() || !a.links.empty() || !zero(a.preferred_velocity) || !zero(a.desired_velocity) || !zero(a.velocity);
}

void map_agent_places(NavAgent& a, const scene::OriginMap* map, bool turns, std::vector<std::string>* names) {
    const auto name = [&](const char* field) { if (names != nullptr) names->emplace_back(field); };
    if (a.has_destination) {
        name("NavAgent.destination");
        name("NavAgent.path_goal");
        if (map != nullptr) {
            a.destination = map->point(a.destination);
            a.path_goal = map->point(a.path_goal);
        }
    }
    if (a.polygon != 0 || !a.corridor.empty() || a.state == NavAgentState::OnLink || a.link_time > 0) {
        name("NavAgent.mesh_position");
        if (map != nullptr) a.mesh_position = map->point(a.mesh_position);
    }
    if (!a.corridor.empty() || a.state == NavAgentState::OnLink) {
        name("NavAgent.corner");
        if (map != nullptr) a.corner = map->point(a.corner);
    }
    if (!a.links.empty()) {
        name("NavAgent.links");
        if (map != nullptr) {
            for (NavPathLink& l : a.links) {
                l.start = map->point(l.start);
                l.end = map->point(l.end);
            }
        }
    }
    if (!turns) return;
    if (!zero(a.preferred_velocity)) {
        name("NavAgent.preferred_velocity");
        if (map != nullptr) { const Vec3 v = map->direction(a.preferred_velocity); a.preferred_velocity = Vec3{v.x, 0, v.z}; }
    }
    if (!zero(a.desired_velocity)) {
        name("NavAgent.desired_velocity");
        if (map != nullptr) { const Vec3 v = map->direction(a.desired_velocity); a.desired_velocity = Vec3{v.x, 0, v.z}; }
    }
    if (!zero(a.velocity)) {
        name("NavAgent.velocity");
        if (map != nullptr) a.velocity = map->direction(a.velocity);
    }
    if (a.has_destination || a.state != NavAgentState::Idle) {
        name("NavAgent.yaw");
        if (map != nullptr) {
            const double rad = static_cast<double>(a.yaw) * (3.14159265358979323846 / 180.0);
            const Vec3 dir = map->direction(Vec3{static_cast<float>(core::detmath::sin(rad)), 0, static_cast<float>(core::detmath::cos(rad))});
            if (dir.x * dir.x + dir.z * dir.z > 1e-12f)
                a.yaw = wrap_degrees(static_cast<float>(core::detmath::atan2(static_cast<double>(dir.x), static_cast<double>(dir.z)) * (180.0 / 3.14159265358979323846)));
        }
    }
}

bool path_has_places(const NavPath& p) noexcept {
    return p.status != NavStatus::NoMesh || !p.corners.empty() || !p.links.empty();
}

void map_path_places(NavPath& p, const scene::OriginMap* map, std::vector<std::string>* names) {
    const auto name = [&](const char* field) { if (names != nullptr) names->emplace_back(field); };
    name("NavPath.from");
    name("NavPath.to");
    if (map != nullptr) {
        p.from = map->point(p.from);
        p.to = map->point(p.to);
    }
    if (!p.corners.empty()) {
        name("NavPath.corners");
        if (map != nullptr) for (Vec3& c : p.corners) c = map->point(c);
    }
    if (!p.links.empty()) {
        name("NavPath.links");
        if (map != nullptr) {
            for (NavPathLink& l : p.links) {
                l.start = map->point(l.start);
                l.end = map->point(l.end);
            }
        }
    }
}

void follow_origin(ecs::World& world, const scene::OriginMap& map) {
    JAGE_PROFILE_ZONE("nav.origin", "navigation");
    const bool turns = map.space == scene::WorldSpace::Geodetic;
    ecs::Query agents(world, ecs::QueryDesc{{ecs::type_id<NavAgent>()}, {}, {}, {}, true});
    for (ecs::ChunkView& v : agents.chunks()) {
        const std::span<const NavAgent> read = v.get_read<NavAgent>();
        bool any = false;
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (agent_has_places(read[r])) { any = true; break; }
        if (!any) continue;
        const std::span<NavAgent> rows = v.get<NavAgent>();
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (agent_has_places(rows[r])) map_agent_places(rows[r], &map, turns, nullptr);
    }
    ecs::Query paths(world, ecs::QueryDesc{{ecs::type_id<NavPath>()}, {}, {}, {}, true});
    for (ecs::ChunkView& v : paths.chunks()) {
        const std::span<const NavPath> read = v.get_read<NavPath>();
        bool any = false;
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (path_has_places(read[r])) { any = true; break; }
        if (!any) continue;
        const std::span<NavPath> rows = v.get<NavPath>();
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (path_has_places(rows[r])) map_path_places(rows[r], &map, nullptr);
    }
}

void map_record(ecs::World& world, ecs::Entity e, std::span<const ecs::TypeId> written, bool, const scene::OriginMap* map, std::vector<std::string>& names) {
    const auto wrote = [&](ecs::TypeId type) { return std::find(written.begin(), written.end(), type) != written.end() && world.has(e, type); };
    const bool turns = (map != nullptr ? map->space : scene::world_space(world)) == scene::WorldSpace::Geodetic;
    if (wrote(ecs::type_id<NavAgent>())) {
        if (const NavAgent* r = world.get_read<NavAgent>(e); r != nullptr && agent_has_places(*r)) {
            if (map != nullptr) map_agent_places(*world.get<NavAgent>(e), map, turns, &names);
            else { NavAgent copy = *r; map_agent_places(copy, nullptr, turns, &names); }
        }
    }
    if (wrote(ecs::type_id<NavPath>())) {
        if (const NavPath* r = world.get_read<NavPath>(e); r != nullptr && path_has_places(*r)) {
            if (map != nullptr) map_path_places(*world.get<NavPath>(e), map, &names);
            else { NavPath copy = *r; map_path_places(copy, nullptr, &names); }
        }
    }
}

[[maybe_unused]] const bool g_nav_follower = scene::add_origin_follower(&follow_origin);
[[maybe_unused]] const bool g_nav_mapper = scene::add_place_mapper(&map_record);
const schema::Registration g_systems{[] { sim::register_world_systems(&attach); }};

}  // namespace
}  // namespace jage::navigation
