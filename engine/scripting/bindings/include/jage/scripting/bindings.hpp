#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/glyph_list.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/window.hpp"
#include "jage/schema/types.hpp"
#include "jage/renderer/shader_globals.hpp"
#include "jage/ui/device_textures.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::text { class LocalizationManager; }
namespace jage::ui { class LabelLayer; struct LabelOptions; struct WorldFonts; struct WorldTextRect; class FontSet; struct GlyphStats; class Document; }

namespace jage::rhi {
class Device;
class CommandList;
enum class Format : std::uint8_t;
}  // namespace jage::rhi
namespace jage::renderer {
class Renderer;
class QualitySettings;
class StreamedAssets;
struct ProjectShaders;
struct ExtractedCamera;
struct RenderSettings;
struct DrawBindings;
}  // namespace jage::renderer
namespace jage::ecs {
class World;
struct Entity;
}  // namespace jage::ecs
namespace jage::assets {
class Database;
}  // namespace jage::assets

// The engine services behind the script ABI (manual chapter 22): a host binds what it has and drives a frame of them each frame.
namespace jage::platform { class ResolvedRoot; }
namespace jage::scene { class Document; struct MadeScene; }

namespace jage::sim { class Simulation; }
namespace jage::scripting::bindings {

void menu_boundary(sim::Simulation& simulation);
// The pause a host's own controls set, apart from the one the game's menus ask for: it stays when the last of those closes.
[[nodiscard]] bool host_paused(const sim::Simulation& simulation);
void host_pause(sim::Simulation& simulation, bool paused);
[[nodiscard]] std::string menu_dump();
// `width` and `height`: the size in points the window was made with; 0 after it where the player's own settings gave it another.
bool prepare_game_window(std::string_view project, platform::WindowId window, std::uint32_t& width,
                         std::uint32_t& height, std::string& error);
bool load_game_settings(std::string& error);

// Fills the service functions into the ABI table (idempotent; the static initialiser of the library calls it).
void install();
void bind_quality(renderer::QualitySettings* settings, float lod_base = 0);
void unbind_quality(renderer::QualitySettings* settings);
[[nodiscard]] bool quality_bound() noexcept;

// The renderer and device the services use, null unbinds; runtime objects move between the renderer and the CPU store by id.
void bind_renderer(renderer::Renderer* renderer, rhi::Device* device);
// The async prefab streamer the scene service submits first-instantiate binds to; null restores synchronous prefab binding.
void bind_prefab_streamer(renderer::StreamedAssets* streamer);
[[nodiscard]] rhi::Device* bound_device() noexcept;  // the device bound last, null when none; under lock_services() where hosts bind
// The window whose events and size screen panels and Screen take (0: none), its target in pixels and its pixels per point (0: the window's).
void bind_window(std::uint32_t window, std::uint32_t width, std::uint32_t height, float dpi_scale = 0);
// A host that follows its window's focus events: what Application.IsFocused answers, and without `run_in_background` gamepads read neutral while it is lost.
void set_focus(bool focused, bool run_in_background);
// Initial window mode for Screen.FullScreen before the window is shown or offscreen (-1 clears the override).
void set_window_mode_default(int mode);
// Gives the shown window that mode and drops it: from here Screen.FullScreen is what the window system says.
void apply_window_mode_default(std::uint32_t window);
// The JAGE_INPUT_GATE_* bits in force (a rebind waits): the one place a host asks whether the screen panels or a navigation may take an event.
[[nodiscard]] std::uint32_t input_gate() noexcept;
// A screen panel takes what is typed (ui::Document::captures_keyboard), as the last services frame left it: native game code leaves its keys alone.
[[nodiscard]] bool text_entry() noexcept;
void hold_screen_input(const void* owner, bool held);
[[nodiscard]] bool screen_input_held();
[[nodiscard]] text::LocalizationManager& current_localization();
// A host's own word on its window's safe area (points) and orientation (an editor's game view, a test); without it Screen reads the platform's.
void set_screen_geometry(const platform::SafeArea& safe_area, platform::ScreenOrientation orientation);
void clear_screen_geometry();
// While it holds (a splash shows over the game) the cursor is free and shown; the game's Cursor wish is kept and applies when it ends.
void hold_cursor(bool held);
// The project folder the scene flow and the assets read (project.json, assets.manifest.json); empty: the data path.
void bind_project(std::string_view folder);
// The same with the project's resolved root, shared with the host's Project (manual 22); null unbinds.
void bind_project_root(std::shared_ptr<const platform::ResolvedRoot> root);
// The bound project's resolved root; null when no project is bound.
[[nodiscard]] std::shared_ptr<const platform::ResolvedRoot> project_root();
// The verified manifest's identity.version, bound after the project and before loading game code.
void bind_built_version(std::string_view version, std::string_view storefront = {}, std::string_view store_settings = {});
// The asset database every service binds from (the editor's live one in play); null: each opens the project's on disk. The caller
// keeps it alive until it binds null and changes it (poll, scan, retry) only under lock_services(): services read it on managed threads.
void bind_assets(assets::Database* database, std::shared_ptr<const renderer::ProjectShaders> shaders = {});
// A window's: bind_assets_beside() binds and names the terms and fonts to read, read_project_texts() reads them on any thread,
// take_project_texts() hands them to the services. Until then the old terms and the default face serve; only a picture's frame waits.
struct ProjectTexts;
[[nodiscard]] std::shared_ptr<ProjectTexts> bind_assets_beside(assets::Database* database);
[[nodiscard]] std::shared_ptr<ProjectTexts> late_project_fonts();  // the same for fonts the database listed since; null: none
void read_project_texts(ProjectTexts& texts);
void take_project_texts(const std::shared_ptr<ProjectTexts>& texts);
void hold_project_text_reads(bool on) noexcept;  // tests: read_project_texts waits while it is on
[[nodiscard]] assets::Database* bound_assets() noexcept;  // main thread only, where bind_assets is called
// What Application.isEditor and isPlaying answer.
void set_host(bool editor, bool playing);
// A development run (jage play, a development build): Application.IsDebugBuild answers true.
void set_development(bool development);
// What Application.IsHeadless and Application.IsOffscreen answer.
void set_run_mode(bool headless, bool offscreen);
// What a game start gate passed to Application.RefuseStart before any window opened (manual 26, "Start gate").
struct StartRefusal {
    bool refused = false;
    bool show_box = false;
    int exit_code = 0;
    std::string title;
    std::string text;
};
void begin_start_gate();
[[nodiscard]] bool start_refused() noexcept;
[[nodiscard]] StartRefusal end_start_gate();
// The host's log file and the previous run's kept beside it (Application.LogPath, PreviousLogPath); empty: none.
void set_log_paths(std::string_view current, std::string_view previous);
// A host frame (panel input, scene loads, documents, target-texture panels): once per frame, after polling, before rendering.
void frame(float dt);
// Lays the screen panels out at the bound target size now, with no time and no input: a host whose target changed after this frame's `frame`.
void layout_screen_documents();
// Paints the screen panels (documents without a target texture) for a target of `format`, after `frame` on the main thread.
void prepare_screen_panels(rhi::Format format);
// Records what prepare_screen_panels painted into an open render pass of the frame's target; a render thread may call it.
void draw_screen_panels(rhi::CommandList& cl, std::uint32_t width, std::uint32_t height);
struct UiPickInfo {
    std::uint64_t document_id = 0;
    std::string document;
    float sorting_order = 0;
    std::uint64_t element_id = 0;
    std::string element_name;
    std::string element_type;
    std::string selector;
    std::vector<std::string> classes;
    std::vector<std::pair<std::string, std::string>> tokens;
    std::string text;
    std::string loc_term;
    std::array<float, 4> bounds_px = {0, 0, 0, 0};
};
// Hit-tests visible screen UI panels in front-to-back order at framebuffer pixels (px, py); masks password-protected elements.
[[nodiscard]] bool pick_screen_ui(float px, float py, UiPickInfo& out);
// The UI's uploads at the head of the panels' pass list, outside its render pass: at most ui::kUiUploadBytes a frame of play (manual 13, "Images").
void record_screen_uploads(rhi::CommandList& cl);
// The graphics queue value of the frame's target panels' list (0 when none drew), handed to renderer::Renderer::order_after.
[[nodiscard]] std::uint64_t ui_targets_submitted() noexcept;
// Hidden, held and loading frames: the panels' images upload whole before they paint, so the release shows them.
void set_ui_unbounded_uploads(bool on);
// The project's bounds, set by its loader (scene::load_project), of the in-place copies of repainted runtime images (`ui.image_copy_bytes_per_frame`, `ui.image_staging_bytes`).
void set_ui_image_copy_limits(std::uint64_t copy_bytes_per_frame, std::uint64_t staging_bytes);
[[nodiscard]] ui::ImageCopyLimits ui_image_copy_limits();
// The profile's `ui.system_font_weights`: the platform font draws a font-weight with its own weights instead of a synthesised bold (manual 13).
void set_ui_system_font_weights(bool real);
// An image whose element stays but whose document is not painted keeps its decode while it runs; once it finished, its awaited upload
// is withdrawn after this many frames without a paint (manual 13, "Images").
inline constexpr std::uint64_t kUiImageUnpaintedFrames = 60;
struct UiImageStats {
    std::uint64_t decoded_on_frame = 0, decoded_off_frame = 0;  // image decodes inline (a fixed clock, a picture) and on background jobs
    std::uint64_t decodes_started = 0;
    std::size_t decoding = 0, uploads_pending = 0;
    std::size_t images_pending = 0;  // distinct images in either: a held decode can also wait as an awaited upload
    std::uint64_t images_uploaded = 0;  // UI images whose texture was recorded, over the device's UI textures
    std::uint64_t arrival_relayouts = 0;  // Image elements laid out again when a decode brought the size their record lacked
    std::size_t image_sources = 0;  // the sources kept of the images on screen or pending, each at most kUiImageUnpaintedFrames frames past its last paint
    // In-place copies of repainted runtime images (manual 13, "Images"), over the device's UI textures
    std::uint64_t image_copies = 0, image_copy_bytes = 0, image_copies_deferred = 0, image_repaints_skipped = 0;
    std::uint64_t image_textures_made = 0, image_staging_bytes = 0, image_staging_buffers = 0;
    [[nodiscard]] std::size_t pending() const noexcept { return images_pending; }
};
[[nodiscard]] UiImageStats ui_image_stats();
[[nodiscard]] std::size_t ui_element_handles();
struct RenderBindingStats {
    std::uint64_t gate_calls = 0;
    std::uint64_t material_registry_wait_ns = 0;
    std::uint64_t pending_material_reads = 0;
};
[[nodiscard]] RenderBindingStats render_binding_stats();
// The script UI's canvas renderers of a device, for a screen in `screen` and for the render textures, made on any one thread: the driver
// compiles their pipelines. ui_take_canvases hands them to that device's first canvas; the ones not taken end before the device.
struct UiCanvases;
[[nodiscard]] std::shared_ptr<UiCanvases> make_ui_canvases(rhi::Device& device, rhi::Format screen);
void ui_take_canvases(std::shared_ptr<UiCanvases> made);
// The UI's fonts at load (manual 13, "Glyph pages"): the project's font files read and their page sets taken from the pack or the cache.
void load_ui_fonts();
std::span<const ui::WorldTextRect> ui_scene_signs(renderer::Renderer& renderer);
[[nodiscard]] ui::WorldFonts ui_scene_fonts(renderer::Renderer& renderer);
[[nodiscard]] ui::LabelOptions ui_label_settings();
void ui_scene_panels(renderer::Renderer& renderer, ecs::World& world, const renderer::RenderSettings& settings);
void ui_release_scene_canvases(rhi::Device& device);
[[nodiscard]] core::json::Value ui_world_pick(ecs::World& world, const renderer::ExtractedCamera& camera,
                                               std::uint32_t width, std::uint32_t height, schema::Vec2 point);
[[nodiscard]] core::json::Value ui_world_stats(ecs::World* world, const ui::LabelLayer* preview = nullptr);
// A default face whose file came after its first use (an engine part) is read on its next one.
void retry_ui_fonts();
// The wall-clock player's: a glyph or a fallback face the set lacks is made on a background job; otherwise at once.
void set_ui_glyph_clock(bool wall);
[[nodiscard]] bool ui_glyph_clock_wall();
// The glyphs the UI drew, sorted: all (jage play --glyph-list) or those no page set held (the per-user list).
[[nodiscard]] std::vector<assets::GlyphUse> ui_drawn_glyphs(bool on_demand_only = false);
// Asks the glyphs of a list ahead of their first layout: those of faces read or with a known hash.
void prefetch_ui_glyphs(std::span<const assets::GlyphUse> uses);
[[nodiscard]] ui::GlyphStats ui_glyph_stats();
struct UiGlyphFaceBytes {
    std::string family;
    std::uint64_t bytes = 0;
};
[[nodiscard]] std::vector<UiGlyphFaceBytes> ui_glyph_face_bytes();
// Font sets the services made in this process: the UI's fonts are made once, at the first text (a server and a headless run make none).
[[nodiscard]] std::uint64_t ui_font_sets_made() noexcept;
// At load (the loader thread, never a frame), before load_ui_glyph_pages: each screen document's copy is updated, settled, painted
// into a throwaway list and settled again under ui::LoadScope, so the faces and glyphs its first frame draws are read and placed now.
struct UiTextAtLoad { std::uint32_t documents = 0; std::uint64_t faces = 0, glyphs = 0; std::int64_t ns = 0; };
[[nodiscard]] UiTextAtLoad prepare_ui_text_at_load();
// At load (the loader thread, never a frame): the font set's pages created on the bound device with their pixels.
void load_ui_glyph_pages();
// The bound device's glyph page work so far: pages created with data at load, pages taken in bands, band copies.
struct UiGlyphPages { std::uint64_t with_data = 0, unseen = 0, bands = 0; };
[[nodiscard]] UiGlyphPages ui_glyph_pages();
// Distinct glyphs on their way (a face file being read counts one) and placed glyphs no device recorded yet; never elements.
[[nodiscard]] std::size_t ui_glyphs_pending();
// What is pending, by face, for a report: "NotoSansSC (3 glyphs, its file)"; never a text.
[[nodiscard]] std::string ui_glyphs_pending_names();
// The screen's last paint: its text elements, and those whose newest text waited for glyphs or a face (drawn absent or as before).
struct UiTexts {
    std::size_t painted = 0, waiting = 0, glyphs = 0;  // glyphs: the glyph quads drawn
};
[[nodiscard]] UiTexts ui_texts();
// True once the document has drawn all of its current visible text.
[[nodiscard]] bool ui_all_text_drawn(std::uint64_t document);
// A frame whose picture is taken (a screenshot, a photo, a recording's frame): its screen panels settle and paint on the fixed path.
void set_ui_picture_frame(bool on);
// A test's fault (the player's JAGE_PLAYER_HOLD_UI_GLYPHS): while on, glyphs and face reads asked on a wall clock wait unsubmitted.
void hold_ui_glyph_jobs(bool on) noexcept;
// A test's fault (the player's JAGE_PLAYER_DELAY_UI_FACE_READ_MS): every UI face file read on a job takes this much longer.
void delay_ui_face_reads(std::uint32_t ms) noexcept;
// A test's fault (the player's JAGE_PLAYER_HOLD_UI_IMAGES): while on, every UI image decode started stays pending.
void hold_ui_image_decodes(bool on) noexcept;
// The elements that show the images still pending, sorted by name: "Image 'flag', Image 'icon'"; past kUiImagesNamed, ", and N more".
inline constexpr std::size_t kUiImagesNamed = 8;
[[nodiscard]] std::string ui_images_pending_names();
// The same names, every one, sorted.
[[nodiscard]] std::vector<std::string> ui_images_pending_list();
// A render thread's host: services call `gate` before the renderer or device (its frame recorded, a device frame open); null removes it.
void set_render_gate(void (*gate)(void* user), void* user);
// The gate applies staged global texture refreshes and TextureDraw operations once recording finishes.
void apply_staged_draws();
[[nodiscard]] std::size_t staged_draws();  // the TextureDraw batches waiting for the next gate
// Notified when scene.sync binds a scene document to the live renderer, with what drew and what is missing: the host skips a duplicate bind.
void set_on_scene_bound(void (*fn)(std::string_view scene_name, const renderer::DrawBindings& draws, void* user), void* user);
// Where a play begins when its host says so (the editor's play.from_view): the game reads it as Application.StartPose until the reset; the ground is known from the first step.
struct StartPose { schema::Vec3 position{}; schema::Quat rotation{0, 0, 0, 1}; float fov = 60; float yaw = 0; std::optional<schema::Vec3> ground{}; };
void set_start_pose(const std::optional<StartPose>& pose);
[[nodiscard]] std::optional<StartPose> start_pose();
// The project's shader global values (shader-globals.json, manual 21): each holds until a system sets the same name, and after a reset again.
void set_project_globals(renderer::ShaderGlobals values);
bool retry_project_globals();  // after a change of the asset index: true when every texture of theirs that was missing is bound now
[[nodiscard]] std::uint64_t globals_revision();
// What the globals hold now, the systems' over the project's; and the index, width and height of a texture made by a script or drawn
// into, on `device` only: 0 without one.
[[nodiscard]] renderer::ShaderGlobals shader_globals();
[[nodiscard]] std::array<std::uint32_t, 3> global_texture(std::uint64_t id, const rhi::Device& device);
// Edit Mode (manual 14, "Systems in Edit Mode"): between begin and end the services draw into `renderer` and keep what `owner` (1 and up)
// makes in a store of their own; the host's bound renderer and a game's objects stay as they are. Never while a game runs.
void edit_stage_begin(renderer::Renderer& renderer, rhi::Device& device, std::uint32_t owner);
void edit_stage_end();
void edit_stage_release();                     // everything made and set in it, before the renderer goes
[[nodiscard]] std::uint64_t edit_stage_releases() noexcept;  // how often that happened: the ids from before mean nothing any more
void edit_stage_globals();                     // within the stage: its shader globals once more, over the project's
[[nodiscard]] std::size_t edit_stage_objects(std::uint32_t owner);
// The renderer settings Camera.Render takes (the project's); the size comes from the bound window.
void set_render_settings(const renderer::RenderSettings& settings);
// Startup timings and shader/pipeline compile figures recorded at first_game_frame (manual 22 and 26).
struct StartupMetrics {
    bool ready = false;
    bool replay_in_play = false, replay_done = true;
    std::int64_t first_frame_ns = 0, first_pixel_ns = 0;
    std::uint64_t shaders_from_source = 0, shaders_from_library = 0, pipelines = 0;
    std::int64_t shader_ns = 0, pipeline_ns = 0, replay_ns = 0;
    std::uint64_t replayed_pipelines = 0, pipeline_hits = 0, pipeline_misses = 0;
};
void set_first_start(std::string_view result);
void set_gpu_timing_forced(bool forced) noexcept;
void set_frame_gpu_ns(std::int64_t ns) noexcept;
void set_frame_cpu_busy_ns(std::int64_t ns) noexcept;
void set_frame_render_thread_ns(std::int64_t ns) noexcept;
void set_startup_metrics(const StartupMetrics& metrics);
void set_pipeline_replay_state(bool replay_in_play, bool replay_done);
void finish_pipeline_replay(std::int64_t replay_ns, std::uint64_t replayed_pipelines,
                            std::uint64_t pipeline_hits, std::uint64_t pipeline_misses);
void reset_frame_metrics() noexcept;
// Boots the project through the world's scene flow: the persistent documents, then the boot scenes or `scene` alone.
[[nodiscard]] bool boot_scenes(ecs::World& world, std::string_view scene, std::vector<std::string>& issues);
// Gives the world's flow the scenes whose entities the host made: persistent ones, then the one that is active. A later load of a document asks
// `open` for one to take instead of its files, null for none.
using OpenDocuments = std::function<std::shared_ptr<const scene::Document>(std::string_view name)>;
[[nodiscard]] bool enter_scenes(ecs::World& world, std::vector<scene::MadeScene> scenes, OpenDocuments open, std::string& error);
// The scene documents the world's flow holds now: the persistent ones, then the loaded scenes in load order.
[[nodiscard]] std::vector<std::string> loaded_scenes(ecs::World& world);
// World documents and their chunks in this flow, including chunks the game has already unloaded.
[[nodiscard]] std::vector<std::string> world_scenes(ecs::World& world);
[[nodiscard]] bool loads_chunks(ecs::World& world, std::string_view name);
// What each of them cost to load, stage by stage: scene::load_times_json, one a scene.
[[nodiscard]] core::json::Array scene_load_times(ecs::World& world);
// Drops unused prefab templates before counting live copies, scenes and loads (manual 11, "Releasing assets"). Returns the count
// of freed templates, documents and collider meshes. The renderer frees unused assets at its next frame start.
std::size_t release_unused_assets(ecs::World& world);
// The services' recursive lock, which counts how deep the calling thread holds it.
class ServicesMutex {
public:
    void lock();
    void unlock();
    [[nodiscard]] bool try_lock();
    [[nodiscard]] static std::uint32_t held_here() noexcept;

private:
    std::recursive_mutex mutex_;
};
// The lock every service call holds; a host holds it while it uses the renderer or the services from its own frame.
[[nodiscard]] std::unique_lock<ServicesMutex> lock_services();
[[nodiscard]] std::unique_lock<ServicesMutex> try_lock_services();
// A frame host's frame hold: the waiting world releases first (manual 26, "Frame pipeline").
[[nodiscard]] std::unique_lock<ServicesMutex> lock_services_for_frame();
// The services keep something of this world, or draw it: its end waits for the services lock. Every other world ends without the lock.
void keep_world(const ecs::World& world);
// The threads that wait for the lock to release a world and have not had it yet.
[[nodiscard]] std::uint64_t services_waiters() noexcept;
// The waiters asked and served since the process started; served first, so asked is never below served.
struct ServicesWaiterCounts {
    std::uint64_t asked = 0;
    std::uint64_t served = 0;
};
[[nodiscard]] ServicesWaiterCounts services_waiter_counts() noexcept;
// Quality.LodBias as a script set it: the RenderSettings::lod_bias plus 1 a host renders with (1 by default).
[[nodiscard]] float lod_bias() noexcept;
// Quality.WaterWeatherTier as a script set it: 0 the host's settings, else the RenderSettings::water_weather_tier a host renders with
[[nodiscard]] std::uint8_t water_weather_tier() noexcept;
// RendererDebug.FreezeCulling as a script set it: the RenderSettings::freeze_culling a host renders with (manual 15, "Frozen culling").
[[nodiscard]] bool freeze_culling() noexcept;
// What scripts set in the settings a host renders with: the LOD bias, the water and weather tier and frozen culling (every host's one path).
void apply_script_settings(renderer::RenderSettings& settings) noexcept;
// The game's end: the host reports a request, then asks `quit_requested` after the script host's frame end (true once Ending ran).
enum class QuitReason : std::uint8_t { None, Code, WindowClosed, SystemQuit, SessionEnd, Signal, PlayModeEnded };
// `askable` false decides a close or a system quit at once (the game is hidden under the splash: it can show no dialog).
void request_quit(QuitReason reason, int code = 0, bool askable = true) noexcept;
// True while an end is asked, decided or raised and the host has not ended yet.
[[nodiscard]] bool quit_pending() noexcept;
[[nodiscard]] bool quit_requested(int& code) noexcept;
// True while the time bound is armed (a decided end whose Ending handlers have not returned in a host that set a grace).
[[nodiscard]] bool quit_watchdog_running() noexcept;
// True once after the game refused a close or a system quit: the host tells the window system.
[[nodiscard]] bool take_quit_refusal() noexcept;
constexpr int kQuitGraceExitCode = 4;
// The seconds the game's Ending handlers have once the end is decided, after which the process ends; a standalone host sets it, 0 is unbounded (the default).
void set_quit_grace(float seconds) noexcept;
// Suspension (manual 22, "Application"): the project's bound of Application.Suspending's handlers (player.suspend_save_seconds, 0.1 to 30),
// set by the host at its start; a game reads it lowered by the platform's budget (app_suspend_state) and cannot change it.
void set_suspend_save(float seconds) noexcept;
// What a host sets for its run alone: it takes them before its first set and puts them back at its end, so the next command of the process has its own.
struct RunSettings {
    bool editor = false, playing = false, development = false, ui_hot_reload = false;
    int quit_grace_ms = 0;
    int suspend_save_ms = 2000;
    bool operator==(const RunSettings&) const = default;
};
[[nodiscard]] RunSettings run_settings() noexcept;
void restore_run_settings(const RunSettings& settings) noexcept;
[[nodiscard]] std::int64_t suspend_save_ns() noexcept;
// In the host's suspend handler: raises Application.Suspending when a handler watches (true then); under the services lock.
bool notify_suspending(const platform::SuspendNotice& notice);
// At the frame start after a Resumed, before any system: raises Application.Resumed when a handler watches.
void notify_resumed(std::int64_t slept_ns);
// app_hold_splash: whether a script keeps the splash over its frames, and for how many seconds of them at most; release_splash
// is the host's when that time is up (manual 26, "Startup").
[[nodiscard]] bool splash_held(float& timeout_seconds) noexcept;
void release_splash() noexcept;
// The project's loading screen in play and a game's own cover (manual 11). Each has its own release and deadline.
void show_loading_screen(float timeout_seconds = 30) noexcept;
void hide_loading_screen() noexcept;
void begin_cover(float timeout_seconds = 30) noexcept;
void end_cover() noexcept;
[[nodiscard]] bool cover_active() noexcept;
void advance_covers();
// The last frame camera's surroundings and a bounded hold after release (manual 15, "Scene clipmap").
inline constexpr std::uint32_t kLightingFrameLimit = 900;
[[nodiscard]] bool lighting_settled() noexcept;
void wait_for_lighting(std::uint32_t max_frames = 120) noexcept;
// The host brackets one game draw, excluding warm-up and captures.
[[nodiscard]] bool begin_lighting_frame(bool covered) noexcept;
void end_lighting_frame(bool settled, bool worked = true) noexcept;  // `worked`: the light's programs are made and ran in it
// app_set_loading_progress and app_set_loading_status as a script set them last (any thread; manual 26, "Loading screen").
struct LoadingState {
    float progress = -1;         // 0 to 1; below 0: not set
    std::string status;          // empty: not set
    bool held = false;           // app_hold_splash without its release, readable while the game's thread still boots
    std::uint64_t version = 0;   // counts the sets
};
[[nodiscard]] LoadingState loading_state();
// The host's word on whether its loading screen is on screen (any thread); app_loading_screen_shown answers it.
void set_loading_screen_shown(bool shown) noexcept;
// The host's word that the game's frames run hidden under the start's splash, nothing of them shown (any thread); app_hidden answers it.
void set_hidden(bool hidden) noexcept;
// While the loader thread boots game code concurrently with main-thread event polling, script input queries read at rest.
void set_input_loading(bool loading) noexcept;
// An editor's game view without play focus: keys, buttons, motion, scroll, text and the screen panels' routing read nothing (manual 22).
void set_input_closed(bool closed) noexcept;
[[nodiscard]] bool input_closed() noexcept;
// An editor's game view: window point p reads as target point (p - origin) * scale; scale 0 ends the view (manual 22).
void set_pointer_view(float origin_x, float origin_y, float scale) noexcept;
// The host's word on its streamed world, from its frame thread every frame: Application.WorldLoading and WorldLoadProgress (manual 26). On that
// thread a script's question goes to `now` instead, so a change of the presented world or a jump shows in its own frame; null unbinds.
enum class WorldLoading : std::uint8_t { None = 0, Starting = 1, GroundLate = 2 };
void set_world_loading(WorldLoading state, float progress) noexcept;
void bind_world_loading(bool (*now)(void* context), void* context) noexcept;
// The same host's word that a body takes no step until its ground is in: Application.WaitsForGround (manual 26).
void set_waits_for_ground(bool waits) noexcept;
// A loading screen ended: the progress and the status line are not set again, so the next one starts clean.
void reset_loading();
// The game asks for the screen directly or through a scene load.
[[nodiscard]] bool loading_screen_wanted();
[[nodiscard]] bool loading_for_input() noexcept;
// The least progress of those loads (SceneManager::progress), the bar of a loading screen whose game names none; -1 for none.
[[nodiscard]] float loading_screen_progress();
// Releases every document, element handle and runtime object (a host's play session ends).
void reset();
// Presented-frame capture requested by scripts (Screen.Capture, Images.CaptureScreen) or C++ code: the host records the GPU copy
// on the next frame without waiting and delivers RGBA8 top-down bytes when the GPU finishes (1 to a few frames later).
inline constexpr std::size_t kMaxDeferredScreenCaptures = 8;
using ScreenCaptureCallback = std::function<void(std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> rgba)>;
void set_frame_capture_available(bool available) noexcept;
[[nodiscard]] std::uint64_t request_screen_capture_async(ScreenCaptureCallback on_complete);
[[nodiscard]] std::uint64_t take_screen_capture_batch() noexcept;
[[nodiscard]] bool take_screen_capture_request() noexcept;
// Whether a script asked for the next presented frame, without taking the request.
[[nodiscard]] bool screen_capture_requested() noexcept;
void deliver_screen_capture(std::uint64_t batch, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> rgba);
void deliver_screen_capture(std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> rgba);
// Every script document's tree: rects, padding, margin, font size and text placement (an input script's "ui" step).
[[nodiscard]] std::string ui_dump();
// The texts jage ui profile would lay out in every script document, laid out into `fonts`: their count and bytes (tests)
void ui_profile_texts(jage::ui::FontSet& fonts, std::size_t& texts, std::size_t& bytes);
// Every script document's tree as markup (tests)
[[nodiscard]] std::string ui_markup();
// The scene's UI documents (manual 13, "UI documents in a scene"): an entity's UiDocument gives one, made at the lookup when none stands.
struct UiDocumentInfo {
    std::uint64_t world = 0, entity = 0, document = 0;
    std::string markup;  // the markup's path below assets
    std::int32_t sort_order = 0;
    float width = 0, height = 0, scale = 1;  // the layout size and the target pixels per layout unit in use
    bool visible = true;
    std::uint32_t issues = 0;
    std::uint32_t reloads = 0;  // hot reloads of its files that changed it
};
[[nodiscard]] std::uint64_t ui_document_of(const ecs::World& world, ecs::Entity entity);  // 0 without the component, disabled or unresolved
[[nodiscard]] ui::Document* ui_document(std::uint64_t id);  // a script or scene document's tree, null for an id that names none
[[nodiscard]] std::vector<UiDocumentInfo> ui_documents();  // every scene document, by world and entity
// Makes one exact document path read a live component field and optionally write it through schema validation.
[[nodiscard]] bool ui_bind_component(std::uint64_t document, std::string_view path, ecs::World& world, ecs::Entity entity,
                                     std::uint64_t component, std::string_view field, bool writable = true);
[[nodiscard]] bool ui_unbind_component(std::uint64_t document, std::string_view path);
// Hot reload (manual 13): scene documents look at their files every 0.25 s while on (the host's word, or an editor); a built project never.
void set_ui_hot_reload(bool on);
struct UiLookStats {
    std::uint64_t looks = 0, files = 0, stats = 0;  // looks so far, the watched files they asked about, the stat calls that took
    std::int64_t ns = 0;                            // the time inside the looks
};
[[nodiscard]] UiLookStats ui_look_stats();
// The look a job is at: Answered once the next services frame would take what it found.
enum class UiLookState : std::uint8_t { None, Out, Answered };
[[nodiscard]] UiLookState ui_look_state();
// Reads a scene document's files again now, as a hot reload of changed files does (0: every scene document); how many it changed.
[[nodiscard]] std::uint32_t ui_reload(std::uint64_t document);
// A number that changes when a scene document is made or dropped, or its issues or reloads change; nothing is copied.
[[nodiscard]] std::uint64_t ui_documents_revision();
// The path below assets of the file an issue of a scene document names: a <Style src> sheet resolved as its load did, the markup for none.
[[nodiscard]] std::string ui_document_file(std::uint64_t document, std::string_view source);

}  // namespace jage::scripting::bindings

JAGE_FP_STRICT_END
