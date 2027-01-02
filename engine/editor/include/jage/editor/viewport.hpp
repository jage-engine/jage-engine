#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <span>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/editor/csg.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/shader_wait.hpp"
#include "jage/editor/view_clock.hpp"
#include "jage/physics/tiles.hpp"
#include "jage/player/annotate_marks.hpp"
#include "jage/renderer/frame_time.hpp"
#include "jage/renderer/shader_globals.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/scene/prefab.hpp"

namespace jage::shaders { class BackgroundBatch; }
namespace jage::player::annotate { class DraftCopy; }
namespace jage::renderer { class FlippedScan; class Renderer; class RendererStart; class StreamedAssets; struct StreamedAssetCounters; struct ImpostorWork; struct MeasuredInstance; struct ViewPicture; struct FeatureFrame; struct ExtractedCamera; struct RenderSettings; struct RenderStats; enum class CullStage : std::uint8_t; enum class Occlusion : std::uint8_t; enum class Portals : std::uint8_t; enum class VegetationStage : std::uint8_t; enum class AaMethod : std::uint8_t; }

// The scene view (manual 14, "Viewport"): the edited scene drawn by the engine's renderer into the viewport's own target,
// an id pass for picking and the selection outline, the grid in the display pass; the overlays draw on top in the panel.
namespace jage::player { struct PreparedWorld; }

namespace jage::editor {

struct StreamedWorld;
class TerrainEditing;
struct StreamedWorldOptions;

// The editor camera: at its position, turned by Ry(-yaw) * Rx(pitch), looking down its -z with a vertical fov.
[[nodiscard]] scene::Mat4 camera_world(const Camera& c) noexcept;
void camera_axes(const Camera& c, float right[3], float up[3], float forward[3]) noexcept;
// A world point in a viewport of width x height (pixels or points, origin top-left): false behind the near plane.
[[nodiscard]] bool world_to_view(const Camera& c, float width, float height, const float world[3], float& sx, float& sy, float& depth) noexcept;
// The world ray through a viewport point (unit direction; parallel offset origin in orthographic mode).
void view_ray(const Camera& c, float width, float height, float sx, float sy, float origin[3], float direction[3]) noexcept;
// Orthographic eye pullback behind c.x/y/z so near geometry is not clipped; 0 in perspective.
[[nodiscard]] float ortho_pullback(const Camera& c) noexcept;
void camera_render_eye(const Camera& c, float eye[3]) noexcept;
[[nodiscard]] ViewAxis camera_axis(const Camera& c) noexcept;
[[nodiscard]] int camera_grid_plane(const Camera& c) noexcept;  // 0: XZ (y=0), 1: XY (z=0), 2: YZ (x=0)
void set_camera_orthographic(Camera& c, bool ortho) noexcept;
void set_camera_axis(Camera& c, ViewAxis axis, bool force_ortho = false) noexcept;
// Whether the open project has settings.view set to "2d".
[[nodiscard]] bool project_view_is_2d(const Session& s) noexcept;
// Flat XY orthographic camera for a 2D scene, framing its orthographic Camera when present.
[[nodiscard]] Camera default_2d_camera(const scene::Document* doc = nullptr) noexcept;
// Switches the active Scene view into or out of 2D mode, saving and restoring the prior 3D view.
void set_camera_2d(Session& s, bool on);

// Where the viewport draws an entity: its play-world LocalToWorld while playing, else the document's Transform chain composed.
void entity_position(Session& s, const scene::Document& doc, scene::LocalId id, float out[3]);
// An entity's world matrix as the document holds it. For the active scene the matrices are kept while its content stands
// (OpenDocument::revision): the aids, the gizmo and the picks ask for the same ones in every frame (manual 14, "Large scenes").
[[nodiscard]] scene::Mat4 document_matrix(Session& s, const scene::Document& doc, scene::LocalId id);
// An entity without a component of its own that draws: lights, cameras, empties, prefab instances.
[[nodiscard]] bool marked_entity(const scene::Entity& e);
// The entities of a document that show themselves, by what they, their prefab or anything below them draws: they have no origin dot and no pick by one.
struct ShownEntities {
    std::unordered_set<std::uint64_t> ids;  // LocalId values
    std::uint64_t serial = 0;               // moves whenever they are gathered again
};
[[nodiscard]] const ShownEntities& shown_entities(Session& s, const scene::Document& doc);
// The marked entities whose icon lies within `tolerance` of a rect of a width x height viewport, nearest first.
[[nodiscard]] std::vector<scene::LocalId> pick_markers(Session& s, float width, float height, float x, float y, float w, float h, float tolerance);

inline constexpr std::uint64_t kViewportImageKey = 0x5f1e7d0a11ce0001ull;       // the canvas key the panel draws the scene view under
inline constexpr std::uint64_t kCameraPreviewImageKey = 0x5f1e7d0a11ce0002ull;  // the canvas key for the selected camera PiP preview
inline constexpr std::uint32_t kCameraPreviewWidth = 480, kCameraPreviewHeight = 270;

// Scene view draw mode entry (manual 14, "Scene view draw modes"): routes through RenderSettings::debug_view without affecting Game view.
struct DrawModeInfo {
    std::string_view id;
    std::string_view title;
    std::string_view group;
    std::uint32_t debug_view = 0;
    bool post = true;
};
[[nodiscard]] std::span<const DrawModeInfo> scene_draw_modes() noexcept;
[[nodiscard]] const DrawModeInfo* find_scene_draw_mode(std::string_view id) noexcept;
// What the view says while `left` of a mode's pipelines are made: "Preparing Wireframe, 12 left"; empty with none left.
[[nodiscard]] std::string mode_preparing_note(std::string_view mode, std::size_t left);

// What the Scene view's frame took on the GPU, the time its passes share or wait for an earlier frame in not counted: Auto's measure.
[[nodiscard]] double scene_gpu_ms(const rendergraph::FrameData& frame) noexcept;

struct ViewportStats {
    std::uint64_t renders = 0;            // frames the scene view rendered since it was made
    std::uint32_t width = 0, height = 0;  // the target in pixels
    std::uint32_t instances = 0, id_draws = 0;  // the id pass's CPU-listed instances (the GPU stage's count on the GPU) and draws
    std::uint32_t selected_slots = 0;          // store slots the outline's list holds
    double cpu_ms = 0;                    // the last frame's recording and submission on the CPU
    double gpu_ms = 0;                    // the last timed frame's passes on the GPU (scene_gpu_ms)
    float render_scale = 1;               // the share of the target's sides the last frame's scene drew at (view.scale)
    double frames_per_second = 0;         // frames rendered in the last whole second in which the view drew
    std::uint64_t id_frames = 0;          // frames whose id pass drew every instance: a frame whose camera moved draws the selection alone
    std::uint64_t held_frames = 0;        // frames not shown because an object's stand-in surface was still made (manual 14, "Scene view")
    std::uint32_t passes = 0;             // of the last frame, the ones its graph left out not counted
    std::uint64_t asset_releases = 0;     // releases of scene assets the shown world no longer names, asked of the renderer
    std::uint64_t scene_binds = 0;        // times a whole document was bound since the view was made
};

struct ShapePreview {
    std::string name;
    float initial;
    std::vector<float> thresholds;
};

// A clip of the selected entity's model playing in the viewport without play mode (manual 14, "Clip preview"); the document never changes.
struct ClipPreview {
    scene::LocalId entity;                             // the document entity previewed; invalid: no preview
    std::string model;                                 // the model below assets/ whose clips play
    std::vector<std::pair<std::string, float>> clips;  // the model's clips: name, seconds
    std::string clip;
    float time = 0, duration = 0, speed = 1;
    bool playing = false, loop = true;
    std::uint64_t revision = 0;                        // bumps with every change the frame shows
};

// Keys held while the right button flies the camera (W A S D forward, left, back, right; Q E down and up; shift faster).
struct FlyKeys {
    bool active = false, forward = false, back = false, left = false, right = false, up = false, down = false, fast = false;
    bool menu_press = false;  // the right button went down in the view: its short click opens the menu
    float held = 0;  // seconds a key has moved the camera (flown_metres)
    float rate = 0;  // metres per second of the last frame, 0 at rest
};
// view.scale Auto: the scene draws at most kAutoScalePixels, and a step lower (0.7 of the pixels) after kAutoSlowFrames frames over the bound.
// A camera that stood for kSharpAfterNs draws 1:1 while such a frame's GPU time, taken from the moving frames', stays within kSharpBoundMs.
inline constexpr double kAutoScalePixels = 3840.0 * 2160.0, kAutoBoundMs = 33.3, kSharpBoundMs = 100;
inline constexpr std::int64_t kSharpAfterNs = 200'000'000;
inline constexpr float kAutoStep = 0.8367f;
inline constexpr double kAutoRoom = 0.8;
inline constexpr std::uint32_t kAutoSlowFrames = 20, kAutoFastFrames = 120;
inline constexpr float kFlyMin = 0.1f, kFlyMax = 1000, kFlyFast = 3, kFlyNotch = 1.25f;  // m/s; Shift's factor; a wheel notch's factor
// Seconds a held key takes to the set speed, keeps it until, then takes to kFlyBoost times it.
inline constexpr float kFlyRamp = 0.2f, kFlyEven = 0.5f, kFlyRise = 1, kFlyBoost = 4;
inline constexpr float kFlyRoom = 5, kFlyWorld = 60;                       // m/s: the fitted speed of a room and of a streamed world
[[nodiscard]] float flown_metres(float held) noexcept;                     // metres after `held` seconds at a set speed of 1 m/s
void fit_fly_speed(Session& s);                                            // the speed that fits the open scene, unless one was set
[[nodiscard]] float fly_speed_after(float speed, float notches) noexcept;  // the wheel's logarithmic step, within kFlyMin and kFlyMax
[[nodiscard]] std::string fly_speed_text(float speed);                     // "12.5 m/s"
[[nodiscard]] inline bool flying(const FlyKeys& f) noexcept { return f.active && (f.forward || f.back || f.left || f.right || f.up || f.down); }

// A line (or a dot where both ends meet) the panel lays over the frame: ends in target pixels with their view depth, half the width,
// and the opacity of the part behind what the frame drew.
struct OverlayMark { float x0, y0, depth0, half_width, x1, y1, depth1, hidden, color[4]; };
static_assert(sizeof(OverlayMark) == 48, "OverlayMark matches viewport_overlay.slang");

class EditSystemsRun;
class PlacedInstances;
// What a picture says that shows the meshes of impostors still being made.
[[nodiscard]] std::string impostors_left_text(std::size_t left);

class SceneView final : public CommandState {
public:
    explicit SceneView(Session& session);
    ~SceneView() override;
    SceneView(const SceneView&) = delete;
    SceneView& operator=(const SceneView&) = delete;

    void use_device(rhi::Device* device);  // the editor app's device; without one the view makes its own when it first renders
    void set_scale(float pixels_per_point) noexcept { scale_ = pixels_per_point > 0 ? pixels_per_point : 1.0f; }
    [[nodiscard]] float scale() const noexcept { return scale_; }
    void want(float width_points, float height_points) noexcept;  // the panel paints at this size: the next frame renders it
    void set_size(std::uint32_t width, std::uint32_t height) noexcept;  // pixels, for commands without a panel
    void covered(std::span<const std::array<float, 3>> points, std::vector<bool>& out);  // x, y in target pixels and view depth: the frame drew something nearer there
    // The depth of the opaque frame as seen from this camera, on the CPU for a surface query: the next frame hands it over, ready two or three frames later.
    void want_drawn();
    [[nodiscard]] bool drawn_pending() const noexcept { return drawn_wanted_ || drawn_readback_.valid(); }
    void take_drawn();
    // The frame drew only what lies further than `point` at its pixel, so the surface of `entity` there is not in the picture. False without such a depth.
    [[nodiscard]] bool sees_past(const schema::Vec3& point, std::uint64_t entity) const;
    void set_overlay(std::vector<OverlayMark> marks, std::uint32_t width, std::uint32_t height);  // drawn into frames of that size, tested against their depth
    [[nodiscard]] std::span<const OverlayMark> overlay() const noexcept { return overlay_; }
    // The dock shows the panel: its tab is the active one of its group, docked or floating (EditorApp sets it every frame).
    void set_visible(bool visible) noexcept { visible_ = visible; }
    [[nodiscard]] bool visible() const noexcept { return visible_; }
    // Once per editor frame, between two device frames: hidden for kRestAfterNs, the view gives its targets back (manual 14, "Views at rest").
    void rest_unseen();
    [[nodiscard]] bool asleep() const noexcept { return asleep_; }
    static constexpr std::int64_t kRestAfterNs = 3'000'000'000;
    [[nodiscard]] bool wanted() const noexcept { return wanted_ && visible_; }  // a panel gave it a size and shows it
    // The window that shows the view is seen and the editor is the application in front; the clock rests otherwise (EditorApp says it while Animate is on).
    void set_in_front(bool on) noexcept { in_front_ = on; }
    [[nodiscard]] bool clock_rests() const noexcept { return animating() && !in_front_; }
    // The editor loop needs frames for this view: it is wanted and stale, or visible with the fly keys held or a clip preview playing.
    [[nodiscard]] bool needs_frames() const { return (wanted() && (pictures_waiting() || stale() || (resting() && rendered_.scale < 1))) || (visible_ && (flying(fly) || preview_.playing || cloth_playing_)) || (wanted() && animating() && in_front_); }
    // A window paints while the renderer's shaders compile beside it (manual 14, "First frame"); elsewhere the first render waits for them.
    void set_in_window(bool on) noexcept { in_window_ = on; }
    void end_beside() noexcept { ends_beside_ = true; }  // its end waits for no stream: release_scene_view
    // How long an asset the shown world no longer names stays bound; negative: 20 s in a window, none without one.
    void set_asset_keep_ns(std::int64_t ns) noexcept;
    // The renderer's shaders are in the cache and it is made: starts both beside the frames. The Game view's renderer waits for the same shaders.
    [[nodiscard]] bool shaders_ready();
    [[nodiscard]] const ShaderWait& shader_wait() const noexcept JAGE_LIFETIMEBOUND { return shader_wait_; }
    [[nodiscard]] bool stream_arrives() const;  // chunks, their assets or the terrain of the open world are still on their way
    // One of them runs: how far the shaders are.
    [[nodiscard]] bool preparing(std::size_t& done, std::size_t& total) const noexcept;
    // The pipelines the draw mode still lacked in the last frame: what they draw comes in the frames after.
    [[nodiscard]] std::size_t mode_waiting() const noexcept { return mode_waiting_; }
    [[nodiscard]] bool available() const noexcept { return renderer_error_.empty(); }  // false once the renderer could not start (no graphics backend)
    // Something the frame shows changed since the last render (scene, camera, selection, size, play, the preview), or a feature's history still converges.
    [[nodiscard]] bool stale() const;
    // The meshes and materials the view's renderer awaits: read off the frame by its streamer, drawn from the frame they bind.
    [[nodiscard]] std::size_t assets_loading() const;
    [[nodiscard]] bool asset_changes() const;  // a changed asset is on its way: its index is written or read, it is not bound yet, or no draw has shown it
    [[nodiscard]] std::size_t impostors_left() const;  // still to be captured or baked: a picture taken now shows their meshes, and says so
    [[nodiscard]] renderer::StreamedAssetCounters asset_reads() const;  // of the view's own reader
    [[nodiscard]] bool edits_drawn() const;  // the last render holds every edit: bounds and vertices read from it are current
    // The next render draws although nothing changed (a command that counts frames of a standing view).
    void redraw() noexcept { converging_ = converging_ > 0 ? converging_ : 1u; cam_preview_left_ = cam_preview_left_ > 0 ? cam_preview_left_ : 1u; }
    // Inside the caller's device frame: syncs the scene and renders when stale; false with the reason when it cannot render.
    bool render_in_frame(std::string& error);
    // In a device frame of its own: what commands and pick use; wait false leaves it to the GPU.
    // settle: bind and scan on this thread, and draw again while assets a window's frame left awaited load (30 s at most)
    bool render_now(std::string& error, bool settle = true, bool wait = true);
    // The same for a picture of the view: what a source still makes off the frame is made here and stands whole in it.
    bool render_whole(std::string& error, bool settle = true);
    // The view as it stands at full scale, without anything the editor draws over the scene unless `aids`; the next frame of the view is its own again.
    bool picture(std::vector<std::uint8_t>* rgba, bool aids, bool settle, std::string& error);
    // Invalid until the target holds a picture: a window shows none before its exposure is metered.
    [[nodiscard]] rhi::TextureHandle display() const noexcept { return shown_ ? display_ : rhi::TextureHandle{}; }
    [[nodiscard]] rhi::TextureHandle camera_preview() const noexcept { return cam_preview_ready_ ? cam_preview_ : rhi::TextureHandle{}; }
    [[nodiscard]] std::uint64_t camera_preview_renders() const noexcept { return cam_preview_renders_; }  // times the preview was drawn
    [[nodiscard]] std::uint32_t camera_preview_width() const noexcept { return kCameraPreviewWidth; }
    [[nodiscard]] std::uint32_t camera_preview_height() const noexcept { return kCameraPreviewHeight; }
    // The display target once a frame was shown in it, for the window.
    [[nodiscard]] rhi::TextureHandle shown_picture() const noexcept { return display_state_ == rhi::ResourceState::ShaderRead ? display_ : rhi::TextureHandle{}; }
    [[nodiscard]] bool first_picture_comes() const noexcept;  // the picture of `display` has no ambient light yet: a window shows its background
    [[nodiscard]] rhi::Device* device() const noexcept { return device_; }  // nullptr before the first render without the app's
    [[nodiscard]] bool pictures_waiting() const noexcept;
    void prepare_animation_view();
    [[nodiscard]] std::uint32_t width() const noexcept { return width_; }
    [[nodiscard]] std::uint32_t height() const noexcept { return height_; }
    // The scene entities drawn inside a rect of the target's pixels, nearest first for a single pixel; renders first when stale.
    // Streamed world: the hits of one chunk document (the first hit's, or the active one's with `active_only`), `activate` activates it.
    bool pick(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, std::vector<scene::LocalId>& out, std::string& error, bool activate = true,
              bool active_only = false, std::string* document = nullptr, std::string* opening = nullptr);
    // A pick whose chunk document is read beside the frame (`opening` named it): its hits are outlined, `then` runs once the document is open.
    using Picked = std::function<void(const std::vector<scene::LocalId>& hits, const std::string& document)>;
    void pick_when_open(Picked then);
    void after_pick(std::function<void()> then);  // at once, or after the pick that waits for its document; one given up runs nothing
    void finish_pick();  // the frame loop's
    [[nodiscard]] bool pick_waits() const noexcept { return picked_ != nullptr; }
    struct Under { std::string document; scene::LocalId id; };
    // `opening`: as pick's, every document on the ray is read at once.
    // Every entity whose surface the view's ray through one target pixel meets, nearest first, as far as the ground: what `pick` finds, then what stands behind it.
    bool pick_through(std::uint32_t x, std::uint32_t y, std::vector<Under>& out, std::string& error, std::string* opening = nullptr);
    // pick() and pick_through() from the drawn words on, for a view of another camera; false while `opening` names a document that is read.
    [[nodiscard]] std::vector<std::uint64_t> drawn_entities(std::span<const std::uint32_t> ids, const renderer::ViewPicture* picture = nullptr) const;
    void pick_surface(const Camera& camera, std::uint32_t width, std::uint32_t height, std::uint32_t x, std::uint32_t y, float cover, std::vector<std::uint64_t>& hits);
    bool resolve_ids(const std::vector<std::uint64_t>& entities, std::vector<scene::LocalId>& out, bool active_only, std::string& document, std::string* opening);
    void pass_through(const Camera& camera, std::uint32_t width, std::uint32_t height, std::uint32_t x, std::uint32_t y, std::span<const scene::LocalId> front, const std::string& document,
                      std::vector<Under>& out, std::string* opening);
    // Id-pass texels (store slot plus one, 0 where none drew), rows top-down; the origin is clamped into the target, `w` and `h` return the clipped size.
    bool read_ids(std::uint32_t x, std::uint32_t y, std::uint32_t& w, std::uint32_t& h, std::vector<std::uint32_t>& ids, std::string& error);
    // Detailed 3D pick at one viewport pixel (ID + depth + mesh/physics enrichment for development annotations).
    bool pick_detail(std::uint32_t x, std::uint32_t y, player::annotate::Pick3D& out, std::string& error);
    // A picture from a camera of its own (a client's), drawn beside the next frame of the view; false with the reason when no renderer stands.
    bool queue_picture(const Camera& camera, const std::shared_ptr<renderer::ViewPicture>& picture, std::string& error);
    // Moves queued pictures on; a view the window does not show draws them in a frame of its own.
    void step_pictures();
    // A frame for the pictures that wait. EditorApp::frame asks for it when no window drew the view it shows.
    void draw_pictures();
    void take_pictures();  // ends those the GPU has finished: every frame of the loop does, also for a client that is gone
    // A picture or pick is on its way and no event says when it is there: the loop looks again soon (EditorApp::idle_wait).
    [[nodiscard]] bool pictures_come() const noexcept;
    // The same at a part (0 to 1) of a picture of this camera whose shape is `aspect`, whatever size the view has now.
    bool pick_part(float u, float v, float aspect, player::annotate::Pick3D& out, std::string& error);
    // The displayed frame as RGBA8 rows top-down; render false: the frame as it was drawn last, stale or not.
    bool read_display(std::vector<std::uint8_t>& rgba, std::string& error, bool render = true);
    // What the last frame lacks of what is still read or made beside it, by name.
    [[nodiscard]] ViewLacks lacks() const;
    // lacks() and what else the next frames bring into the last picture. Histories that converge, a metering and a redraw are none of it.
    [[nodiscard]] ViewLacks picture_lacks() const;
    // read_display for a picture a command writes. Without a window it waits for the shaders and pipelines that are being made; in one nothing
    // waits here: the command runs once `lacks` names nothing (picture_later).
    bool read_whole(std::vector<std::uint8_t>& rgba, std::string& error);
    bool end_fade(std::string& error);
    // Without a window: draws until the scene clipmap's first level is in the picture in full, 30 s at most, then a warning.
    bool wait_for_sky_light(std::string& error);
    // The selected camera PiP preview as RGBA8 rows top-down.
    bool read_camera_preview(std::vector<std::uint8_t>& rgba, std::uint32_t& width, std::uint32_t& height, std::string& error);
    // The world bounds of the selected entities and their children from their store records; false when none has a record that draws.
    bool selection_bounds(float lo[3], float hi[3], bool as_drawn = false);
    // The cull stage the view renders with (the project's by default) and the frozen-culling switch (manual 15, "Frozen culling").
    void set_culling(renderer::CullStage stage, bool freeze) noexcept;
    [[nodiscard]] renderer::CullStage cull_stage() const noexcept;
    [[nodiscard]] bool cull_stage_pinned() const noexcept { return cull_stage_set_; }  // false: the project's stage
    [[nodiscard]] bool culling_frozen() const noexcept { return freeze_culling_; }
    // Draw runs of the GPU stage (manual 15, "Draw runs"): the project's switch unless the view pins one.
    void set_draw_count(int pinned) noexcept;  // -1 the project's, 0 off, 1 on
    [[nodiscard]] bool draw_count() const noexcept;
    [[nodiscard]] bool draw_count_pinned() const noexcept { return draw_count_ >= 0; }
    // Occlusion culling (manual 15, "Occlusion culling"): the project's setting unless the view pins Auto, On or Off.
    void set_occlusion(int pinned) noexcept;  // -1 the project's, else a renderer::Occlusion
    [[nodiscard]] renderer::Occlusion occlusion() const noexcept;
    [[nodiscard]] bool occlusion_pinned() const noexcept { return occlusion_ >= 0; }
    // Cells and portals (manual 15, "Cells and portals"): the project's setting unless the view pins On or Off.
    void set_portals(int pinned) noexcept;  // -1 the project's, else a renderer::Portals
    [[nodiscard]] renderer::Portals portals() const noexcept;
    [[nodiscard]] bool portals_pinned() const noexcept { return portals_ >= 0; }
    void set_occlusion_shadows(int pinned) noexcept;  // the shadow views' occlusion test: -1 the project's, else a renderer::Occlusion
    [[nodiscard]] renderer::Occlusion occlusion_shadows() const noexcept;
    [[nodiscard]] bool occlusion_shadows_pinned() const noexcept { return occlusion_shadows_ >= 0; }
    void set_occlusion_depth_normals(int pinned) noexcept;  // the depth-normals prepass's: -1 the project's, else a renderer::Occlusion
    [[nodiscard]] renderer::Occlusion occlusion_depth_normals() const noexcept;
    [[nodiscard]] bool occlusion_depth_normals_pinned() const noexcept { return occlusion_depth_normals_ >= 0; }
    // The vegetation cells (manual 48, "Editor"): whether the view draws them and the stage that grows and culls, the project's unless pinned.
    void set_vegetation(int cells, int stage) noexcept;  // -1 the project's; cells 0 off or 1 on; stage a renderer::VegetationStage
    [[nodiscard]] bool vegetation_cells() const noexcept;
    [[nodiscard]] renderer::VegetationStage vegetation_stage() const noexcept;
    [[nodiscard]] bool vegetation_cells_pinned() const noexcept { return vegetation_cells_ >= 0; }
    [[nodiscard]] bool vegetation_stage_pinned() const noexcept { return vegetation_stage_ >= 0; }
    // The renderer's counters of the last frame (store records, bytes, entered, left, waiting); nullptr before the first render.
    [[nodiscard]] const renderer::RenderStats* render_stats() const noexcept;
    [[nodiscard]] const physics::TileStats& edit_tile_stats() const noexcept { return edit_tile_stats_; }
    [[nodiscard]] const ViewportStats& stats() const noexcept JAGE_LIFETIMEBOUND { return stats_; }
    // The scale a frame whose camera moves draws its scene at (view.scale): the session's choice, Auto within kAutoScalePixels and a step
    // lower while frames stay slow. frame_scale is the next frame's: under Auto 1 once the camera stood for kSharpAfterNs.
    [[nodiscard]] float moving_scale() const noexcept;
    [[nodiscard]] float frame_scale() const noexcept;
    [[nodiscard]] bool overlays_shown() const noexcept;
    [[nodiscard]] bool outline_shown() const;  // false while a library's tool that wants none is chosen
    [[nodiscard]] bool resting() const noexcept;  // Auto's camera and scene are the last frame's, and a 1:1 frame is affordable
    [[nodiscard]] std::uint64_t content_sequence() const;  // moves with every edit of what the view draws, a drag's steps among them
    [[nodiscard]] std::uint64_t full_set_bytes() const noexcept;  // the 1:1 frame's targets, estimated from the pixels and the sample count
    [[nodiscard]] bool keeps_both_sets() const noexcept;          // they are within a quarter of the device's memory budget
    // What view.frame_time shows: the last frame's GPU and CPU times, the rate while the view draws ("at rest" after a second without a frame) and the scale.
    [[nodiscard]] std::string frame_time_text() const;
    // Auto's step from an interactive frame's GPU time: lower after kAutoSlowFrames slow ones in a row, back after kAutoFastFrames with room.
    void auto_scale_frame(double gpu_ms) noexcept;
    // Resets Auto's step and slow/fast streaks on a size or mode change without clearing the last moving GPU-time measure.
    void reset_auto_scale() noexcept;
    [[nodiscard]] std::uint64_t sprite_page_reads() const noexcept { return sprite_swaps_; }  // the sprite page reads swapped in so far
    // The renderer's debug view the viewport draws (manual 15, "Debug views"; 0 the lit image); the scene clipmap's are 15 to 17.
    void set_debug_view(std::uint32_t mode) noexcept { debug_view_ = mode; }
    [[nodiscard]] std::uint32_t debug_view() const noexcept { return debug_view_; }
    void set_wireframe_barycentric(bool on) noexcept { wireframe_barycentric_ = on; }
    [[nodiscard]] bool wireframe_barycentric() const noexcept { return wireframe_barycentric_; }
    // Per-SceneView draw mode (empty follows Session::draw_mode); never affects the Game view.
    bool set_draw_mode(std::string_view mode);
    [[nodiscard]] std::string_view draw_mode() const noexcept JAGE_LIFETIMEBOUND { return draw_mode_.empty() ? std::string_view(s_.draw_mode) : std::string_view(draw_mode_); }
    // The camera the last frame rendered with: the view's pose and lens, the exposure and post-processing of the scene's frame camera or the session's choice (manual 14, "Viewport exposure"); nullptr before the first render.
    [[nodiscard]] const renderer::ExtractedCamera* frame_camera() const noexcept;
    // The scene clipmap's tier the viewport draws with (0 off to 3 high), or -1 for the project's setting.
    void set_clipmap_tier(int tier) noexcept { clipmap_tier_ = tier; }
    void set_gi_tier(int tier) noexcept { gi_tier_ = tier; }
    // The traced reflections' tier the viewport draws with (0 off to 2 full), or -1 for the project's setting.
    void set_reflections_tier(int tier) noexcept { reflections_tier_ = tier; }
    [[nodiscard]] int reflections_tier() const noexcept { return reflections_tier_; }
    // The sun's shadow resolved once per pixel (manual 15, "Sun visibility"): 1 on, 0 off, or -1 for the project's setting.
    void set_sun_visibility(int on) noexcept { sun_visibility_ = on; }
    // The anti-aliasing method and a reference offset in pixels the view renders with, set from C++ (manual 15, "Temporal anti-aliasing");
    // the id pass, the outline and the grid never take the jitter.
    void set_jitter(renderer::AaMethod method, bool reference_offset, float offset_x, float offset_y) noexcept {
        aa_method_ = method; reference_offset_ = reference_offset; reference_offset_pixels_[0] = offset_x; reference_offset_pixels_[1] = offset_y; redraw();
    }
    void set_aa_method(std::optional<renderer::AaMethod> method) noexcept { preview_aa_method_ = method; redraw(); }
    void set_aa_sharpness(std::optional<float> sharpness) noexcept { preview_aa_sharpness_ = sharpness; redraw(); }
    [[nodiscard]] float aa_sharpness() const noexcept { return rendered_aa_sharpness_; }
    [[nodiscard]] int clipmap_tier() const noexcept { return clipmap_tier_; }
    [[nodiscard]] renderer::Renderer* renderer() noexcept JAGE_LIFETIMEBOUND { return renderer_.get(); }  // nullptr before the first render
    [[nodiscard]] const rendergraph::Graph* graph() const noexcept JAGE_LIFETIMEBOUND { return graph_.get(); }  // the last frame's passes; nullptr before it
    // The active document's entity a world entity of the view belongs to; invalid for one it does not know.
    [[nodiscard]] scene::LocalId owner_of(std::uint64_t world_entity);
    [[nodiscard]] ecs::World* shown_world();  // play mode's world, the streamed world while one is open, else the edit mirror's
    // The world entities of entities of the active document and everything below them, ascending; the bounds of what those drew last.
    [[nodiscard]] std::vector<std::uint64_t> world_entities(std::span<const scene::LocalId> ids, const std::string* document = nullptr);  // null: the active one's
    // Edits measure from the document's placement, also while the game's systems move the picture; `as_drawn`: from the picture.
    bool drawn_bounds(std::span<const std::uint64_t> entities, float lo[3], float hi[3], bool as_drawn = false);
    [[nodiscard]] PlacedInstances placed(bool as_drawn = false);        // of an existing renderer
    [[nodiscard]] bool drawn_elsewhere(std::uint64_t entity);           // the last frame drew it at another place or not at all
    FlyKeys fly;
    bool pan_2d = false;       // right button held to pan in 2D mode
    bool drag_held = false;    // a left drag in the view that Escape takes back
    bool vertex_snap = false;  // V is held: a left drag takes the selection by a vertex

    // The clip preview: the model under `entity` (it or an entity below it draws a mesh of a model with clips), its clip by name (empty: the
    // first), from time 0 paused; set_preview_time scrubs, advance_preview moves a playing preview by real seconds and loops or stops at the end.
    bool start_preview(scene::LocalId entity, std::string_view clip, std::string& error);
    void stop_preview();
    // Before `assets` starts: a model it brings in anew takes the running preview and the animators over (manual 14, "Assets and failures").
    void watch_models(renderer::StreamedAssets& assets);
    std::string cloth_depth = "both";
    std::pair<std::string, std::string> cloth_failed;  // the entity and why its last cloth edit did not go
    // The view's time while editing: advance_clock takes the session's Animate switch and lets it run while the view shows and nothing plays.
    [[nodiscard]] ViewClock& clock() noexcept JAGE_LIFETIMEBOUND { return clock_; }
    [[nodiscard]] const ViewClock& clock() const noexcept JAGE_LIFETIMEBOUND { return clock_; }
    [[nodiscard]] bool animating() const noexcept;
    [[nodiscard]] EditSystemsRun& systems();
    [[nodiscard]] EditSystemsRun* systems_made() const noexcept { return systems_.get(); }
    void advance_clock(float seconds);
    void set_cloth_preview(bool playing) { cloth_playing_ = playing; cloth_time_ = 0; redraw(); }
    bool cloth_preview() const { return cloth_playing_; }
    void cloth_changed() { mirror_binding_ = ~std::uint64_t{0}; redraw(); }
    [[nodiscard]] bool reads_models() const;
    void models_read();  // one of them is there: a preview that waited for it goes on
    void set_preview_time(float seconds);
    void set_preview_playing(bool playing);
    void set_preview_loop(bool loop);
    void set_preview_speed(float speed);
    bool advance_preview(float seconds);  // true when the time moved
    [[nodiscard]] const ClipPreview& preview() const noexcept JAGE_LIFETIMEBOUND { return preview_; }
    // The clips of the model an entity draws, empty with the reason when it draws none with clips. False while a window still reads the model's files
    // (reads_models()), as start_preview; with `earlier` the lists of the import before serve while a new one is on its way into the view.
    bool model_clips(scene::LocalId entity, std::string& model, std::vector<std::pair<std::string, float>>& clips, std::string& error, std::vector<ShapePreview>* shapes = nullptr, bool earlier = false);
    [[nodiscard]] scene::Mat4 world_matrix(const scene::Document& doc, scene::LocalId id);  // document_matrix's store
    // The previewed pose: each bone's name and model-space position at the preview time.
    bool preview_pose(std::vector<std::pair<std::string, std::array<float, 3>>>& bones, std::string& error);

    // Called by the renderer through the editor's feature (the id pass of the frame camera).
    void record_ids(renderer::FeatureFrame& frame);
    void record_picture_ids(renderer::FeatureFrame& frame);
    bool render_with_ids(std::string& error);
    [[nodiscard]] bool draws_terrain() const noexcept;  // a streamed world with terrain is open
    // A streamed world drawn around the camera through the client residency (manual 14, "Streamed worlds"); its world document is open.
    bool open_world(std::string_view world, const StreamedWorldOptions& options, std::string& error);
    void close_world();
    void reload_terrain();
    [[nodiscard]] bool streams(std::string_view world, const StreamedWorldOptions& options) const noexcept;  // open with these options
    [[nodiscard]] bool reopens_world() const noexcept { return reopen_world_; }  // a coming frame opens it, once its files are read
    [[nodiscard]] const StreamedWorldOptions* world_options() const noexcept { return world_options_.get(); }  // the open world's; null without one
    [[nodiscard]] StreamedWorld* streamed() noexcept { return stream_.get(); }
    [[nodiscard]] const ecs::World* stream_world() const noexcept { return stream_world_.get(); }
    [[nodiscard]] TerrainEditing* terrain_editing() noexcept JAGE_LIFETIMEBOUND { return terrain_editing_.get(); }  // the open streamed world's; null without terrain
    bool hold_world(double seconds);  // false when the chunks around the camera did not settle within `seconds`
    // The chunks around these cameras come as well, beside the view's own, until others are named; brought_in: with their assets, as of the last frame.
    void bring_in(std::vector<Camera> at);
    [[nodiscard]] bool brought_in(const Camera& at) const;

    // The world entities drawn outlined: the selection and its children.
    [[nodiscard]] std::vector<std::uint64_t> outlined();
private:
    struct Key {
        const void* doc = nullptr;
        double cloth_time = 0;
        std::uint64_t gizmos = 0, sequence = 0, selection = 0, play_frames = 0, rewind = 0, graph_preview = 0, preview = 0, culling = 0, sprites = 0, features = 0, assets = 0, water_assets = 0, volumes = 0, sprite_pages = 0, imports = 0, greybox = 0, overlay = 0, marks = 0, prefs = 0;
        float camera[8] = {}, grid = 1;
        std::uint32_t width = 0, height = 0, debug_view = 0;
        float scale = 1;
        std::uint64_t holds = 0, clock = 0, globals = 0, texts = 0, systems = 0, types = 0, tools = 0, impostors = 0;
        int clipmap_tier = -1, reflections_tier = -1;
        int gi_tier = -1;
        bool playing = false, whole_clock = false, wireframe_barycentric = false, draw_post = true, overlays = true, outline = true, clean = false, neutral = false, camera_preview = false, mode_2d = false, game_pixels = false, overlay_tiles = true, dim_other_layers = false;
        std::uint32_t active_tile_layer = 0;
        std::uint64_t tileset_rev = 0;
        int game_pixels_zoom = 0;
        float gp_cam[3] = {};
        std::string game_pixels_preset;
        NeutralLight light;  // while neutral
        ViewEffectSet effects{};
        bool fixed_brightness = false;
        ExposureChoice exposure = ExposureChoice::Scene;
        PostChoice post = PostChoice::Scene;
        float ev100 = 0;
        bool operator==(const Key&) const = default;
    };
    [[nodiscard]] Key key() const;
    void expose(renderer::RenderSettings& rs, const Key& k, std::int64_t now);
    [[nodiscard]] renderer::ImpostorWork impostor_work() const;
    // What a draw mode sets in a frame.
    struct ModeFrame { std::uint32_t view = 0; bool post = true, own = false; bool operator==(const ModeFrame&) const = default; };
    [[nodiscard]] ModeFrame chosen_mode() const;
    void hold_mode();
    // false without an error while a window's renderer still prepares its shaders and `wait` is off
    bool ensure_renderer(std::string& error, bool wait = true);
    bool ensure_targets(std::string& error);
    bool ensure_camera_preview_targets(std::string& error);
    bool render_camera_preview_in_frame(ecs::World& world, std::string& error);
    bool sync(std::string& error);
    bool sync_edit(std::string& error);
    void sync_greybox(ecs::World& world, bool wait);
    [[nodiscard]] std::vector<std::uint64_t> marked_entities(const std::set<std::uint64_t>& marks);
    void hold_hidden(ecs::World& world);
    [[nodiscard]] bool showing_stream() const noexcept;  // true while a streamed world is open and active
    [[nodiscard]] ecs::World* edit_world();  // the streamed world while one is open and active, else the session's edit mirror
    void sync_play();
    // the bound sprite pages an asset change touched, read again off the frame and swapped in at a frame start (manual 46, "Editor")
    void refresh_sprite_pages();
    void bind_assets(const scene::Document& doc, bool again = false);  // `again`: its document only, whose effects a play has bound
    [[nodiscard]] bool index_due() const;  // a reader opens the written index beside the frames, and a coming frame takes it
    [[nodiscard]] bool documents_due() const;  // the renderer asks for the shown document once more
    bool take_documents_due();
    void note_plain_lamps(const scene::Document& doc);
    struct AssetRelease;
    std::unique_ptr<AssetRelease> release_;  // the count of the shown world's asset users, over frames
    void want_release() noexcept;
    [[nodiscard]] bool release_due() const noexcept;
    void step_release();
    void enable_wanted_stencil(const scene::Document* doc);  // when a bound material or the document's sprite masks take one
    void mark_selected();
    struct GizmoPicture {
        std::weak_ptr<renderer::ViewPicture> picture;
        Camera camera;
        std::vector<std::uint64_t> entities;
    };
    std::vector<GizmoPicture> gizmo_cameras_;
    std::vector<std::uint64_t> gizmo_entities_;
    void record_gizmos(rendergraph::Graph& graph, rendergraph::TextureId display, const struct GizmoBatches& frame,
                       std::uint32_t w, std::uint32_t h, rendergraph::TextureId depth, rendergraph::TextureId ground, rendergraph::TextureId ids, const float* scale,
                       std::vector<std::uint64_t>& entities);
    void record_overlay(rendergraph::Graph& graph, rendergraph::TextureId display);
    bool hold_frame(std::string& error);
    renderer::RendererStart& next_renderer();  // starting_, made with what the view's first picture needs besides it
    void drop_programs();
    void drop_scene(bool renderer_stays = false);  // it stays: what the world bound into it goes from it at once
    // The project's mirrored materials (every scene, prefab and world index read), collected on a job; bound without them until then.
    void scan_flipped();
    void apply_flipped(const scene::Document* doc);
    std::shared_ptr<renderer::FlippedScan> flipped_scan_;
    bool flipped_again_ = false;
    std::uint64_t flipped_prefabs_ = 0;  // the prefab revision the scan read
    std::vector<std::string> flipped_;
    void drop_awaits();
    void scene_tools_leave();  // the project's scene tools give their previews back before the renderer goes
    void drop_renderer();  // kept until the streams that end on it are closed
    bool start_stream(std::unique_ptr<player::PreparedWorld> prepared, std::string& error);
    void reopen_stream();  // the open world again on a new renderer, once it is prepared
    void route_awaits();
    void drop_targets();
    bool preview_bones(const ecs::World& world, ecs::Entity skinned, std::uint64_t mesh, std::span<scene::Mat4> bones);
    // The drawn entity a clip is previewed on, and whether `entity` is that one or stands below it.
    ecs::Entity preview_root(const ecs::World& world);
    bool previewed(const ecs::World& world, ecs::Entity entity);
    // the previewed model's node entities posed as an animator on it poses them in play (model.place's bone entities)
    const std::unordered_map<std::uint64_t, scene::Mat4>* preview_worlds(const ecs::World& world);

    Session& s_;
    rhi::Device* device_ = nullptr;
    std::unique_ptr<rhi::Device> own_device_;
    bool started_jobs_ = false;
    std::unique_ptr<renderer::Renderer> renderer_;
    std::unique_ptr<renderer::RendererStart> starting_;  // the next renderer: its shaders compile in preparing_, then a thread makes it
    std::unique_ptr<shaders::BackgroundBatch> preparing_;
    bool in_window_ = false, ends_beside_ = false, prepared_ = false, batched_ = false;  // batched_: this device's shaders were asked for
    std::unique_ptr<renderer::StreamedAssets> awaits_;  // the renderer's awaiter; goes before the renderer
    std::uint64_t replaced_drawn_ = 0;                   // the replaced assets of awaits_ the last render drew
    [[nodiscard]] ViewLoads loads() const;
    ViewLoadWatch load_watch_;
    std::size_t loading_ = 0;                            // assets_loading after the last render
    std::size_t levels_ = 0;                             // meshes drawn at their full level alone in the last render
    bool stencil_known_ = true;                          // the project's stencil scan answered
    ShaderWait shader_wait_;
    bool settling_ = false;
    bool waited_for_ = false;        // this frame's caller waits for the GPU: its picture holds what a window's frame leaves to the next ones
    bool drag_drawn_ = false;        // the last frame was drawn during a drag: one more after it, for what follows an edit only then
    bool light_comes_ = false;       // the last frame shaded with an environment or a reflection probe before the scene's
    bool whole_ = false;     // render_whole's frames
    bool sources_arriving_ = false;  // the last frame's sources were unsettled
    std::uint64_t assets_seen_ = ~std::uint64_t{0};      // the session's asset revision the view's streamer read                              // inside render_now: bind and scan on the calling thread
    std::unique_ptr<rendergraph::Graph> graph_;
    std::unique_ptr<renderer::ExtractedCamera> view_camera_;
    std::unique_ptr<renderer::RenderSettings> settings_;
    std::string project_;            // the project the renderer's bindings belong to
    std::uint64_t imports_ = 0;      // the imports they were read from (imports_stamp)
    // An asset's import as the view draws it: hashes of its intermediate directory and of the settings it ran under.
    struct Import { std::uint64_t directory = 0, settings = 0; bool operator==(const Import&) const = default; };
    using Imports = std::map<std::uint64_t, Import>;
    Imports import_dirs_;            // and each of them
    std::string world_name_;  // the open streamed world, opened again when the renderer is replaced
    std::unique_ptr<StreamedWorldOptions> world_options_;
    bool reopen_world_ = false;
    mutable std::uint64_t imports_seen_ = 0, imports_version_ = ~std::uint64_t{0};
    [[nodiscard]] std::uint64_t imports_stamp() const;
    [[nodiscard]] Imports import_dirs() const;
    [[nodiscard]] bool keeps_bindings(const Imports& now) const;
    std::string renderer_error_;     // a renderer that could not start says why once
    std::string bind_error_;         // the last asset binding's issues, logged when they change
    std::string plain_lamps_asked_;  // the project and platform a document with shaped lamps was last checked for
    float scale_ = 1;
    bool wanted_ = false, visible_ = true;
    std::size_t mode_waiting_ = 0;
    bool arriving_ = false;  // the last frame still missed assets, chunks or a combine
    bool shown_ = false;     // the target holds a picture
    bool picture_ = false, clean_ = false;  // the frames of picture(): full scale, and nothing the editor draws
    bool in_front_ = true;
    bool reads_back_ = false, read_back_ = false;  // this frame, the last one drawn: a picture that is read back
    std::uint64_t flights_drawn_ = 0;       // Session::camera_flights of the last frame
    double exposure_clock_ = 0;             // real time of the frames drawn, which the exposure of a view that stands adapts over
    double exposure_since_ = 0;             // that time when the picture last changed or still had something to come
    double given_seconds_ = -1;             // what advance_clock gave since the last frame; below 0 nothing: the frame measures it
    std::int64_t exposed_ns_ = 0;           // when the last frame began
    std::uint32_t cut_frames_ = 0;          // frames whose exposure is still taken at once after a jump of the camera
    struct SystemsFrame;
    void measure();                             // measured_ and shifted_ of the last frame, made once
    bool systems_drawn_ = false, measured_made_ = false;  // the last frame holds values of the systems
    std::vector<renderer::MeasuredInstance> measured_;
    std::vector<std::uint64_t> shifted_;        // ascending: drawn_elsewhere
    double systems_time_ = 0;                  // the clock at the systems' last frame
    std::unique_ptr<EditSystemsRun> systems_;  // the game's systems in this view
    renderer::CullStage cull_stage_{};
    bool cull_stage_set_ = false, freeze_culling_ = false;
    int draw_count_ = -1;
    int occlusion_ = -1;
    int portals_ = -1;
    int occlusion_shadows_ = -1, occlusion_depth_normals_ = -1;
    int vegetation_cells_ = -1, vegetation_stage_ = -1;
    std::uint64_t sprite_settings_applied_ = 0;  // the session's sprite settings revision the renderer holds
    std::uint64_t features_applied_ = 0;         // the session's renderer feature revision it holds
    std::vector<std::pair<std::string, std::string>> listed_features_;  // name and entry of each feature it holds from the project's list
    struct SpriteRefresh;
    std::unique_ptr<SpriteRefresh> sprite_job_;       // the pages read on a job, swapped in at the frame start after it ends
    std::vector<std::unique_ptr<SpriteRefresh>> sprite_dropped_;  // jobs a play start overtook: never waited for on a frame
    std::set<std::uint64_t> sprite_dirty_;            // pages to read again once the edits pause for kSpriteRefreshDelayNs
    std::set<std::uint64_t> sprite_failed_;           // pages whose last read failed: warned once until one succeeds
    std::int64_t sprite_due_ = 0;
    std::uint64_t sprite_swaps_ = 0;
    std::uint64_t greybox_revision_ = ~std::uint64_t{0}, greybox_changes_ = 0;  // the content the combines were asked for; frames they moved in
    std::vector<std::uint64_t> held_;  // the hidden entities withheld from the renderer, ascending
    std::uint64_t held_world_ = 0;
    std::vector<OverlayMark> overlay_;
    std::uint64_t overlay_hash_ = 0, overlay_changes_ = 0;
    std::uint32_t overlay_width_ = 0, overlay_height_ = 0;
    std::shared_ptr<struct ViewPrograms> programs_, starting_programs_;  // the renderer's, and the next one's
    bool overlay_failed_ = false, gizmo_failed_ = false, surface_ids_ = false;
    float gizmo_depth_offset_ = 0;
    std::uint64_t live_gizmos_ = 0;
    mutable std::uint64_t gizmo_version_ = 0;
    GreyboxBinding greybox_tried_;
    bool greybox_pending_ = false, finish_greybox_ = false;  // a combine builds on the job system; render_now waits for it, and for the chunks' components
    std::uint64_t culling_revision_ = 0;  // bumps with every change of the two above: the next frame renders
    std::uint32_t width_ = 1280, height_ = 720;
    rhi::TextureHandle display_;
    bool cover_drawn_ = false;  // the id pass drew its cover: its depth with a streamed world's terrain
    void record_drawn(rendergraph::Graph& graph);
    [[nodiscard]] bool drawn_from_here() const noexcept;  // the depth taken or on its way is this camera's
    rendergraph::TextureId linear_;                 // this frame's linear depth
    std::uint32_t linear_width_ = 0, linear_height_ = 0;
    bool drawn_wanted_ = false;
    bool hits_of(const std::vector<std::uint64_t>& entities, std::vector<scene::LocalId>& out, std::string& document, bool active_only, std::string* opening);
    struct PickHits {
        std::vector<std::uint64_t> entities;
        bool activates = false, active_only = false;
    };
    PickHits pick_hits_, picked_hits_;  // of the last pick whose document is read; of the one that waits
    Picked picked_;
    SelectionMark picked_over_;  // the selection it waits over
    rhi::BufferHandle drawn_readback_;
    std::uint64_t drawn_frame_ = 0;                 // the device frame that fills the readback
    std::uint32_t drawn_width_ = 0, drawn_height_ = 0;
    Camera drawn_camera_;                           // of the depth taken or on its way
    std::vector<float> drawn_;                      // rows top-down, 0 where nothing drew
    std::vector<std::uint64_t> drawn_clear_;        // the entities with a transparent material, sorted: the opaque depth does not hold them
    bool ids_full_ = true, ids_asked_ = false, ids_partial_ = false;  // this frame's id pass, a reader's request, the last frame's drew the selection alone
    std::uint32_t frame_width_ = 0, frame_height_ = 0;                // the scene's size under the scale
    float ground_scale_[2] = {1, 1};                                  // the frame's linear depth against the view's pixels
    float auto_step_ = 1;                                             // Auto's factor below its pixel bound
    std::int64_t moved_ns_ = 0;                                       // when a frame's camera moved last
    double moving_ms_ = 0;                                            // GPU time of the last frame at the moving scale
    std::int64_t rate_from_ns_ = 0;                                   // the second whose frames are counted
    std::int64_t rendered_ns_ = 0;                                    // when the last frame was done
    std::uint32_t rate_frames_ = 0;
    std::uint32_t slow_frames_ = 0, fast_frames_ = 0;
    rhi::ResourceState display_state_ = rhi::ResourceState::Common;
    rhi::TextureHandle cam_preview_{}, cam_preview_hdr_{};
    rhi::ResourceState cam_preview_state_ = rhi::ResourceState::Common, cam_preview_hdr_state_ = rhi::ResourceState::Common;
    bool cam_preview_ready_ = false;
    std::uint64_t cam_preview_key_ = 0, cam_preview_renders_ = 0;
    Key cam_preview_content_;               // what the preview was drawn from, without the view's own part
    std::uint32_t cam_preview_left_ = 0;    // frames until its picture stands
    double view_time_ = 0;                  // the time of the view's last frame, which the preview draws at too
    std::int64_t frame_began_ns_ = 0;       // the frame drawn now
    [[nodiscard]] renderer::FrameTime upload_time() const;  // what it leaves to the uploads
    float view_post_time_ = 0;
    bool cam_preview_loading_ = false;      // assets were loading when it was drawn last
    Key rendered_{};
    bool has_rendered_ = false;
    bool redraw_ = false;            // the picture changed beside the frames: one more frame, which is no cut
    std::uint32_t converging_ = 0;   // frames a feature's history still needs after a change
    std::uint32_t debug_view_ = 0;
    std::string draw_mode_;
    bool wireframe_barycentric_ = false;
    renderer::AaMethod aa_method_{};  // None
    std::optional<renderer::AaMethod> preview_aa_method_;
    std::optional<float> preview_aa_sharpness_;
    float rendered_aa_sharpness_ = 0;
    bool reference_offset_ = false;
    float reference_offset_pixels_[2] = {0, 0};
    int clipmap_tier_ = -1, reflections_tier_ = -1, sun_visibility_ = -1;
    int gi_tier_ = -1;
    std::unique_ptr<ecs::World> stream_world_;  // the streamed world's own world; Edit Mode draws the session's EditMirror
    // the mirror's counters this view's renderer and owners last took up
    std::uint64_t mirror_structure_ = ~std::uint64_t{0}, mirror_binding_ = ~std::uint64_t{0}, mirror_transforms_ = ~std::uint64_t{0}, volumes_seen_ = ~std::uint64_t{0}, particle_changes_seen_ = 0, documents_due_ = 0;
    bool volumes_wait_ = false;               // an edited profile's file is being read
    const ecs::World* play_world_ = nullptr;  // the play world the owners below were read from
    std::uint64_t play_bound_ = 0;
    std::unordered_map<std::uint64_t, scene::LocalId> owner_;  // world entity id -> the active document's entity it belongs to
    std::unordered_set<std::uint64_t> selected_;              // world entities drawn outlined: the selection and its children
    std::uint64_t selected_key_ = ~std::uint64_t{0};
    // the id pass: per layout a pipeline, the instance table's slot, the frame's id -> entity table
    std::unique_ptr<class IdPass> id_pass_;
    std::unique_ptr<class IdPass> picture_ids_;  // of a client's pick
    // A client's picture: drawn once what its camera sees is in. The chunks around it stay a moment after it.
    struct Look { Camera camera; std::shared_ptr<renderer::ViewPicture> picture; std::int64_t until_ns = 0; bool queued = false, seen = false; };
    std::vector<Look> looks_;
    void queue_looks();
    [[nodiscard]] ViewLacks lacks_from(std::size_t look) const;
    [[nodiscard]] bool systems_wait() const;  // the next frame brings more of what the project's edit systems draw
    bool draw_in_frame(std::string& error);
    void fail_pictures(const std::string& why);
    std::string picture_error_;  // of the last failed frame of a view nobody sees, said once
    bool picture_awaited_ = false;  // a client looked for its picture since the loop's last frame
    std::vector<Camera> brings_;
    std::size_t brings_from_ = 0;  // of the streamed world's looks
    bool brings_new_ = false;      // no frame has them yet
    rendergraph::TextureId mask_, depth_, ids_id_;  // the frame's id pass outputs, invalid when it did not run
    rendergraph::TextureId ground_;                 // with a streamed world's terrain: the frame's linear depth, which holds it
    ViewportStats stats_;
    ClipPreview preview_;
    bool cloth_playing_ = false;
    double cloth_time_ = 0;
    ViewClock clock_;
    void apply_shader_globals();
    void follow_features(bool made_with_them);  // the project's list as the renderer's features; true: it was made from that list just now
    renderer::ShaderGlobals globals_applied_;
    std::uint64_t globals_seen_ = 0;  // the revision they were read at, 0: none on this renderer yet
    bool globals_of_play_ = false;
    std::uint64_t globals_systems_ = 0;  // the Edit Mode systems' revision they were set at
    std::map<std::string, std::uint64_t, std::less<>> globals_open_;  // textures not there yet, told once each
    std::uint64_t globals_assets_ = 0;                                // the asset index they were looked for in
    struct Matrices;
    std::unique_ptr<Matrices> matrices_;  // the active scene's world matrices at one content revision
    struct PreviewData;
    std::unique_ptr<PreviewData> preview_data_;  // the loaded clips, rig and joint bindings of the previewed model
    std::unique_ptr<StreamedWorld> stream_;     // before stream_world_ in destruction: its residency leaves the world it streams into
    std::unique_ptr<TerrainEditing> terrain_editing_;  // goes before the world it edits
    std::uint64_t stream_bound_ = ~std::uint64_t{0};
    std::unordered_map<std::uint64_t, scene::Mat4> preview_worlds_;
    bool asleep_ = false;
    std::int64_t unseen_ns_ = 0;  // since when the panel is hidden, 0 while it shows or drew
    ModeFrame mode_{};  // the frames' mode: the chosen one, or while mode_held_ the one before
    bool mode_held_ = false;
    physics::TileStats edit_tile_stats_{};
    std::string edit_tile_error_;
    std::uint64_t tileset_rev_drawn_ = 0;
    bool edit_tile_dim_applied_ = false;
    std::uint64_t edit_tile_dim_active_ = 0;
    std::uint64_t edit_tile_dim_world_ = 0;
    std::uint64_t edit_tile_dim_hash_ = 0;
};

// A tool of the Scene view has the pen or the held left button: nothing but the hand ends what it does.
[[nodiscard]] bool stroke_held(Session& s);
[[nodiscard]] SceneView& scene_view(Session& s);  // the session's, made on first use
void finish_closed_streams();                     // before the device goes: waits for the streams that still end on it
void step_closed_streams();                       // once a frame: the next stream that has ended goes, its databases on a job
[[nodiscard]] bool streams_closing() noexcept;    // the next frames still have some to free
// Before its device goes; the edit mirror with it. `ended`: the device stays, the streams end beside the next frames, and it turns true once none uses the project.
void release_scene_view(Session& s, std::shared_ptr<std::atomic<bool>> ended = nullptr);

// Executable used by annotate.capture and annotate.recapture child processes (defaults to platform::executable_path()).
[[nodiscard]] std::string annotate_cli_binary();
void set_annotate_cli_binary(std::string path);

// The Scene view's annotation mode: the draft outlives the mode, a scene change and, through its copy on the disk, the editor.
struct ViewportAnnotateState final : CommandState {
    ViewportAnnotateState();
    ~ViewportAnnotateState() override;
    bool active = false;
    bool prev_play_paused = false;
    bool paused_play = false;
    bool pictured = false;  // false: the view gave no picture, so the live view stands
    bool placed = false;  // the press placed a pin: its note takes the keys at the release
    player::annotate::DraftDesk desk;
    Camera camera, discarded_camera;  // the pictures were taken with
    std::string error;                // why the last save wrote nothing
    std::string notice, saved_id;     // what the bar tells, and the annotation it can show
    float notice_left = 0;            // seconds
    std::string show_id;              // the Annotations panel selects it when it looks next
    std::unique_ptr<player::annotate::DraftCopy> copy;
    std::string copy_error;  // why there is none
    bool saving = false;
    bool half_shown = false;  // the picture was taken while its scene still came in
};

inline constexpr std::uint64_t kAnnotateImageKey = kViewportImageKey ^ 0x414e4e4fULL;

[[nodiscard]] ViewportAnnotateState& viewport_annotate_state(Session& s);
[[nodiscard]] bool viewport_annotate_open(Session& s, std::string& error);  // the kept draft with its picture and camera, else a fresh picture
void viewport_annotate_close(Session& s);                                   // the draft stays
void viewport_annotate_save(Session& s, bool share, std::function<void(Session&, const std::string& package_dir, const std::string& error)> then);  // in a window on a job, `then` after it
bool viewport_annotate_discard(Session& s);
bool viewport_annotate_step(Session& s, bool redo);  // of the marks, never of the scene; says so where there is none
void viewport_annotate_tick(Session& s, float dt);   // the copy on the disk, a draft an ended editor left, a picture of the view's new size
[[nodiscard]] bool viewport_annotate_shows_picture(Session& s);  // false: the live view stands until its picture has the view's size
[[nodiscard]] player::annotate::Marks::Pick viewport_annotate_pick(Session& s);
// Before the project may go: every draft with marks, the Scene view's and the Game view's, has to be on the disk.
struct AnnotationDrafts {
    std::function<std::string()> keep;  // any thread: writes what is due and says what would be lost, with the file and the reason; null without a draft
    std::uint64_t state = 0;            // moves with every mark
};
[[nodiscard]] AnnotationDrafts annotation_drafts(Session& s);
[[nodiscard]] bool annotation_drafts_kept(Session& s, std::string& why);  // the same at once
void release_viewport_annotate(Session& s);  // before the project goes: its draft waits on the disk, and nothing of it is left here
[[nodiscard]] bool viewport_annotate_key(Session& s, ui::Document& doc, const platform::Event& e);  // true: the mode took the key

}  // namespace jage::editor
