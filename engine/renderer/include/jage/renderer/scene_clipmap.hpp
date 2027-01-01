#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/math.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"

// The scene clipmap (manual 15, "Scene clipmap"): integer voxels of the static scene around the camera, a distance field, sky visibility, direct and bounce light per cell.
namespace jage::renderer {

class Renderer;
struct RenderSettings;
struct ExtractedInstance;
struct ExtractedLight;
struct ExtractedCamera;
struct MeshGeometry;
struct GpuMaterial;
class TextureStore;

// The tier of the clipmap: off draws the unshadowed ambient of the environment as before.
enum class SceneClipmapTier : std::uint8_t { Off = 0, Low = 1, Medium = 2, High = 3 };
[[nodiscard]] bool parse_scene_clipmap_tier(std::string_view name, SceneClipmapTier& out) noexcept;
[[nodiscard]] std::string_view scene_clipmap_tier_name(SceneClipmapTier tier) noexcept;

// Whether the clipmap's cells carry light (manual 15, "Scene clipmap", the cell light field): off runs no light pass and makes no light texture.
enum class GiBounce : std::uint8_t { Off = 0, Pixel = 1, Vertex = 2 };
[[nodiscard]] bool parse_gi_bounce(std::string_view name, GiBounce& out) noexcept;
[[nodiscard]] std::string_view gi_bounce_name(GiBounce bounce) noexcept;

inline constexpr std::uint32_t kClipmapMaxLevels = 4;
inline constexpr std::uint32_t kClipmapBrick = 16;        // voxels per brick side: the unit of voxelisation, upload and scrolling
inline constexpr std::uint32_t kClipmapCell = 2;          // voxels per cell side: the unit of visibility and light
inline constexpr std::uint32_t kClipmapCellsPerBrick = kClipmapBrick / kClipmapCell;
inline constexpr std::uint32_t kClipmapDistanceReach = 4; // the distance field's search radius in voxels; 5 means "nothing within 4"
inline constexpr std::uint32_t kClipmapMaxRays = 64;
inline constexpr std::uint32_t kClipmapMaxBoxes = 64;
inline constexpr std::uint32_t kClipmapMaxLights = 64;    // the light list's size in the high tier
inline constexpr std::uint32_t kClipmapDirectLanes = 16;  // csDirect's lanes: the sun and at most 15 local lights a cell
inline constexpr std::uint32_t kClipmapProbeRays = 4096;   // rays one call of SceneClipmap::trace_rays takes at most
inline constexpr std::uint32_t kClipmapLightWalks = 16;   // full walks of the active bricks a change owes: a room of albedo 0.8 is then within 3 percent
inline constexpr std::uint32_t kClipmapRayScale = 1024;   // a ray's integer direction: its major component is +-1024
inline constexpr double kClipmapVoxel0 = 0.125;           // metres per voxel of level 0 in every tier
inline constexpr std::uint32_t kClipmapTraceBoxCells = 64;  // what a queued box counts for in cells_per_frame at least: the passes take one box after another

// What a tier builds (manual 15, "Scene clipmap", tier table).
struct SceneClipmapTierParams {
    std::uint32_t voxels = 0;        // voxels per level side (N); cells are N / 2
    std::uint32_t levels = 0;        // each level's voxel is twice the one before
    std::uint32_t rays = 0;          // sky visibility rays per cell (a multiple of 32)
    std::uint32_t refresh_frames = 0;  // frames over which a settled level is traced again once something moved
    std::uint32_t boxes = 0;         // dynamic objects injected per frame
    std::uint32_t bricks_per_frame = 0;  // bricks uploaded per frame at most
    std::uint32_t cells_per_frame = 0;   // cells traced per frame at most (scrolled and changed regions, dynamic objects, refresh)
    std::uint32_t rounds = 0;            // ray sets a cell that sees little sky traces at most (1, 2, 4 or 8)
    std::uint32_t distance_per_frame = 0;  // voxels whose distance is derived per frame at most
    std::uint32_t reach_per_frame = 0;     // cells whose reach is derived per frame at most
    std::uint32_t light_bricks = 0;        // bricks the light walk lights per frame
    std::uint32_t light_list = 0;          // local lights the clipmap keeps
    std::uint32_t cell_lights = 0;         // local lights a cell takes of them
    std::uint32_t refine_walks = 0;        // background walks after a change that add a ray set each to the cells' bounce
};
[[nodiscard]] SceneClipmapTierParams scene_clipmap_tier_params(SceneClipmapTier tier) noexcept;
// The GPU bytes of a tier's textures (all levels); `light` counts the direct light and the two bounce pairs, which gi.bounce off does not make.
[[nodiscard]] std::uint64_t scene_clipmap_gpu_bytes(SceneClipmapTier tier, bool light = true) noexcept;
// Fixed per-tier engine-owned budget adder when dynamic GI activates the scene clipmap (manual 26, "Memory budget").
[[nodiscard]] std::uint64_t scene_clipmap_budget_bytes(SceneClipmapTier tier) noexcept;
[[nodiscard]] double scene_clipmap_voxel_size(std::uint32_t level) noexcept;

// An integer coordinate of a level's voxels, bricks or cells.
struct ClipmapInt3 {
    std::int32_t x = 0, y = 0, z = 0;
    [[nodiscard]] bool operator==(const ClipmapInt3&) const noexcept = default;
    [[nodiscard]] bool operator<(const ClipmapInt3& o) const noexcept { return z != o.z ? z < o.z : y != o.y ? y < o.y : x < o.x; }
};
// floor(a / b) for b > 0
[[nodiscard]] constexpr std::int32_t clipmap_floor_div(std::int32_t a, std::int32_t b) noexcept { return a >= 0 ? a / b : -((-a + b - 1) / b); }

// A brick's voxels: occupancy rows (16 bits per row of x, row index y + 16 z) and per cell the averaged surface.
struct ClipmapCellAttr {
    std::uint32_t albedo = 0;    // rgb8 linear albedo, a8 the share of the cell's voxels that are solid, odd: the cell takes the lying snow (manual 38)
    std::uint32_t normal = 0;    // octahedral normal, two snorm16
    std::uint32_t emission = 0;  // rgb as 9-bit mantissas over a shared 5-bit exponent (RGB9E5)
    std::uint32_t flags = 0;     // bit 0: the cell holds a surface; bit 1: its emission has a side, bits 2 to 25 the side (octahedral, 12 + 12 bits); bits 26 to 31 the axes its faces look along (+x -x +y -y +z -z), none: from every side
    [[nodiscard]] bool operator==(const ClipmapCellAttr&) const noexcept = default;
};
struct ClipmapBrick {
    bool empty = true;
    std::array<std::uint32_t, kClipmapBrick * kClipmapBrick> rows{};
    std::vector<ClipmapCellAttr> cells;  // kClipmapCellsPerBrick^3 when not empty, x fastest
    [[nodiscard]] bool solid(std::uint32_t x, std::uint32_t y, std::uint32_t z) const noexcept { return ((rows[y + z * kClipmapBrick] >> x) & 1u) != 0u; }
};

struct ClipmapCellSum {
    std::uint64_t r = 0, g = 0, b = 0, n = 0, er = 0, eg = 0, eb = 0, exposed = 0, bare = 0;  // bare: hits on surfaces that refuse the lying snow
    std::int64_t nx = 0, ny = 0, nz = 0;
    std::uint32_t faces = 0;  // the axes the faces look along, as in ClipmapCellAttr::flags without its shift
    std::int64_t sx = 0, sy = 0, sz = 0, sw = 0;  // the emission's side: luma times normal over the exposed hits, and luma times 1024
};

struct ClipmapBox {
    double lo[3]{}, hi[3]{};
};

class ClipmapProvider : public std::enable_shared_from_this<ClipmapProvider> {
public:
    virtual ~ClipmapProvider() = default;
    virtual void bounds(double lo[3], double hi[3]) const noexcept = 0;
    virtual void voxelise(std::uint32_t level, const ClipmapInt3& brick, ClipmapBrick& rows, std::span<ClipmapCellSum> sums) const = 0;
    virtual void take_changes(std::vector<ClipmapBox>& out) = 0;
    [[nodiscard]] virtual std::uint64_t cpu_bytes() const noexcept { return 0; }
    // A clipmap reads the provider from now on, or no longer: called once each per clipmap, before its first and after its last job.
    virtual void observed(bool on) { (void)on; }
};

// One static instance as the voxeliser reads it: its absolute world matrix, its mesh's positions and indices, its surface.
struct ClipmapSource {
    Mat4 world;
    std::shared_ptr<const MeshGeometry> geometry;
    std::array<std::uint8_t, 3> albedo{};  // linear, 0..255
    std::array<float, 3> emission{};       // linear radiance the surface emits
    bool double_sided = false;             // its faces look to both sides
    bool bare = false;                     // its material refuses the lying snow
    double lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0};  // absolute world bounds
};
// Voxelises the sources into one brick of `level` at brick coordinate `brick` (voxel origin brick * 16): a voxel is solid when a triangle
// meets its closed box, tested in integers on positions snapped to 1/16 voxel. Same bytes on every machine and for any source order.
void clipmap_voxelise_brick(std::uint32_t level, const ClipmapInt3& brick, std::span<const ClipmapSource* const> sources, ClipmapBrick& out, std::span<const std::shared_ptr<const ClipmapProvider>> providers = {});
// The triangle-box test alone in the voxeliser's units (a voxel is [0, 16]^3 at the origin): tests and the CLI.
[[nodiscard]] bool clipmap_triangle_meets_voxel(const std::int64_t (&tri)[3][3], const std::int64_t (&voxel)[3]) noexcept;
[[nodiscard]] std::uint32_t clipmap_pack_rgb9e5(float r, float g, float b) noexcept;
// The side a cell's emission leaves from, out of its flags word; false when the emission has no side (it leaves every way).
[[nodiscard]] bool clipmap_emission_side(std::uint32_t flags, std::array<float, 3>& out) noexcept;
// The alpha of `clipmap-direct`: bit 0 the sun reaches the cell, bits 1 to 10 the local lights' mean direction (octahedral 5 + 5).
[[nodiscard]] std::uint32_t clipmap_pack_direct_code(bool sun, const std::array<float, 3>& direction) noexcept;
[[nodiscard]] bool clipmap_unpack_direct_code(std::uint32_t code, std::array<float, 3>& direction) noexcept;  // returns the sun bit
// A level's light box (cells: lo xyz, hi xyz) while a brick is unlit: `last` inside `window`, grown by every slab of bricks beside it that `lit` holds throughout.
[[nodiscard]] std::array<std::int32_t, 6> clipmap_light_box(const std::array<std::int32_t, 6>& last, const std::array<std::int32_t, 6>& window, const std::function<bool(const ClipmapInt3&)>& lit);
// The sky's radiance along a direction from the ambient probe's irradiance over pi: the bands scaled by 1, 3/2 and 4 in the probe's packed form.
[[nodiscard]] std::array<float, 28> clipmap_sky_radiance_sh(std::span<const float, 28> irradiance) noexcept;
// One local light of the clipmap's list, as the renderer's light record holds it.
struct ClipmapLight {
    std::uint64_t entity = 0;
    std::array<double, 3> position{};      // absolute world
    float range = 0;
    std::array<float, 3> colour{};         // colour times light_shader_intensity
    std::array<float, 3> axis{0, -1, 0};   // a spot's direction
    float cos_outer = -2, cos_inner = -1;  // a point light keeps -2
    float weight = 0;                      // intensity times range: the list's order
};
// The list's order and cut: heaviest first, then the entity id; at most `limit` lights.
void clipmap_sort_lights(std::vector<ClipmapLight>& lights, std::uint32_t limit);
// What a material puts into the cells: base_color times its base map's mean, and emission colour times strength times its emission
// map's mean (manual 15, "Scene clipmap", material colours); a map without a mean counts white.
struct ClipmapColour {
    std::array<std::uint8_t, 3> albedo{};  // linear, 0..255
    std::array<float, 3> emission{};
    std::uint32_t base_map = 0, emission_map = 0;  // the bindless indices whose means it took
};
[[nodiscard]] ClipmapColour clipmap_material_colour(const GpuMaterial& material, const TextureStore& textures) noexcept;
// A map the clipmap's static sources read, with its mean and how many materials and meshes share it (`jage clipmap measure`).
struct ClipmapMap {
    std::uint32_t texture = 0;
    std::string key;
    std::array<float, 4> mean{};
    bool has_mean = false;
    std::uint32_t materials = 0, meshes = 0;
};

// The fixed ray set of a ray count: integer directions (major component +-1024) on a spherical Fibonacci lattice in deterministic maths,
// and each ray's L1 weights (Y00, Y1-1, Y10, Y11 times 4 pi / rays) the visibility mask projects with.
struct ClipmapRays {
    std::uint32_t count = 0;
    std::array<std::array<std::int32_t, 4>, kClipmapMaxRays> dirs{};  // a set of at most half has a second one behind it, which the bounce's mean takes in turn
    std::array<std::array<float, 4>, kClipmapMaxRays> weights{};
};
[[nodiscard]] ClipmapRays clipmap_rays(std::uint32_t count) noexcept;
// Each cell traces the ray set under one of the cube's 48 symmetries, picked by a hash of its absolute cell coordinate (as the trace
// shader does): directions stay integer and neighbouring cells sample apart. Ray r of a cell's mask is the symmetric image of ray r.
[[nodiscard]] std::uint32_t clipmap_cell_symmetry(const ClipmapInt3& cell) noexcept;
[[nodiscard]] std::array<std::int32_t, 3> clipmap_apply_symmetry(const std::array<std::int32_t, 3>& v, std::uint32_t symmetry) noexcept;

// Once about as many triangles meet the bricks submitted in a frame, the next brick waits for the next frame.
inline constexpr std::uint64_t kClipmapTrianglesPerFrame = 200'000;
// What the clipmap did this frame and holds (RenderStats::clipmap, the profiler counters, `jage clipmap`).
struct SceneClipmapStats {
    SceneClipmapTier tier = SceneClipmapTier::Off;  // the tier in force after the capability gate
    std::string reason;                             // why a tier asked for is off
    std::uint32_t levels = 0;
    std::uint32_t sources = 0, dynamic_sources = 0, boxes = 0;  // static instances voxelised, instances that moved, boxes injected this frame
    std::uint32_t bricks_voxelised = 0, bricks_uploaded = 0, bricks_pending = 0, bricks_cached = 0;
    std::uint64_t triangles = 0;  // about as many met the bricks submitted this frame, kClipmapTrianglesPerFrame and the last brick's at most
    std::uint32_t cells_traced = 0, cells_reached = 0, voxels_distanced = 0, dispatches = 0, recentred = 0;  // work recorded this frame
    std::uint32_t boost = 1;  // the budgets' factor this frame: 4 while the coarsest level is unbuilt, 8 in catch-up
    std::uint32_t light_bricks = 0, light_lights = 0, light_active = 0, light_walks_owed = 0;  // bricks lit this frame, lights in the list, active bricks of the walk, full walks owed
    std::uint32_t light_first = 0;  // of the bricks lit this frame, those no walk had lit since they entered their window
    std::uint32_t light_events = 0, light_event_bricks = 0, light_moving_bricks = 0;  // sets that owe rounds and their bricks, the moving set's apart; its bricks
    std::uint32_t light_marked = 0, light_rounds = 0;    // bricks of the event sets marked this frame; the most rounds a set of the event queue owes
    std::uint32_t light_marked_moving = 0, light_marked_scrolled = 0, light_entered = 0;  // bricks marked for moved boxes and for entered bricks; bricks that entered
    std::array<std::uint32_t, 3> light_shares{};         // the walk's bricks this frame: moving boxes, events, background
    std::array<std::array<double, 4>, 4> event_bounds{}; // spheres (world centre, radius) around the sets that owe rounds, nearest first
    std::uint32_t event_bound_count = 0;
    std::uint32_t probe_rays = 0;   // rays the pass clipmap-probe traced this frame
    std::uint32_t pending_tasks = 0, refresh_rows = 0, windows_moving = 0;  // trace regions queued, refresh rows owed, levels short of the camera's window
    std::uint32_t box_waves = 0;  // completed moving-box trace waves across the built levels
    std::array<std::uint32_t, kClipmapMaxLevels> refresh_turns{};  // full refresh walks completed per level
    std::array<bool, kClipmapMaxLevels> built{};  // the entire window has finished its initial trace
    std::array<bool, kClipmapMaxLevels> open_waits{};  // cells in the open may lack their first trace: a ray that ends in one takes the next level's light
    bool settled = false;           // nothing pending, no refresh or light walk owed, every window where the camera wants it, lit throughout and in the picture in full
    bool fades = false;             // a level that turned valid is on its way into the picture
    bool comes = false;             // the first level is not in the picture in full, or a level fades: a picture to keep waits
    std::int64_t cpu_ns = 0;        // observe plus record on the render thread
    std::uint64_t gpu_bytes = 0, cpu_bytes = 0, upload_bytes = 0;
    std::array<std::array<std::int32_t, 6>, kClipmapMaxLevels> valid{};  // per level the cell box the lookup uses (lo xyz, hi xyz, window-relative)
    std::array<std::array<std::int32_t, 6>, kClipmapMaxLevels> lit{};    // per level the cell box whose light this frame's readers take; empty with gi.bounce off
};

// The clipmap's state for the lookup in the camera block (ClipmapLookup of scene_clipmap_lookup.slang).
struct ClipmapLookupBlock {
    std::uint32_t header[4] = {0, 0, 0, 0};  // bindless sky, reach and bounce textures (0: off), then clipmap_header_word | kClipmapLoading | kClipmapNoGiHemisphere
    float level[kClipmapMaxLevels][4][4] = {};
};
// The coarsest level's first part: a box of cells round the camera that is in the picture from the frame of a start or a cut until the level is built.
struct ClipmapFirstPart {
    std::array<std::uint32_t, 3> at{};  // its low corner in pairs of the window's cells
    std::uint32_t steps = 0;            // of kClipmapFadeFrames it has come in, 0 none
    std::uint32_t stretch = 0;          // 1 along X, 2 along Z, 0 a cube
};
// Its cells a side: the bricks made for it less the reach of the distance field, or what the lookup shows of a small window.
[[nodiscard]] constexpr std::int32_t clipmap_first_part_cells(std::int32_t cells) noexcept { return cells < 36 ? cells - 8 : 28; }
// header[3]: levels, stretch from bit 3, window cells in fours from 5, the first part's corner in 5 bits an axis from 10 and its steps in 5 from 25
[[nodiscard]] constexpr std::uint32_t clipmap_header_word(std::uint32_t levels, std::uint32_t cells, const ClipmapFirstPart& part) noexcept {
    return levels | (part.stretch << 3) | (cells << 3) | (part.at[0] << 10) | (part.at[1] << 15) | (part.at[2] << 20) | (part.steps << 25);
}
// Frames over which a level that turned valid comes into the picture.
inline constexpr std::uint32_t kClipmapFadeFrames = 24;
// The new light's share at `t` (0 to 1) of a fade, slow at both ends: near black the eye sees a small share of light as a large step.
[[nodiscard]] constexpr float light_fade_share(float t) noexcept { return t * t * (3 - 2 * t); }
// header[3]: the coarsest level is not in the picture in full; past the levels the shaders weigh the sky by the normal's hemisphere
inline constexpr std::uint32_t kClipmapLoading = 1u << 30;
// header[3]: no dynamic GI, so the shaders weigh the sky by the normal's hemisphere (manual 15, "Without dynamic GI")
inline constexpr std::uint32_t kClipmapNoGiHemisphere = 1u << 31;
static_assert(sizeof(ClipmapLookupBlock) == 272, "ClipmapLookupBlock mirrors ClipmapLookup");

// One cell region dispatched to csTrace in the last frame (absolute cell coordinates [lo, hi) on `level`).
struct ClipmapTraceBox {
    std::uint32_t level = 0;
    ClipmapInt3 lo, hi;
    bool refresh = false;
    bool part = false;  // of a first part, whose cells the budget does not cut
};
// What the light passes did in the last frame (absolute brick coordinates on `level`): the bricks whose cells gathered, then those whose means were filtered.
struct ClipmapLightWork {
    struct Brick {
        std::uint32_t level = 0;
        ClipmapInt3 at;
        bool part = false;  // of a first part: its cells that were not traced hold no light afterwards
        std::uint8_t turn = 0, sets = 0;  // the ray set its cells gathered and the sets their mean then holds, 1 when it replaced the mean
        bool steady = false;              // cells with direct light kept their mean all the same, from the set `steady_turn`
        std::uint8_t steady_turn = 0;
    };
    // A brick whose bounce was scaled to what is left of its light: the sun's and the sky's factor, and the lamps of `gone` from `first` on where `lamps` is set.
    struct Fade {
        Brick brick;
        float sun = 1, sky = 1;
        bool lamps = false;
        std::uint32_t first = 0;
    };
    std::vector<Brick> gathered, filtered;
    std::vector<Fade> faded;
    std::vector<ClipmapLight> gone;  // the light each lamp that went out took with it
};

// A ray of SceneClipmap::trace_rays: its origin in the world and its direction (any length but zero).
struct ClipmapRay {
    std::array<double, 3> origin{};
    std::array<float, 3> direction{0, 0, 1};
};
// What a ray met: the sky past the clipmap, a static surface, a dynamic box, or no march: an origin outside every level or in a solid voxel.
enum class ClipmapRayOutcome : std::uint8_t { Sky, Hit, Box, Outside, Solid };
[[nodiscard]] std::string_view clipmap_ray_outcome_name(ClipmapRayOutcome outcome) noexcept;
struct ClipmapRayResult {
    std::array<float, 3> radiance{};                     // radiance of a surface, box or sky, else 0
    float distance = -1;                                 // metres to the hit or the box; negative for Sky and Outside
    ClipmapRayOutcome outcome = ClipmapRayOutcome::Outside;
    std::uint32_t level = 0;                             // the level of the hit; for the other outcomes the level the ray started in
};

class SceneClipmap {
public:
    explicit SceneClipmap(rhi::Device& device);
    ~SceneClipmap();
    SceneClipmap(const SceneClipmap&) = delete;
    SceneClipmap& operator=(const SceneClipmap&) = delete;
    // Once per frame on the render thread before the instances move to the render origin: the static set, the windows, the jobs.
    void observe(Renderer& renderer, std::span<const ExtractedInstance> instances, std::span<const ExtractedLight> lights, std::uint64_t sun_entity, const Mat4& camera_world, std::span<const ExtractedCamera> cameras, const RenderSettings& settings, bool draws_wait = false);
    // Once per frame: the GPU passes; `reads` gets what the forward pass reads of them.
    void record(Renderer& renderer, rendergraph::Graph& graph, std::vector<rendergraph::ResourceUse>& reads);
    // The cells hold the light of the sun, the lamps and their bounce.
    [[nodiscard]] bool has_light_field() const noexcept;
    // The coarsest level is not in the picture in full: the first frames, a jump past its window, a change of the tier.
    [[nodiscard]] bool loading() const noexcept;
    // The lookup shows the coarsest level's first part, and only this frame's record makes its cells: what draws before it reads another place's.
    [[nodiscard]] bool first_part_comes() const noexcept;
    // Every level holds sky and bounce around the camera: a few frames after a start or a cut.
    [[nodiscard]] bool answers() const noexcept;
    // The camera stands past every level's window, as after a cut nobody told of: this frame's record makes all of them anew.
    [[nodiscard]] bool starts_over() const noexcept;
    // What a pass marching rays through the levels binds (scene_clipmap_ray.slang); `reads` gets its textures. Once record ran.
    struct TraceInput {
        rendergraph::BufferId frame;
        rhi::BufferHandle boxes;
        rendergraph::TextureId sdf, attr;
        std::array<double, 3> anchor{};
    };
    [[nodiscard]] TraceInput trace_input(Renderer& renderer, rendergraph::Graph& graph, std::vector<rendergraph::ResourceUse>& reads);
    // What the same pass binds where no levels run: its kernel declares the parameters and never reads them. The caller owns the two textures.
    struct BlankCells { std::array<rhi::TextureHandle, 2> textures; std::array<rhi::ResourceState, 2> states{rhi::ResourceState::Undefined, rhi::ResourceState::Undefined}; };
    [[nodiscard]] static bool make_blank(rhi::Device& device, BlankCells& cells);
    [[nodiscard]] static TraceInput blank_input(Renderer& renderer, rendergraph::Graph& graph, BlankCells& cells, std::vector<rendergraph::ResourceUse>& reads);
    // Debug view 17 over `color`; `frame` is the near-plane frame (top left, across, down, far axis), then 1 / near, 1 / far, orthographic, far.
    void record_view(Renderer& renderer, rendergraph::Graph& graph, rendergraph::TextureId color, rendergraph::TextureId depth, rendergraph::TextureId normals,
                     std::span<const float, 20> frame, float pre_exposure, std::uint32_t width, std::uint32_t height);
    // Fills the camera lookup and returns the direction texture, zero when off.
    std::uint32_t lookup(const schema::Vec3& render_origin, ClipmapLookupBlock& out, bool bounce = true) const noexcept;
    [[nodiscard]] const SceneClipmapStats& stats() const noexcept JAGE_LIFETIMEBOUND { return stats_; }
    [[nodiscard]] SceneClipmapTier tier() const noexcept { return tier_; }
    // Forgets every brick and window (a world swap, a tier change); the next frames rebuild.
    void reset();
    // Owed work (traces, the refresh walk) at eight times the tier's rate, for tools that wait for a settled clipmap.
    void set_catch_up(bool on) noexcept;
    // The levels' windows in level voxels (window-relative cells are (world voxel - origin) / 2).
    [[nodiscard]] ClipmapInt3 window_origin(std::uint32_t level) const noexcept;
    // The absolute cell regions dispatched to csTrace in the last frame.
    [[nodiscard]] std::span<const ClipmapTraceBox> last_traces() const noexcept JAGE_LIFETIMEBOUND;
    // The absolute cell regions whose traced sky the last frame cleared before its traces, as another place's.
    [[nodiscard]] std::vector<ClipmapTraceBox> last_forgets() const;
    [[nodiscard]] ClipmapLightWork last_light() const;
    // GPU readback after the frames in flight finished (tests, `jage clipmap`): one level's occupancy rows, distance texels, reach texels,
    // visibility masks, sky and light texels, in texture order (toroidal); the light vectors are empty with gi.bounce off.
    struct Readback {
        std::uint32_t level = 0, voxels = 0, cells = 0, rays = 0;
        ClipmapInt3 origin;
        std::vector<std::uint32_t> occupancy, distance, reach, masks;
        std::vector<std::uint16_t> sky, direct;  // RGBA16F bits; direct: the local lights' irradiance and the code of clipmap_pack_direct_code
        std::vector<std::uint16_t> bounce;         // RGBA16F bits of the published bounce mean
        std::vector<std::uint8_t> bounce_dir;      // RGBA8 of the published bounce direction (dir * 0.5 + 0.5, a 255: the cell holds light)
        std::vector<std::uint32_t> surface;        // ClipmapCellAttr's four words a cell
    };
    [[nodiscard]] bool read_level(std::uint32_t level, Readback& out, std::string& error, bool surface = false);  // surface: the cells' attributes too
    // The maps the static sources' materials read, by bindless index.
    [[nodiscard]] std::vector<ClipmapMap> maps(Renderer& renderer) const;
    // A digest of every level's occupancy, distance, reach, masks and sky L1 in window order (same scene, same camera: same digest).
    [[nodiscard]] bool digest(std::uint64_t& out, std::string& error);
    // A digest of every level's direct light and published bounce pair in window order: equal between two runs of the same frames only.
    [[nodiscard]] bool light_digest(std::uint64_t& out, std::string& error);
    // The next frame owes the light walk its full walks again, as a change of the sun does (`jage clipmap cost`).
    void owe_light_walks() noexcept;
    // The light changed inside a world box (its least corner, then its greatest): its cells are lit first and their new light replaces the old. Renderer::refresh_lighting.
    void refresh_lighting(const std::array<double, 6>& box);
    // Queues rays (1 to kClipmapProbeRays; they replace queued rays and unread results) for the next frame that records the clipmap, after its light passes.
    [[nodiscard]] bool trace_rays(std::span<const ClipmapRay> rays, std::string& error);
    // The results of the rays the last such frame traced, in the rays' order, after the frames in flight finished; read once.
    [[nodiscard]] bool ray_results(std::vector<ClipmapRayResult>& out, std::string& error);

private:
    friend class Renderer;
    [[nodiscard]] bool busy() const;
    void release_windows();
    struct Impl;
    std::unique_ptr<Impl> impl_;
    SceneClipmapStats stats_;
    SceneClipmapTier tier_ = SceneClipmapTier::Off;
};

// Renders frames with the clipmap catching up until nothing is pending (at most `limit`); false when it did not settle.
[[nodiscard]] bool settle_clipmap(Renderer& renderer, ecs::World& world, const RenderSettings& settings, std::uint32_t limit, std::uint32_t& frames, std::string& error);
// A still or a probe's moment starts here: the clipmap settles (at most 900 frames), then Renderer::reset_history.
[[nodiscard]] bool start_still(Renderer& renderer, ecs::World& world, const RenderSettings& settings, std::string& error);

}  // namespace jage::renderer
