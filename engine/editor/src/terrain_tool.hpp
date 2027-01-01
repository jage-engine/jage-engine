#pragma once
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jage/editor/gizmo.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/terrain/copy.hpp"
#include "jage/terrain/live_quads.hpp"
#include "jage/terrain/live_stroke.hpp"

// The terrain tool (manual 14, "Terrain tool"): the brush, its cursor on the physics ground, a drag held in memory and shown live.
namespace jage::editor {

class SceneView;
struct StreamedWorld;
class CorridorLive;
struct CorridorStep;
struct CorridorLiveStats;
enum class CopyObjects : std::uint8_t;

inline constexpr std::array<std::string_view, 10> kTerrainBrushNames{"raise", "lower", "smooth", "flatten", "ramp", "noise", "stamp", "restore", "paint", "hole"};  // by terrain::Brush
inline constexpr std::array<std::string_view, 3> kTerrainFalloffNames{"constant", "linear", "smooth"};
inline constexpr std::array<std::string_view, 4> kTerrainCopyBlendNames{"replace", "add", "min", "max"};  // by terrain::StampBlend
inline constexpr std::array<std::string_view, 3> kTerrainCopyObjectNames{"none", "copy", "move"};          // by CopyObjects
inline constexpr double kTerrainDabsPerSecond = 30;

// The brushes a drag paints with; the others run as commands.
[[nodiscard]] constexpr bool terrain_drag_brush(terrain::Brush b) noexcept { return b <= terrain::Brush::Hole && b != terrain::Brush::Stamp; }
[[nodiscard]] constexpr bool terrain_quad_brush(terrain::Brush b) noexcept { return b == terrain::Brush::Paint || b == terrain::Brush::Hole; }

struct TerrainPoint { float x = 0, y = 0, z = 0; std::uint32_t chunk = physics::kNoChunk; };

// A ring of an outline: its corners in global samples, and the line over the ground the view draws.
struct TerrainRing {
    std::vector<std::array<double, 2>> points;
    std::vector<TerrainPoint> drape;
};
// The outline a region brush fills (manual 14, "Regions"): a closed ring, then its holes, and the ring being drawn.
struct TerrainOutline {
    bool drawing = false;                                      // the tool's left button draws it instead of painting
    bool pressed = false, lasso = false;                       // the button is down, and has drawn since
    std::vector<TerrainRing> rings;
    TerrainRing open;
    float falloff_in = 4, falloff_out = 0;                     // metres
    terrain::FlattenMode mode = terrain::FlattenMode::Both;
    bool plane = false;                                        // flatten onto the plane through the outline's ground
    std::uint32_t passes = 16;                                 // of the smooth brush
    std::string issue;                                         // why the outline is refused, empty while it is fine
    int issue_ring = -1, issue_edge = -1;                      // by `rings`
    [[nodiscard]] bool empty() const noexcept { return rings.empty() && open.points.empty(); }
};

// A copy of the outlined ground on its way to its place (manual 14, "Copying an area"): the pose the gizmo drags and what goes along.
struct TerrainCopyMode {
    TerrainCopyMode() { spec.falloff = 12; }
    bool active = false;
    terrain::CopySpec spec;                                    // its polygon stays empty: the outline is the source
    CopyObjects objects{};
    std::vector<TerrainRing> preview;                          // the outline at the target
    std::string issue;                                         // why it cannot be laid down there
    GizmoHandle hot = GizmoHandle::None, handle = GizmoHandle::None;  // under the pointer, and the one a drag holds
    GizmoFrame frame;                                          // of the drag, and the pose and pointer it began at
    terrain::CopySpec from;
    float x0 = 0, y0 = 0;
};

// The brush of a session: what terrain.brush sets and a drag paints with.
struct TerrainBrush final : CommandState {
    terrain::Brush brush = terrain::Brush::Raise;
    terrain::Falloff falloff = terrain::Falloff::Smooth;
    float radius = 16;                                         // metres
    std::array<float, 10> strength{10, 10, 0.5f, 0.5f, 1, 5, 1, 1, 1, 1};  // raise, lower and noise metres a second, the others a share in [0, 1]
    float height = 0;                                          // flatten's target in metres
    bool height_from_ground = true;                            // flatten takes the ground's height where the drag starts
    std::uint32_t seed = 0;
    float noise_scale = 20;                                    // metres between the noise's hills
    std::uint32_t noise_octaves = 4;
    TerrainOutline outline;
    TerrainCopyMode copy;
    bool hover = false;                                        // the pointer is over the ground at `at`
    TerrainPoint at;
    bool region() const { return !copy.active && outline.drawing && brush != terrain::Brush::Paint && brush != terrain::Brush::Hole; }  // paint and hole are dragged only
    std::optional<std::pair<std::string, terrain::StrokeEdit>> finished;  // a drag's edit under the command that writes it, so it is not computed twice
};
[[nodiscard]] TerrainBrush& terrain_brush(Session& s);

// What the drawn tiles, the static blocks and the packages of a streamed world show of its ground, swapped in place.
class TerrainGround {
public:
    using HeightAt = std::function<bool(std::uint32_t, std::uint32_t, float&, std::string&)>;
    explicit TerrainGround(StreamedWorld& w) : w_(w) {}
    ~TerrainGround();
    TerrainGround(const TerrainGround&) = delete;
    TerrainGround& operator=(const TerrainGround&) = delete;

    // The near tiles take the heights of `rect` now, their static blocks over a job within the next frames.
    bool show(const terrain::GlobalRect& rect, const HeightAt& height, std::string& error);
    // Quads instead of samples: the near tiles' surface maps now, with holes the static blocks as above. `quad` answers a layer or kCutQuad.
    using QuadAt = std::function<bool(std::uint32_t, std::uint32_t, std::uint8_t&, std::uint16_t&, std::string&)>;  // the layer and terrain.blend's word
    bool show_quads(const terrain::GlobalRect& quads, bool holes, const QuadAt& quad, std::string& error);
    void frame(ecs::World& world);  // built blocks swapped in, the next ones started
    // The packages of every chunk shown since the last call take its ground; a chunk loaded and not active reads its package again.
    bool keep(ecs::World& world, std::string& error);
    void catch_up(ecs::World& world);  // every block built and swapped in before it returns
    [[nodiscard]] bool settled() const noexcept;

private:
    struct Build {
        streaming::ClientTerrainHead head;
        std::vector<std::uint16_t> codes;
        std::vector<float> heights;
        std::vector<std::uint8_t> holes, quads, apron_holes, paint;
        std::vector<physics::TerrainLayerMaterial> layers;
        physics::PreparedBlock block;
        std::string error;
        bool ok = false;
        jobs::Counter done;
    };
    struct Unit {
        streaming::ClientTerrainHead head;
        std::vector<std::uint16_t> codes;
        std::vector<std::uint8_t> quads, apron_holes;
        std::vector<std::uint16_t> blend;                   // empty: no quad has a second layer
        std::vector<physics::TerrainLayerMaterial> layers;  // the package's: the paint follows the surface map
        std::unique_ptr<Build> build;
        bool tile_due = false;  // its tile was still in the making: written whole once it is in
        bool ground_due = false, package_due = false, holes_due = false;  // holes_due: the package is baked from the files, its ring holds the neighbours' cuts
    };
    [[nodiscard]] bool read_package(std::uint32_t unit, std::vector<std::uint8_t>& bytes, streaming::ClientPackage& package, std::string& error) const;
    Unit* unit(std::uint32_t chunk, std::string& error);
    bool tile_ready(std::uint32_t chunk);
    bool write_tile(std::uint32_t chunk, const Unit& u, std::string& error);
    bool update_far(const terrain::GlobalRect& changed, std::string& error);
    StreamedWorld& w_;
    std::map<std::uint32_t, std::unique_ptr<Unit>> units_;
    terrain::GlobalRect shown_;   // what show() changed since keep()
    terrain::GlobalRect far_due_;
    std::uint64_t shown_at_ = 0;  // the residency's transitions when the first change since keep() was shown
};

// A drag of the brush over a streamed world, and the edits other clients made to its ground.
class TerrainEditing {
public:
    TerrainEditing(Session& s, StreamedWorld& w, ecs::World& world);
    ~TerrainEditing();

    // The terrain under a point of a viewport of width x height points, through the physics query; false where no resident tile is.
    [[nodiscard]] bool point_at(float px, float py, float width, float height, TerrainPoint& out) const;
    [[nodiscard]] bool ground_height(float x, float z, float& y) const;

    // The layer painted under a point of the ground, also under a hole.
    [[nodiscard]] bool layer_at(const TerrainPoint& at, std::uint32_t& layer, std::string& error) const;

    [[nodiscard]] bool begin_drag(const TerrainPoint& at, bool inverse, std::string& error, float width = 1);
    // One more point of the pointer with its share of the radius; the next frame paints along all of them.
    void aim(const TerrainPoint& at, float width = 1);
    // Paints along the points since the last dab, at least `timed_dabs` dabs; frame() calls it by the clock. What a frame does not reach waits for the next one; with `all` nothing waits.
    void advance(std::uint32_t timed_dabs, bool all = false);
    [[nodiscard]] CommandResult end_drag();         // the drag as one terrain.* command, one undo step
    void lose_release();                       // the release is lost: the drag ends with what it painted, the lasso with what it drew
    // Of the last end_drag: the edit computed, the command with its files written, the packages and the far terrain brought up to it.
    [[nodiscard]] const std::array<double, 3>& end_ms() const noexcept { return end_ms_; }
    void cancel();                             // the ground as it was
    [[nodiscard]] bool dragging() const noexcept { return live_ != nullptr || quads_ != nullptr; }
    [[nodiscard]] const std::string& refusal() const noexcept { return refusal_; }  // why the last dab was not painted, empty when it was

    // The outline: a corner, the ring closed (simplified to the points a ring may hold), the last corner back, all of it gone.
    void outline_add(const TerrainPoint& at);
    bool outline_close();
    void outline_back();
    void outline_clear();
    void outline_drop_open();
    [[nodiscard]] bool outline_set(std::vector<std::vector<std::array<double, 2>>> rings, std::string& error);  // the outline, then its holes
    [[nodiscard]] CommandResult outline_apply();  // the brush over the outline as one terrain.* command, one undo step

    // The outlined ground as a copy on the gizmo: the mode on and off, its preview after a change of the pose, the pointer, the ground when it is there.
    [[nodiscard]] bool copy_enter(std::string& error);
    void copy_back();  // a held drag undone, else the mode ended
    void copy_leave();
    void copy_place();
    [[nodiscard]] GizmoFrame copy_gizmo(float height) const;
    bool copy_pointer(std::string_view kind, float x, float y, float width, float height, bool toggle_snap);  // false: the pointer is not on it
    void copy_landed();

    // Takes the session's terrain edits before the streamed world looks at its document's revision; a budget spreads an edit of many tiles over frames.
    void before_frame(core::FrameBudget* budget = nullptr);
    void frame();         // the clock's dabs, the blocks
    [[nodiscard]] bool active() const noexcept { return dragging() || !due_.empty() || drape_due_ || !ground_.settled() || corridor_busy(); }  // needs frames
    // A corridor whose spline is dragged: its ground is built on a job and shown when it is done; the end brings the files' ground back.
    void follow_corridor(CorridorStep step);
    void end_corridor();
    [[nodiscard]] bool corridor_busy() const noexcept;
    [[nodiscard]] const CorridorLiveStats& corridor_stats() const noexcept;
    void settle();
    [[nodiscard]] bool behind() const noexcept { return !due_.empty() || corridor_busy(); }  // the tiles do not show an edit yet
    [[nodiscard]] bool ground_behind() const noexcept { return !due_.empty() || !ground_.settled(); }  // physics still builds what the tiles show
    std::int64_t spread_ns = 2'000'000;  // of a frame, for an edit shown over several; one chunk at least

private:
    [[nodiscard]] core::json::Value params() const;
    void show_live();
    struct ShownRect { terrain::GlobalRect rect; std::uint8_t layers = kTerrainSculptEdit; };
    bool show_files(std::span<const ShownRect> rects, std::string& error);  // the ground as the chunk files hold it
    void drape(TerrainRing& ring, bool closed) const;
    void drape_again();  // what stands over the ground follows it
    void check_outline();
    [[nodiscard]] bool failed_chunk_in_dab(const terrain::Stroke& dab, std::string& reason) const;
    [[nodiscard]] bool add_dab(const terrain::Stroke& dab);  // into the stroke that runs
    [[nodiscard]] double to_sample_x(double x) const noexcept;
    [[nodiscard]] double to_sample_z(double z) const noexcept;
    Session& s_;
    StreamedWorld& w_;
    ecs::World& world_;
    TerrainGround ground_;
    std::unique_ptr<CorridorLive> corridor_;
    std::unique_ptr<terrain::LiveStroke> live_;
    std::unique_ptr<terrain::LiveQuads> quads_;     // the stroke of a paint or hole brush
    mutable std::unique_ptr<terrain::LiveQuads> read_;  // the files' quads under the pointer, read again after an edit
    terrain::Stroke dab_;                           // the brush's parameters as the drag began, the position of its last dab
    std::string command_;
    struct Dab { double x = 0, z = 0; float width = 1; };  // width: its share of the radius
    std::vector<Dab> path_;   // every dab's centre in global samples, the first included
    struct Aim { double x = 0, z = 0; float width = 1; };
    Aim aim_;                       // the last point
    std::vector<Aim> aims_;         // the points no dab has reached yet
    float width_ = 1;               // of the last dab
    std::int64_t clock_ns_ = 0;
    std::string refusal_;
    bool warned_failed_chunk_ = false;
    std::array<double, 3> end_ms_{};
    std::vector<TerrainTileEdit> due_;              // taken and not shown yet
    int due_waited_ = 0;                            // frames whose budget was gone
    bool drape_due_ = false;
    std::uint64_t hook_ = 0;
};
[[nodiscard]] terrain::Polygon outline_polygon(const TerrainOutline& outline);

}  // namespace jage::editor
