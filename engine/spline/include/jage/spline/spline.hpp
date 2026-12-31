#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/core/vec3d.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Splines (manual 36): a cardinal curve with an arc-length table, rotation-minimising frames, sweeps, arrays, corridors on height grids
// and the follower. Every derivation is a pure double-precision function (detmath, no contraction): the same bits on every platform.
namespace jage::spline {

using core::Vec3d;
using schema::Quat;
using schema::Vec2;
using schema::Vec3;
using schema::Vec4;

struct SplineMeshTag { static constexpr std::string_view name = "mesh"; };          // the renderer's mesh asset tag
struct SplineMaterialTag { static constexpr std::string_view name = "material"; };  // the renderer's material asset tag

constexpr std::uint32_t kInlinePoints = 16;     // control points stored inside the component; more spill to the heap
constexpr std::uint32_t kMaxSweepRings = 65536; // a sweep over more rings than this is refused with a named validation
constexpr double kFlatRibbonWidth = 4;          // metres: the sweep of an empty profile

enum class SweepColliders : std::uint8_t { None = 0, Static = 1 };
enum class ArrayPlacement : std::uint8_t { Interval = 0, Count = 1, Positions = 2 };
enum class ArrayAlign : std::uint8_t { Frame = 0, Upright = 1 };
enum class CountAnchor : std::uint8_t { Between = 0, Inclusive = 1, Start = 2 };
enum class CorridorMode : std::uint8_t { Flatten = 0, Carve = 1, Raise = 2 };
enum class CorridorShape : std::uint8_t { Smooth = 0, Linear = 1, Sharp = 2 };
enum class LoopMode : std::uint8_t { Clamp = 0, Loop = 1, PingPong = 2 };

// The curve: control points in the entity's space, a cardinal tangent of `tension` times the chord of the neighbours (0.5 is
// Catmull-Rom, 0 straight chords), a closed flag that wraps the last point to the first.
struct Spline {
    schema::Buffer<Vec3, kInlinePoints> points;
    bool closed = false;
    float tension = 0.5f;
    std::uint32_t samples_per_segment = 32;  // density of the arc-length table
};

// A cross-section swept along the curve (D-198). The profile is a polyline in the frame's right (x) and up (y) plane; an open profile
// authored left to right faces up, a closed one faces outward whatever its winding.
struct SplineSweep {
    schema::Buffer<Vec2, kInlinePoints> profile;  // empty: a flat 4 m ribbon
    bool profile_closed = false;
    schema::AssetRef<SplineMaterialTag> material{};
    float step = 1;           // metres between rings
    float u_scale = 1;        // metres per UV unit across the profile
    float v_scale = 1;        // metres per UV unit downstream: V is the distance from the start over v_scale
    float start = 0;          // arc window in metres
    float end = 0;            // 0: to the end
    SweepColliders colliders = SweepColliders::None;
    std::uint32_t layers = 1;
    bool cast_shadows = true;
    float crease_angle = 40;  // degrees: a profile corner that turns more than this is faceted, not smoothed
    bool caps = false;        // flat end caps on a closed profile
    schema::Buffer<float, kInlinePoints> widths;  // metres per control point, linear in arc length between them; empty: the profile as authored
    schema::Buffer<float, kInlinePoints> rolls;   // degrees per control point the section turns about the tangent (right side up); empty: none
};

// A module repeated along the curve (D-198): interval, an exact count, or surveyed positions. Modules are one combined mesh
// drawn by the renderer, never entities; `prefab` names interactable modules, which the scene holds as entities.
struct SplineArray {
    schema::AssetRef<SplineMeshTag> mesh{};
    schema::AssetRef<SplineMaterialTag> material{};
    ArrayPlacement placement = ArrayPlacement::Interval;
    float interval = 10;
    std::uint32_t count = 1;
    schema::Buffer<float, kInlinePoints> positions;  // Positions: arc lengths in metres
    float start = 0;
    float end = 0;                                   // 0: to the end
    Vec3 offset{};                                   // in frame space: x right, y up, z along
    ArrayAlign align = ArrayAlign::Frame;
    CountAnchor anchor = CountAnchor::Between;
    float min_spacing = 0;                           // Count: the authored plausible band; outside it a named warning, the count stays
    float max_spacing = 0;
    schema::StringId prefab{};                       // prefabs/<name>: modules that are entities instead of drawn geometry
    std::uint32_t layers = 1;
    bool cast_shadows = true;
};

// A surface the ground is clamped against (D-199): inside the bed the height is set, across the shoulder the ground is cut or filled to an
// envelope that opens out to the band's edge. There is no opacity: applying twice changes nothing.
struct SplineCorridor {
    float width = 8;          // full width of the bed in metres
    float shoulder = 12;      // metres on each side of the bed
    CorridorShape shape = CorridorShape::Smooth;
    CorridorMode mode = CorridorMode::Flatten;
    float depth = 0;          // metres below (Carve) or above (Raise) the curve
    float side_slope = 1;     // metres of rise per metre out from the bed, at the bed's edge
    float step = 2;           // metres between centreline samples
    float start = 0;
    float end = 0;            // 0: to the end
    // per control point, linear in arc length between them; an empty list: the value above everywhere, a short one holds its last value
    schema::Buffer<float, kInlinePoints> widths;       // of the bed; both empty and 0: the SplineSweep's width, met where the banks reach the curve's height
    schema::Buffer<float, kInlinePoints> depths;
    schema::Buffer<float, kInlinePoints> shoulders;
    schema::Buffer<float, kInlinePoints> side_slopes;
    schema::Buffer<float, kInlinePoints> bowls;        // 0 a flat bed, 1 round from its deepest line up to the curve's height at the edges; empty: 0
    schema::Buffer<float, kInlinePoints> leans;        // where a bowl is deepest: -1 its left edge, 0 the middle, 1 its right edge; empty: 0
    schema::Buffer<float, kInlinePoints> drops;        // not 0: level from this point and level to the next, with a sudden drop halfway; empty: none
    float softness = 0;       // metres over which the bed's edge and the edge of the cut are rounded; terrain only
    float noise = 0;          // metres the edges wander to each side of the drawn line; terrain only
    float noise_scale = 6;    // metres from one bulge to the next
    // the ground layers laid over the bed, a strip beside it and the bank up to where the cut meets the ground; none: the ground's own
    schema::StringId bed_layer{}, shoulder_layer{}, bank_layer{};
    float shoulder_strip = 1;                              // metres beside the bed that take the shoulder's layer
    float bed_blend = 1, shoulder_blend = 1, bank_blend = 2;  // metres over which each layer goes over into the next one outwards
    schema::Buffer<schema::StringId, kInlinePoints> bed_layers, shoulder_layers, bank_layers;  // per control point, going over between them
    schema::Buffer<float, kInlinePoints> bed_blends, shoulder_blends, bank_blends;
    bool clear_plants = false;  // no vegetation cells in the bed and under its water
    schema::StringId world{};  // the world whose chunk terrain holds this corridor's ground (manual 36, "Corridor ground"); none: no terrain clamped
};

// Moves its entity along the curve of another entity each simulation step (D-109): writes the Transform, the distance and the direction.
struct SplineFollower {
    schema::EntityRef spline{};
    float speed = 1;          // metres per second
    double distance = 0;      // written by the system
    LoopMode loop = LoopMode::Clamp;
    bool orient = false;      // faces the tangent (-z forward, +y up), yaw and pitch from detmath
    bool forward = true;      // written by the system: PingPong's travel direction
};

struct JageHardwareStation {
    std::uint32_t order = 0;
    float travel_seconds = 3;
    float settle_seconds = 1;
    float hold_seconds = 4;
};

void link_spline_components() noexcept;

// ---- the curve -----------------------------------------------------------------------------------------------------------------

// A prepared curve: control points, the Hermite segments and a table of cumulative length per sample.
class Curve {
public:
    Curve() = default;
    [[nodiscard]] static Curve build(std::span<const Vec3d> points, bool closed, double tension = 0.5, std::uint32_t samples_per_segment = 32);
    [[nodiscard]] static Curve from(const Spline& spline);

    [[nodiscard]] double length() const noexcept { return length_; }
    [[nodiscard]] bool empty() const noexcept { return !(length_ > 0); }
    [[nodiscard]] bool closed() const noexcept { return closed_; }
    [[nodiscard]] double tension() const noexcept { return tension_; }
    [[nodiscard]] std::size_t segment_count() const noexcept { return segments_; }
    [[nodiscard]] std::span<const Vec3d> points() const noexcept JAGE_LIFETIMEBOUND { return points_; }
    [[nodiscard]] std::uint32_t samples_per_segment() const noexcept { return per_segment_; }
    // Arc length at the start of segment `s` (segment_count() is the whole length).
    [[nodiscard]] double distance_at_segment(std::size_t s) const noexcept;

    struct Sample { Vec3d position{}, tangent{}; };
    // The position and unit tangent at an arc length, clamped to [0, length]; a zero tangent where the curve stalls.
    [[nodiscard]] Sample evaluate(double distance) const noexcept;
    // The same by the table's continuous parameter (segment index plus local t).
    [[nodiscard]] Sample evaluate_u(double u) const noexcept;

private:
    std::vector<Vec3d> points_;
    std::vector<double> cum_, u_;
    bool closed_ = false;
    double tension_ = 0.5, length_ = 0;
    std::size_t segments_ = 0;
    std::uint32_t per_segment_ = 32;
};

// ---- rotation-minimising frames (Wang, Juettler, Zheng, Liu 2008) -------------------------------------------------------------

// An orthonormal frame carried along the curve: tangent is the direction of travel, normal the frame's up, binormal its right
// (tangent x normal). A profile's x runs along binormal, its y along normal.
struct Frame {
    double distance = 0;
    Vec3d position{}, tangent{}, normal{}, binormal{};
};

struct FrameOptions {
    Vec3d up{0, 1, 0};              // seeds the first frame's normal; a tangent parallel to it falls back to +x
    const Frame* seed = nullptr;    // continue a chain: the first frame is transported from this one
    bool close_seam = true;         // closed curves spanning the whole length: distribute the holonomy residual so the seam meets
};

// Frames at ascending arc lengths: double reflection from each frame to the next, zero twist, defined on straight runs.
[[nodiscard]] std::vector<Frame> build_frames(const Curve& curve, std::span<const double> distances, const FrameOptions& options = {});
// Frames every `step` metres from the start to the end (the end included), the seam closed on a closed curve.
[[nodiscard]] std::vector<Frame> build_frames(const Curve& curve, double step, const FrameOptions& options = {});
// 0, step, 2 step ... up to `to` (0: the end), with the end always the last distance.
[[nodiscard]] std::vector<double> ring_distances(const Curve& curve, double step, double from = 0, double to = 0);
// One double-reflection step: the normal at `b` carried from the frame at `a`.
[[nodiscard]] Vec3d transport_normal(Vec3d pos_a, Vec3d tan_a, Vec3d normal, Vec3d pos_b, Vec3d tan_b) noexcept;
// Signed twist in radians between consecutive frames against discrete parallel transport: about 0 for rotation-minimising frames,
// a spike near pi at every inflection for frames taken from the curvature.
[[nodiscard]] std::vector<double> frame_twists(std::span<const Frame> frames);
// The rotation of a frame (-z along the tangent, +y along the normal, +x along the binormal), and the yaw-only one that stays upright.
[[nodiscard]] Quat frame_quat(const Frame& frame) noexcept;
[[nodiscard]] Quat yaw_only_quat(Vec3d tangent) noexcept;
// Faces `tangent` (-z forward, +y up, no roll) from yaw and pitch.
[[nodiscard]] Quat tangent_quat(Vec3d tangent) noexcept;

// Frames at every arc length from one table: rings every `step` metres, the frame between them one transport from the ring below.
struct FrameTable {
    static constexpr std::size_t kBlock = 64;
    struct Box { Vec3d lo, hi; };
    double step = 1;
    std::vector<Frame> frames;
    std::vector<Box> boxes;  // of the positions of each kBlock frames in turn
};
[[nodiscard]] FrameTable build_frame_table(const Curve& curve);
[[nodiscard]] Frame frame_at(const Curve& curve, const FrameTable& table, double distance);
// The index of the ring nearest to a point, the first of several as near; 0 for an empty table. Reads only the blocks whose box can hold it.
[[nodiscard]] std::size_t nearest_ring(const FrameTable& table, Vec3d point) noexcept;

// ---- named validations ----------------------------------------------------------------------------------------------------------

struct Validation {
    std::string code;     // spline-empty, profile-degenerate, spacing-out-of-band ...
    std::string message;  // what is wrong and what to do
};

// ---- sweeps ---------------------------------------------------------------------------------------------------------------------

struct SweepParams {
    std::vector<Vec2> profile;   // empty: the flat 4 m ribbon
    bool closed = false;
    double step = 1;
    double u_scale = 1, v_scale = 1;
    double start = 0, end = 0;
    double crease_angle = 40;
    bool caps = false;
    std::vector<double> widths;  // per control point: the profile's x scaled to this width; empty: as authored
    std::vector<double> rolls;   // per control point: degrees the section turns about the tangent, right side up; empty: none
};
[[nodiscard]] SweepParams sweep_params(const SplineSweep& sweep);
// The x extent of the profile (the flat ribbon's for an empty one): what a width of the widths list is measured across.
[[nodiscard]] double profile_span(const SweepParams& params);
// The width at an arc length, linear in arc length between the control points (a closed curve wraps to the first); 0 without widths.
[[nodiscard]] double sweep_width_at(const Curve& curve, const SweepParams& params, double distance);
[[nodiscard]] double sweep_width_at(const Curve& curve, const SplineSweep& sweep, double distance);
// The roll in degrees at an arc length, linear in arc length between the control points like the widths; 0 without rolls.
[[nodiscard]] double sweep_roll_at(const Curve& curve, const SweepParams& params, double distance);
[[nodiscard]] double sweep_roll_at(const Curve& curve, const SplineSweep& sweep, double distance);
// A frame turned about its tangent by `degrees`, the right side (binormal) towards the up (normal).
[[nodiscard]] Frame rolled(const Frame& frame, double degrees) noexcept;
// The ring arc lengths of a sweep: every `step` metres over the window and, with widths, every control point inside it.
[[nodiscard]] std::vector<double> sweep_ring_distances(const Curve& curve, const SweepParams& params);
// The profile presets of the editor: road, river (a flat ribbon), pipe, rail. False for another name.
[[nodiscard]] bool profile_preset(std::string_view name, std::vector<Vec2>& points, bool& closed);

// A swept mesh in the curve's space: rings of `ring_stride` vertices, quads between consecutive rings. V is metres downstream over
// v_scale, U metres across the profile over u_scale.
struct SweepMesh {
    std::vector<Vec3> positions, normals, downstream;  // downstream: the unit tangent of the ring a vertex sits on
    std::vector<Vec4> tangents;                        // xyz along increasing U, w the handedness
    std::vector<Vec2> uvs;
    std::vector<std::uint32_t> indices;
    std::uint32_t ring_stride = 0, ring_count = 0;
    std::vector<double> ring_distances;
    std::vector<double> ring_widths;                   // the profile width of each ring; empty without widths
    std::vector<double> ring_rolls;                    // the roll of each ring in degrees; empty without rolls
    std::uint32_t body_vertices = 0;                   // the rings' vertices; cap vertices follow
    std::vector<Frame> frames;                         // one per ring
    [[nodiscard]] bool empty() const noexcept { return indices.empty(); }
    [[nodiscard]] std::uint64_t hash() const noexcept;
};
[[nodiscard]] std::vector<Validation> validate_sweep(const Curve& curve, const SweepParams& params);
[[nodiscard]] SweepMesh sweep_mesh(const Curve& curve, const SweepParams& params);
// The section along given frames, each with the width and the roll of its distance; no caps.
[[nodiscard]] SweepMesh sweep_rings(const Curve& curve, const SweepParams& params, std::span<const Frame> frames);

// Rebuilds only the rings in [from, to], seeded from the last untouched frame: bit for bit a full rebuild. When rings past the window would
// differ (a changed length or turned frames downstream) or the curve is closed, the whole mesh is rebuilt and full_rebuild says so.
struct SweepRebuild {
    SweepMesh mesh;
    std::uint32_t rings_rebuilt = 0;
    bool full_rebuild = false;
};
[[nodiscard]] SweepRebuild rebuild_sweep_range(const SweepMesh& previous, const Curve& curve, const SweepParams& params, double from, double to);
// The arc window an edit of control point `index` can change: its four segments, on `curve`.
[[nodiscard]] std::pair<double, double> point_window(const Curve& curve, std::size_t index);

// ---- arrays ---------------------------------------------------------------------------------------------------------------------

struct ArrayParams {
    ArrayPlacement placement = ArrayPlacement::Interval;
    double interval = 10;
    std::uint32_t count = 1;
    std::vector<double> positions;
    double start = 0, end = 0;
    Vec3d offset{};
    ArrayAlign align = ArrayAlign::Frame;
    CountAnchor anchor = CountAnchor::Between;
    double min_spacing = 0, max_spacing = 0;
    bool has_module = true;      // a mesh or a prefab is named
};
[[nodiscard]] ArrayParams array_params(const SplineArray& array);

struct Placement {
    std::uint32_t index = 0;
    double distance = 0;
    Vec3 position{};
    Quat rotation{};
    Frame frame;
};
// The arc lengths a placement mode picks, and the spacing Count solves to.
[[nodiscard]] std::vector<double> array_distances(const Curve& curve, const ArrayParams& params);
[[nodiscard]] double count_spacing(double span, std::uint32_t count, CountAnchor anchor) noexcept;
[[nodiscard]] std::vector<Placement> array_placements(const Curve& curve, const ArrayParams& params);
[[nodiscard]] std::vector<Validation> validate_array(const Curve& curve, const ArrayParams& params);

// ---- corridors ------------------------------------------------------------------------------------------------------------------

// A grid of heights: `width` x `depth` samples `spacing` metres apart, sample (0, 0) at (origin_x, origin_z), rows along +z.
// Unorm16: y = height_offset + value / 65535 * height_scale.
struct HeightGrid {
    enum class Format : std::uint8_t { Unorm16 = 0, Float32 = 1 } format = Format::Unorm16;
    std::uint32_t width = 0, depth = 0;
    double origin_x = 0, origin_z = 0, spacing = 1;
    double height_scale = 1, height_offset = 0;
    std::vector<std::uint16_t> u16;
    std::vector<float> f32;
    [[nodiscard]] std::size_t size() const noexcept { return std::size_t{width} * depth; }
    [[nodiscard]] double height(std::size_t index) const noexcept;
    void set_height(std::size_t index, double y) noexcept;
    friend bool operator==(const HeightGrid& a, const HeightGrid& b) noexcept { return a.format == b.format && a.width == b.width && a.depth == b.depth && a.u16 == b.u16 && a.f32 == b.f32; }
};
struct GridRect {
    std::int32_t x0 = 0, z0 = 0, x1 = -1, z1 = -1;  // inclusive sample range; empty when x1 < x0
    [[nodiscard]] bool empty() const noexcept { return x1 < x0 || z1 < z0; }
    void include(std::int32_t x, std::int32_t z) noexcept;
};
// The corridor across one place of its curve, in metres.
struct CorridorSection {
    double width = -1;       // of the bed; negative: a sample made by hand, which takes the corridor's own numbers
    double shoulder = 0;
    double depth = 0;        // the bed's deepest line above the curve, negative below
    double side_slope = 1;
    double bowl = 0, lean = 0;
};
struct CorridorSample {
    double distance = 0;
    Vec3d position{};
    CorridorSection section{};
    double point = 0;  // control points before it, and the part to the next
};
// A sudden drop (or rise) between two control points: the wall stands across the bed at `distance`. At most one per segment, ascending,
// and only where the bed or the curve differs by a millimetre or more across it and the corridor runs on both sides.
struct CorridorDrop {
    std::size_t point = 0;   // the control point before it
    double distance = 0;
    Vec3d position{};        // on the curve, at the height of the upper bed's curve
    double before = 0, after = 0;  // heights of the bed's deepest line on the two sides
    double surface_before = 0, surface_after = 0;  // of the curve, where a river's water stands
    double width = 0, width_after = 0;             // of the bed on the two sides
};
// A sample inside the band, as the painting sees it; metres.
struct CorridorPlace {
    std::size_t texel = 0;
    double over = 0;         // beyond the bed's edge, negative inside the bed
    double shoulder = 0, side_slope = 1;
    double before = 0, after = 0;  // heights of the ground
    double surface = 0;      // height of the curve
    double point = 0;        // as CorridorSample::point
    double share = 1;        // less than 1 at a mouth, where the receiving bed lies lower and stays
};
struct CorridorEdit {
    std::vector<HeightGrid> grids;   // the edited copies, in the order of the inputs
    std::vector<GridRect> dirty;     // per grid: the samples that may differ from the input, seam reconciliation included
    std::vector<std::vector<std::uint8_t>> covered;  // per grid: 1 for every sample inside the corridor's band
    std::uint64_t changed = 0;       // samples whose value differs from the input
};
// The centreline a corridor follows, with the section at each sample: frame positions every `step` metres over its window; a drop stands
// between two samples at one place. `sweep` gives the width where the corridor sets none.
[[nodiscard]] std::vector<CorridorSample> corridor_centreline(const Curve& curve, const SplineCorridor& corridor, const SplineSweep* sweep = nullptr);
// The section at a control point.
[[nodiscard]] CorridorSection corridor_section_at(const Curve& curve, const SplineCorridor& corridor, const SplineSweep* sweep, std::size_t point);
[[nodiscard]] std::vector<CorridorDrop> corridor_drops(const Curve& curve, const SplineCorridor& corridor, const SplineSweep* sweep = nullptr);
// Half the bed and the shoulder at their widest between two arc lengths: how far the corridor reaches from its curve there.
[[nodiscard]] double corridor_reach(const Curve& curve, const SplineCorridor& corridor, const SplineSweep* sweep, double from, double to);
// The per-point lists against a spline of `points` control points: counts and ranges.
[[nodiscard]] std::vector<Validation> validate_corridor_points(std::size_t points, const SplineCorridor& corridor, const SplineSweep* sweep);
[[nodiscard]] std::vector<Validation> validate_corridor(std::span<const CorridorSample> centreline, std::span<const HeightGrid> grids, const SplineCorridor& corridor);
// Clamps the ground along the centreline. Pure: it reads only `grids` and the parameters, so abutting grids visited in any order agree on
// their shared samples, and its output through the same call again is the same bytes.
[[nodiscard]] CorridorEdit apply_corridor(std::span<const HeightGrid> grids, std::span<const CorridorSample> centreline, const SplineCorridor& corridor, bool reconcile = true,
                                          double lower_from = 1e300 /* metres along: from there on a lower bed stays */, std::vector<CorridorPlace>* places = nullptr /* of all grids */);

// Makes abutting grids (same size, spacing and scale, one sample column or row shared) agree byte for byte on that edge: the grid earlier
// in the order wins. Grows `dirty` over what it corrected.
void reconcile_seams(std::span<HeightGrid> edited, std::vector<GridRect>& dirty);
// 16-bit PNG heightmaps through the assets image IO (grey in R, G and B).
[[nodiscard]] bool read_height_png(std::string_view path, HeightGrid& out, std::string& error);
[[nodiscard]] std::vector<std::uint8_t> encode_height_png(const HeightGrid& grid);
[[nodiscard]] bool write_height_png(std::string_view path, const HeightGrid& grid, std::string& error);

// ---- the follower ---------------------------------------------------------------------------------------------------------------

struct Advance {
    double distance = 0;
    bool forward = true;
    bool wrapped = false, arrived_start = false, arrived_end = false;
};
// Moves a distance by `delta` metres in the travel direction under a loop mode on a curve of `length` (closed curves always loop).
[[nodiscard]] Advance advance_follower(double distance, bool forward, double delta, LoopMode loop, double length, bool closed) noexcept;

// ---- worlds ---------------------------------------------------------------------------------------------------------------------

// The curve, frame table and mesh derivations of an entity, cached per world by a hash of the components they come from.
[[nodiscard]] std::uint64_t spline_hash(const Spline& spline) noexcept;
[[nodiscard]] std::uint64_t sweep_hash(const SplineSweep& sweep) noexcept;
[[nodiscard]] std::uint64_t array_hash(const SplineArray& array) noexcept;
[[nodiscard]] const Curve* curve_of(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity entity);
[[nodiscard]] const FrameTable* frames_of(ecs::World& world JAGE_LIFETIMEBOUND, ecs::Entity entity);
// The entity's swept mesh, kept per world: an edit that only moved control points rebuilds the rings of their windows
// (rebuild_sweep_range), anything else the whole mesh. The renderer, the river's water and the Static colliders share it.
[[nodiscard]] std::shared_ptr<const SweepMesh> sweep_of(ecs::World& world, ecs::Entity entity);
struct SweepBuilds { std::uint64_t full = 0, ranged = 0, rings = 0; };  // whole meshes, range rebuilds and the rings they rebuilt
[[nodiscard]] SweepBuilds sweep_builds(ecs::World& world);
// Brings the Static colliders of every SplineSweep up to its mesh now (the Simulation does it each step, before physics).
void update_colliders(ecs::World& world);
void release(ecs::World& world);
// Whether a world with this id still has its derivations (it has not been released): what a renderer asks before it keeps a world's meshes.
[[nodiscard]] bool world_alive(std::uint64_t world_id) noexcept;

// The validations of an entity's spline components: the sweep, array and corridor on it, a Static sweep without a Mesh collider, a follower
// without a target. A null component is absent.
struct EntityComponents {
    const Spline* spline = nullptr;
    const SplineSweep* sweep = nullptr;
    const SplineArray* array = nullptr;
    const SplineCorridor* corridor = nullptr;
    const SplineFollower* follower = nullptr;
    bool mesh_collider = false;     // the entity has a Collider whose shape is Mesh
    bool follower_target = false;   // the follower's entity ref names an entity with a Spline
};
[[nodiscard]] std::vector<Validation> validate_components(const EntityComponents& components);
[[nodiscard]] std::vector<Validation> validate_entity(ecs::World& world, ecs::Entity entity);

struct Stats {
    std::uint32_t splines = 0, sweeps = 0, arrays = 0, corridors = 0, followers = 0;
    std::uint64_t collider_builds = 0;
};
[[nodiscard]] Stats stats(ecs::World& world);

// ---- test scene and benchmark ---------------------------------------------------------------------------------------------------

// A reference S-curve of 60 m (the test scene's), a closed loop, and their pinned hashes.
[[nodiscard]] Curve reference_s_curve();
[[nodiscard]] Curve reference_loop();
[[nodiscard]] std::uint64_t frames_hash(std::span<const Frame> frames) noexcept;

struct BenchReport {
    double length = 0;
    std::uint32_t frames = 0, sweep_vertices = 0, sweep_triangles = 0, placements = 0, rings = 0, partial_rings = 0;
    bool rebuild_full = false;  // the edit of rebuild_us moved the rings past it, so that rebuild was a whole one
    double curve_us = 0, frames_us = 0, sweep_us = 0, rebuild_us = 0, partial_us = 0, array_us = 0, corridor_us = 0;
    std::uint64_t frames_hash = 0, sweep_hash = 0, corridor_hash = 0;
};
[[nodiscard]] BenchReport run_bench(std::uint32_t repeats);

}  // namespace jage::spline

JAGE_SCHEMA_TRAITS_NAMED(jage::spline::Spline, "Spline");
JAGE_SCHEMA_TRAITS_NAMED(jage::spline::SplineSweep, "SplineSweep");
JAGE_SCHEMA_TRAITS_NAMED(jage::spline::SplineArray, "SplineArray");
JAGE_SCHEMA_TRAITS_NAMED(jage::spline::SplineCorridor, "SplineCorridor");
JAGE_SCHEMA_TRAITS_NAMED(jage::spline::JageHardwareStation, "JageHardwareStation");
JAGE_SCHEMA_TRAITS_NAMED(jage::spline::SplineFollower, "SplineFollower");

JAGE_FP_STRICT_END
