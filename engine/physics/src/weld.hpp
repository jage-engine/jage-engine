#pragma once
// Welded edges of static leaves (manual 35, "Static seams"): plain float geometry, no Jolt type and no libm call.
#include <cstddef>
#include <cstdint>
#include <vector>

#include "jage/physics/physics.hpp"

namespace jage::physics::detail {

struct F3 { float x = 0, y = 0, z = 0; };
inline F3 operator+(F3 a, F3 b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline F3 operator-(F3 a, F3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline F3 operator*(F3 a, float s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
inline float dot(F3 a, F3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline F3 cross(F3 a, F3 b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
// Rotation of v by the unit quaternion (x, y, z, w).
inline F3 rotate(float qx, float qy, float qz, float qw, F3 v) noexcept {
    const F3 u{qx, qy, qz};
    const F3 t = cross(u, v) * 2.0f;
    return v + t * qw + cross(u, t);
}

constexpr std::uint32_t kWeldMaxPlanes = 32;
constexpr float kWeldParallel = 0.9999985f;  // cos 0.1 degree: a face of S with the kept face's normal
constexpr float kWeldFace = 0.9998477f;      // cos 1 degree: a contact normal along the buried face's
constexpr float kWeldLean = 0.001f;          // an edge contact's normal leaning over the buried face
constexpr float kWeldOn = 0.001f;            // a point on a plane or in a leaf
constexpr float kWeldReach = 0.002f;         // a contact point at the edge or on the buried face
constexpr float kWeldShortest = 0.01f;       // the shortest welded interval
constexpr float kWeldSunk = 0.022f;          // how far behind the kept face a leaf at rest reaches: Jolt's penetration slop and kWeldReach

// One Box or Convex leaf: planes n . x <= d and edges between two of them, in one body's centre-of-mass space.
struct Polytope {
    struct Edge { std::uint16_t p0 = 0, p1 = 0; std::uint8_t f0 = 0, f1 = 0; };
    std::uint32_t sub = 0;  // the leaf's sub-shape id value
    std::vector<F3> normals, points;
    std::vector<float> d;
    std::vector<Edge> edges;
    F3 lo{}, hi{};
};
void polytope_bounds(Polytope& p);

// A stretch of an edge between kept face A and buried face B along which another leaf continues A, in the edge's leaf's space.
struct WeldInterval { F3 start{}, dir{}; float length = 0; F3 a{}, b{}; float depth = 0; };
// The welded intervals of t against s and of s against t, both in the space they share, from one decision per pair of planes.
void weld_pair(const Polytope& t, const Polytope& s, std::vector<WeldInterval>& out_t, std::vector<WeldInterval>& out_s);

// The rule's verdict on a contact at local point p with normal n (from the leaf to the other body) against one interval, in the leaf's body space.
enum class WeldClause : std::uint8_t { None = 0, Edge = 1, Face = 2 };
struct WeldedEdge {
    float start[3], dir[3], length, a[3], b[3], depth;
    std::uint32_t sub;    // the leaf's sub-shape id value
    std::uint32_t layer;  // the object layer of the leaf that welds it
    std::uint32_t other;  // that leaf's body index
};
static_assert(sizeof(WeldedEdge) == 68, "a welded edge is 68 bytes");
WeldClause weld_clause(const WeldedEdge& e, F3 p, F3 n) noexcept;
float weld_reach(const WeldedEdge& e, F3 support) noexcept;

// A body's centre-of-mass space in another's, composed in double: x' = q x + t.
struct WeldPlacement { double q[4] = {0, 0, 0, 1}, t[3] = {0, 0, 0}; };
void place(Polytope& p, const WeldPlacement& r);
WeldInterval unplace(const WeldInterval& w, const WeldPlacement& r);

inline bool welded_edge_less(const WeldedEdge& a, const WeldedEdge& b) noexcept {
    if (a.sub != b.sub) return a.sub < b.sub;
    for (int k = 0; k < 3; ++k) if (a.start[k] != b.start[k]) return a.start[k] < b.start[k];
    for (int k = 0; k < 3; ++k) if (a.a[k] != b.a[k]) return a.a[k] < b.a[k];
    for (int k = 0; k < 3; ++k) if (a.b[k] != b.b[k]) return a.b[k] < b.b[k];
    if (a.other != b.other) return a.other < b.other;
    if (a.length != b.length) return a.length < b.length;
    return a.depth < b.depth;
}

// One precomputed intra-block weld in the owning part's centre-of-mass space; other_part indexes PreparedBlock::Impl::parts.
struct BlockWeld {
    std::uint16_t part = 0;
    std::uint16_t other_part = 0;
    WeldedEdge edge{};
};

struct BodyWelds {
    std::vector<WeldedEdge> edges;      // sorted by welded_edge_less
    std::vector<std::uint32_t> peers;   // sorted unique external body indices sharing a weld with this body
    std::uint32_t unwelded_hulls = 0;   // static hulls over 32 planes on this body
};

struct WeldTable {
    std::vector<BodyWelds> bodies;                   // by Jolt body index
    std::size_t edge_count = 0;                      // total edges across bodies
    std::vector<std::uint32_t> dirty;                // body indices whose welds are updated at the sync or commit end
    std::uint32_t unwelded_hulls = 0;
    [[nodiscard]] const BodyWelds* of(std::uint32_t index) const noexcept {
        return index < bodies.size() && !bodies[index].edges.empty() ? &bodies[index] : nullptr;
    }
};

// Test hook: every contact Jolt validates against a static body, as the rule saw it, while a list is set.
struct ContactSeen {
    Vec3 point{}, normal{};
    std::uint32_t body = 0;
    WeldClause matched = WeldClause::None;
    WeldClause discarded = WeldClause::None;
    float reach = 0;
    std::uint32_t reach_evals = 0;
};
void trace_static_contacts(ecs::World& world, std::vector<ContactSeen>* out);
[[nodiscard]] std::size_t weld_bodies_capacity(ecs::World& world);
[[nodiscard]] std::vector<WeldedEdge> welded_edges_of_block(ecs::World& world, std::uint32_t chunk, std::uint32_t part);

}  // namespace jage::physics::detail
