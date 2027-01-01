#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <unordered_map>
#include <vector>

#include "jage/editor/session.hpp"
#include "jage/schema/types.hpp"

// Rays against what the Scene view shows (manual 14, "Snapping"): drawn triangles, terrain, water and optional colliders.
namespace jage::editor {

struct SurfaceHit {
    schema::Vec3 point{}, normal{0, 1, 0};  // the normal faces the ray's origin
    float distance = 0;
    std::uint64_t entity = 0;               // the world entity that draws it, 0 for terrain
    bool pending = false;                   // a mesh on the way is still being read: its bounds stood in for it
    bool around = false;                    // one whose bounds hold the ray's origin is: it was left out, also where nothing was met
    std::uint32_t part = 0, triangle = 0;   // of the entity's mesh: the part its material of that number draws, and the triangle in the part's index list
    std::array<float, 3> weights{1, 0, 0};  // how near the place is to each corner of the triangle, 1 in sum; of a terrain nothing of the three is set
};
// Asked on the calling thread, once for each thing a query meets: true leaves the world entity out.
using LeftOut = std::function<bool(std::uint64_t entity)>;
// The nearest surface along `direction` within `reach` metres, in the document's placement or `as_drawn`; `skip`: world entities, ascending. `wait` reads
// the meshes it meets, else their bounds stand in; a figure is posed here with `wait` or `pose_now`, else a job does it and its last pose stands in.
[[nodiscard]] bool surface_ray(Session& s, const schema::Vec3& origin, const schema::Vec3& direction, float reach, std::span<const std::uint64_t> skip, SurfaceHit& hit, bool wait = true, bool as_drawn = false, const LeftOut* left_out = nullptr, bool pose_now = false);

// Where a hit lies in its mesh: it stays true when the object moves, its bones pose it or a shape key is set.
struct MeshPlace {
    scene::LocalId object{};                // in the active document; invalid for an entity that no object of it draws
    std::uint64_t mesh = 0;                 // the mesh asset, 0 for a greybox
    std::uint32_t part = 0, triangle = 0;
    std::array<float, 3> weights{1, 0, 0};
    std::array<float, 2> uv{};              // of the first UV set, 0 without one
    schema::Vec3 rest{}, rest_normal{0, 1, 0};  // in the mesh's own space and its rest form
    bool pending = false;                   // the mesh is still read: ask again
};
// False for terrain and, without `wait`, while the mesh is still read (`pending`).
[[nodiscard]] bool mesh_place(Session& s, const SurfaceHit& hit, MeshPlace& out, bool wait = true);

// The drawn triangles that meet a box, in world space: meshes and greyboxes at their nearest level of detail, terrain at its sample spacing.
struct SurfaceTriangle {
    static constexpr std::uint8_t kTwoSided = 1, kSeeThrough = 2, kStatic = 4, kTerrain = 8;
    schema::Vec3 a{}, b{}, c{};  // counter-clockwise seen from the drawn side
    std::uint64_t entity = 0;    // the world entity that draws it, 0 for terrain
    std::uint8_t flags = 0;
};
struct TriangleQuery {
    schema::Vec3 lo{}, hi{};
    std::span<const std::uint64_t> only{}, skip{};  // world entities, ascending; an empty `only` takes everything
    std::size_t first = 0;                          // how many to leave out: the next page starts where the last one ended
    bool wait = true;                               // finishes the meshes the box meets; else they are left out and `pending` says so
};
struct TriangleAnswer {
    std::size_t written = 0, total = 0;  // total: in the box, the ones that did not fit among them
    bool pending = false;
};
[[nodiscard]] TriangleAnswer triangles_in_box(Session& s, const TriangleQuery& query, std::span<SurfaceTriangle> out);

enum class WaterDropMode : std::uint8_t { Auto = 0, Surface = 1, Through = 2 };

struct DropQueryItem {
    std::array<float, 3> lo{};
    std::array<float, 3> hi{};
    bool buoyant = false;
};

struct DropQueryOptions {
    float reach = 10000.0f;
    bool align = false;
    WaterDropMode water = WaterDropMode::Auto;
    bool colliders = false;
    bool wait = true;
    LeftOut left_out;
};

struct DropQueryResult {
    bool hit = false;
    float ground = 0.0f;
    schema::Vec3 normal{0, 1, 0};
    bool on_water = false;
    bool pending = false;
    std::uint64_t entity = 0;  // the world entity that draws the ground, 0 for terrain, water and colliders
    float highest = 0.0f;      // of all rays of a box, where `ground` with `align` is the middle's
    bool highest_pending = false;
};

// Whether a world entity draws a material that is cut out or seen through, as leaves are.
[[nodiscard]] bool draws_foliage(Session& s, std::uint64_t entity);

struct EntityDrawnMap {
    std::unordered_map<std::uint64_t, std::array<float, 6>> bounds_by_world;
    std::unordered_map<std::uint64_t, std::uint64_t> world_by_stable;
};

// One pass over the renderer's instance store (and world StableIds when streamed) for O(1) bounds lookups across many objects.
void build_drawn_map(Session& s, EntityDrawnMap& out);

// Drawn world bounds of `ids` (and their descendants) from a prebuilt map; returns false when none drew anything.
[[nodiscard]] bool lookup_drawn_bounds(Session& s, const scene::Document& doc, const EntityDrawnMap& map,
                                       std::span<const scene::LocalId> ids, float lo[3], float hi[3],
                                       std::vector<std::uint64_t>* world_ids = nullptr);

// Batched downward drop queries for many objects over meshes, greyboxes, terrain, water and optional static colliders.
void batch_drop_ground(Session& s, std::span<const std::uint64_t> skip, std::span<const DropQueryItem> items,
                       const DropQueryOptions& options, std::vector<DropQueryResult>& out);

struct VertexHit {
    schema::Vec3 point{};
    std::uint64_t entity = 0;  // 0 for a terrain sample
    bool pending = false;      // a mesh near the ray is still being read
    float off = 0;             // how far from the ray, as a share of the distance
};
// The vertex in sight nearest to a ray: of meshes, greyboxes and terrain samples at most `spread` metres off it per metre of distance;
// of the world entities `entities` alone (`only`) or of everything but them.
[[nodiscard]] bool nearest_vertex(Session& s, const schema::Vec3& origin, const schema::Vec3& direction, float spread, std::span<const std::uint64_t> entities, bool only, VertexHit& hit, bool wait = true, bool cylinder = false);

}  // namespace jage::editor
