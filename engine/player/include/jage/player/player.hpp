#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <optional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/memory.hpp"
#include "jage/platform/java_report.hpp"
#include "jage/platform/window.hpp"
#include "jage/player/annotate_pose.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scripting/abi.h"

namespace jage::core {
class BenchSession;
}  // namespace jage::core
namespace jage::ecs {
class World;
}  // namespace jage::ecs
namespace jage::sim {
class Simulation;
}  // namespace jage::sim
namespace jage::assets {
class Database;
}  // namespace jage::assets
namespace jage::scene {
class Document;
class Project;
}  // namespace jage::scene
namespace jage::scripting::bindings { struct UiCanvases; }
namespace jage::build { struct ManifestText; }
namespace jage::renderer {
class QualitySettings;
class Renderer;
struct RenderSettings;
struct MeteredExposure;
class RendererStart;
}  // namespace jage::renderer

namespace jage::player::annotate { struct KeptDraft; struct Pick3D; struct Telemetry; struct WorldInfo; }

// The player: the windowed host that runs a project with renderer, input, UI and its C# or C++ game (manual chapter 26).
namespace jage::player {
class Host;
namespace detail {
void set_picture_clock(renderer::RenderSettings& settings, const sim::Simulation& drawn, const sim::Simulation& driver, bool whole);
void attach_bench(Host&, core::BenchSession*) noexcept;
[[nodiscard]] bool recapture_settled(const Host& host) noexcept;
[[nodiscard]] bool recapture_capture_frame(Host& host, bool with_telemetry, std::vector<std::uint8_t>& rgba,
                                           std::uint32_t& width, std::uint32_t& height,
                                           annotate::Telemetry& telemetry_out, std::string& error);
[[nodiscard]] bool recapture_pick_3d(Host& host, float px, float py, annotate::Pick3D& out);
[[nodiscard]] annotate::WorldInfo recapture_world_info(const Host& host);
[[nodiscard]] annotate::CameraPose recapture_effective_camera(const Host& host);
[[nodiscard]] std::string recapture_backend_name(const Host& host);
[[nodiscard]] std::string recapture_quality_tier(const Host& host);
}  // namespace detail

// Whether the splash runs before the game's first frame (manual 26, "Startup").
enum class SplashMode : std::uint8_t {
    Auto,  // with a window on the wall clock, for a run that neither ends by itself nor is scripted
    On,    // --splash: also offscreen and in a fixed-rate run, on a simulated clock there
    Off,   // --no-splash
};

// The level from which a run's diagnostics fail it (manual 26, "Issues and the exit code"): none, Error and Fatal, or Warning up.
enum class FailOn : std::uint8_t { None, Error, Warning };
[[nodiscard]] bool fail_on_from(std::string_view text, FailOn& out) noexcept;
[[nodiscard]] std::string_view fail_on_name(FailOn level) noexcept;

// The streamed world's spawn hold (manual 26, "The spawn hold"): its limit in seconds, from --spawn-hold, else the project setting.
inline constexpr double kSpawnHoldDefaultSeconds = 120;
inline constexpr double kSpawnHoldMaxSeconds = 3600;
// A value above 0 and at most kSpawnHoldMaxSeconds; false for zero, a negative number, a non-finite one or one above the range.
[[nodiscard]] bool spawn_hold_seconds_valid(double seconds) noexcept;
// The error that refuses a value of `name` (--spawn-hold, streaming.client.spawn_hold_seconds) given as `text`.
[[nodiscard]] std::string spawn_hold_error(std::string_view name, std::string_view text);

struct Options {
    std::string project;                  // the folder with project.json
    std::string scene;                    // this scene alone instead of the project's boot scenes
    std::string profile = "desktop";      // the project profile the renderer settings come from
    std::string family;                   // the platform family whose renderer keys come first (a build's manifest names it): mobile, the low ones
    core::json::Value quality_keys = core::json::Value(core::json::Object{});  // --set key=value: registry keys of the command-line layer
    std::string tier;                     // the quality tier over the profile's: low, medium, high or a project's own (manual 15, "Quality tiers"); empty: the profile's
    core::json::Object render_settings;   // --render-setting: renderer keys over the profile's (manual 15, "Settings"), each checked at parse
    std::vector<std::pair<std::uint64_t, std::string>> change_tiers;  // --change-tier tier@frame, --change-key key=value@frame: asked at that game frame, without a restart
    std::pair<std::uint64_t, std::uint64_t> loading_screen{}, cover{};  // [first, last) game frames
    std::vector<std::uint64_t> cut_frames;  // --cut-camera frame: the frame camera cuts at that game frame
    std::vector<std::string> assemblies;  // C# game assemblies on CoreCLR, after the project's player.assemblies
    std::vector<std::string> modules;     // C++ gameplay modules, after the project's player.modules
    std::string static_name;              // a game linked into the executable (NativeAOT or a static C++ module)
    JageModuleEntryFn static_entry = nullptr;
    JageStartGateFn static_start_gate = nullptr;
    JageModuleExitFn static_exit = nullptr;
    std::string game_library;             // a client build's NativeAOT game library, loaded at run time
    std::string title;                    // empty: the project's product name
    std::uint32_t width = 0, height = 0;  // window points, 0: the project's default size
    bool window = true;                   // false: an offscreen target, no display needed
    void* host_window = nullptr;          // --host-window: the window fills this host view (an NSView, a parent HWND; manual 26, "Hosted runs")
    bool cover_displays = false;          // --cover-displays: a borderless window over every display (a screensaver's full-screen run)
    bool cap_over_vsync = false;          // a screensaver run: the target frame rate holds with vsync on too, so a fast display idles at the cap
    bool high_dpi = true;                 // false: one framebuffer pixel per window point (captures compare across displays)
    std::optional<bool> fullscreen;       // --fullscreen / --windowed; unset uses project player.fullscreen
    std::optional<int> vsync;             // --vsync <off|on|0..4>; unset uses project player.vsync or quality vsync_count
    float dpi_scale = 0;                  // an offscreen run's framebuffer pixels per window point, a display's scale without the display; 0: one
    std::optional<platform::SafeArea> safe_insets;  // --safe-insets: the run's simulated safe area in window points, over the window system's
    float drawable_scale = 0;             // --drawable-scale over player.drawable_scale: iOS draws at this share of the display's pixels per point; 0: the project's
    bool native_input = false;            // with a window, the input script's pointer steps go through the window system's own event queue
    std::uint64_t frames = 0;             // ends after this many frames, 0: when the game or the user ends it
    std::uint32_t fixed_hz = 0;           // every frame counts 1 / fixed_hz seconds (captures, tests); 0: the wall clock
    bool async_loads = false;            // keep play loading under a scripted clock, so completion frames can vary
    std::string screenshot;               // a PNG of the last frame
    std::string log_file;                 // override for player.log (--log); empty uses persistent data
    std::optional<core::Severity> log_level;  // --log-level: the lowest severity on the console; unset: the game's own lines from Info, the engine's from Warning
    std::string input;                    // an input script (JSON): keys, text, clicks and screenshots at frames (manual 26, "Input scripts")
    std::string run_protocol;             // a new CSV file for the run, empty: the project setting
    double protocol_interval = 0;         // seconds per interval; 0: the project setting, then 1
    std::string frame_times;              // a CSV of every frame's wall-clock milliseconds, written at the end of the run
    std::uint32_t pacing_trace = 0;       // --pacing-trace N: iOS prints the pacing events of the run's last N frames at its end (manual 04, "Pacing trace")
    bool pacing_queue_aware = false;      // --pacing queue-aware: iOS starts a late frame on the next tick and queues no second frame (manual 04, "A late frame")
    bool wait_for_debugger = false;       // jage play, jage serve: the loader stands before the game's first line until a debugger of managed code is attached (manual 22)
    bool prepare_jit = false;             // source play only: learn the game's JIT methods, prepare them at its next load
    bool json = false;  // write the run report as JSON on stdout
    bool long_frames = false;
    bool frame_summary = false;           // --frame-summary: the frame times' statistics at exit, one line after the played line (manual 26, "Frame summary")
    std::string present_times;            // input, present, wait, forecast and display times in ns (manual 26)
    std::string stream_world;             // this world streams around the cameras or the sources (manual 26, "Streamed worlds"); empty: the project setting streaming.client.world
    std::string content_origin;           // a built game's content releases (manual 26, "Content patches"); empty: the project setting streaming.client.origin
    std::uint32_t stream_read_delay_ms = 0;  // after the spawn hold every read of the streamed world waits this long first (the slow reader)
    double spawn_hold_seconds = 0;        // --spawn-hold: the spawn hold's limit in seconds; 0: streaming.client.spawn_hold_seconds, else 120
    std::uint64_t store_upload_bytes = std::uint64_t{8} << 20;  // records of the instance store a watched frame uploads (RenderSettings::store_upload_budget)
    double frame_budget_ms = 0;           // --frame-budget-ms: overrides play.frame_budget_ms in ms; 0: display presentation target (default 16.67 ms)
    bool test_scene = false;              // the engine's renderer test scene in place of the project's scenes (manual 26, "The renderer's test scene")
    bool metal_quad_guard = false;        // Metal per-triangle quad guard for compare/reference runs; off by default in players (manual 08, "Flat values")
    std::string test_scene_image;         // the test scene once at its reference's size and settings, as raw RGBA8 rows into this file
    std::string world_stage;              // the weather captures' world stage in place of the project's scenes: <camera>[:<weather>[:<time>]] (manual 26)
    std::string target_limits;            // the device offers no more than this target guarantees (rhi::TargetLimits by name); empty: the platform's
    std::string device_class;             // the graphics class the device takes (rhi::DeviceClass by name); empty: the selection's (manual 08)
    std::vector<std::string> capabilities_off;  // --capability-off: block format families the game's device reports unsampled ("astc", "etc2"; manual 26, "Texture packs")
    std::vector<std::string> present_texture_formats;  // built mobile client: texture formats whose packs are installed or that have none
    bool validation = false;              // --validation: the game's and the splash's devices under the platform validation layer (rhi::DeviceDesc::validation)
    bool opaque_overdraw = false;
    std::string pass_times;               // a CSV of every graph pass's GPU microseconds per frame (timestamps on), written at the end; "-": their means printed at exit
    bool gpu_frame_times = false;         // --gpu-frame-times: collect per-frame GPU span (also enabled by --pass-times, --zones or an attached profiler; manual 26, "Frame GPU time")
    std::string zones;                    // the profiler's zone table of the run after its first 30 frames, as JSON (manual 26, "Zone table")
    bool hardware_test = false, hardware_test_consent = false;
    bool auto_tier = false;               // --auto-tier: the first start's choice of the tier also in a run without a window or with a frame limit
    std::string bench_record;             // --bench-record <file>: writes one jage-bench-record JSON at the end of the run (manual 26, "Bench record")
    std::string bench_case;               // --bench-case <name>: case name in the record ([a-z0-9-]+; empty: player/play)
    std::uint32_t bench_warmup = 30;      // --bench-warmup N: warm-up frames before measured steps (default 30; --frames is warm-up plus measured)
    std::vector<std::pair<bool, std::uint64_t>> accept;  // a server's --accept-build (true) and --accept-code (false) values (manual 27, "Protocol version")
    bool net_correction_log = false;      // --net-correction-log: every client world logs each correction's first differing field (manual 27)
    std::string present_world;            // --present <auto|host|client|<name>>: which world the player presents (manual 26, "Presented world")
    std::string ar_background;            // "on" or "off": the test scene's camera in an AR session, with or without its camera background (manual 40)
    std::string ar_capture;               // streams the world's AR session into this recording while it runs (manual 26, "AR ride recording")
    std::uint8_t ar_capture_images = 0;   // 0 none, 1 full, 2 half: what the capture keeps of each frame's image
    std::uint32_t ar_capture_every = 1;   // only every k-th frame's image
    bool ar_capture_mapping = false;      // a mapping pass: frames and detections only (manual 40, "Mapping")
    std::uint8_t ar_focus = 0;            // the AR session's focus: 0 auto, 1 fixed (manual 40, "Camera configs and focus")
    float ar_max_exposure_ms = 0.0f;      // the AR session's maximum shutter duration in ms; 0 uncapped (manual 40, "Exposure cap")
    std::uint32_t ar_camera_image_width = 0, ar_camera_image_height = 0;  // nonzero: the camera config picked by this CPU image size
    std::string ar_replay;                // the test scene's AR session replays this recording through the null backend, looped (manual 26, "AR marker detection")
    std::string ar_markers;               // the world's marker tracker: oracle, recorded or the app's detector library (manual 40, "Marker detection")
    std::string ar_marker_list;           // the oracle's marker list and the truth the latency lines measure against
    std::string ar_route;                 // the marker map an ArRoute entity localises with (manual 40, "Marker map and localisation")
    float ar_marker_budget = 0.35f;       // the detector thread's share of a core for scans
    float ar_marker_cost = 14;            // the oracle's spun nanoseconds per region pixel
    std::uint32_t ar_marker_legacy_ms = 0;  // above 0: the earlier app's schedule, a scan every this many ms, one in flight
    bool pipelined = true;                // the render thread records frame N while the simulation runs frame N + 1
    std::string gc_profile;               // empty: the build's
    std::string simulate_fatal;
    double simulate_fatal_after = 0;
    bool development = false;             // a development run (jage play, a development build): Application.IsDebugBuild
    bool watch = false;                   // --watch: changed pictures, models and particle assets show in the running game (and the UI reloads), of a loose project
    bool development_flag_set = false;    // --development was passed on the command line (refused on signed built players)
    std::string annotate_hotkey;          // --annotate-hotkey <shortcut|none>; empty: project setting or F9
    std::string annotate_dir;             // --annotate-dir <dir>; empty: project annotations root or packaged user-data inbox
    bool recapture_mode = false;          // offscreen pose recapture/capture mode (no game code, held simulation)
    std::vector<std::string> recapture_scenes;  // scenes to boot additively in recapture_mode
    std::optional<annotate::CameraPose> recapture_camera;  // exact view override in recapture_mode
    std::optional<core::Vec3d> recapture_origin_ecef;      // floating-origin rebase target in recapture_mode
    bool built_player = false;            // built_player_options made these: the player executable beside a layout, not jage play
    std::string manifest;                 // a built game's signed manifest, which names its project, code and profile (manual 28)
    std::string manifest_key;             // the key it must verify with: the one baked into the player, never player.json's
    std::shared_ptr<build::ManifestText> manifest_read;  // the manifest as the entry has read it, unverified; the start takes and verifies it. Null: the start reads it
    std::string shader_pack_key, gles_pack_key;  // the signed shader pack tables, for this machine's pipeline list
    bool built_stencil = false;           // a built game's fixed stencil flag from its signed manifest (player.stencil)
    bool start_gate = false;              // a built game's signed manifest declares a pre-window start gate (player.start_gate)
    std::vector<std::string> built_flipped_materials;  // a built game's signed manifest flipped-material ids (player.flipped_materials)
    std::string project_commit = "unknown";
    std::optional<bool> project_dirty;
    std::string project_version;          // the verified manifest's identity.version
    std::string storefront;
    std::string store_settings;
    std::string audio_device;             // empty: the native output (null under CI or without a display), "offline", "null", "none": no audio
    std::string audio_capture;            // a WAV file the game's audio output is written to
    std::string tts;                      // --tts: "null" runs the game's speech on the scripted null backend (reproducible runs); empty or "system": the platform's
    // --record: an MP4 of the frames from the first one on (manual 26, "Photos and recordings"), its size, rate, sound and panels
    std::string record;
    std::uint32_t record_width = 1920, record_height = 1080, record_fps = 30, record_fps_den = 1;
    bool record_audio = false, record_hud = false;
    double record_seconds = 0;  // the recording ends after this much video; 0: with the run
    bool headless = false;                // no window, no graphics device, no renderer; the game's screen keeps its size (manual 26, "Headless")
    bool server = false;                  // jage serve: a dedicated server, headless with no screen and no audio
    std::string role;                     // --role client or host: the role folder of the run's data (a dedicated server's is server; manual 04, "Role folders")
    bool debug = false;                   // jage serve, a built player: CoreCLR with its debugger and diagnostic port (manual 22, "Diagnostics")
    bool max_speed = false;               // --max-speed: a run on the wall clock waits for nothing between frames: no Application.TargetFrameRate, no server cap (manual 26, "Frame pacing without a window")
    std::string shader_requests;          // jage play: every shader request of the run into this file (jage build's shader census reads it)
    bool shader_census = false;           // scene loads finish before the next frame, and the run ends by asking every shader the project can draw with (manual 28)
    bool ends_process = false;            // with a shader census: the program ends through detail::end_census after this run, so the device is left to the system
    bool census_list_only = false;        // --list-only, with a shader census: the pipelines are listed, no driver makes or checks them (jage build --shaders-only)
    bool census_forms_only = false;       // --forms-only, with a shader census: no frame and no shader of the materials, the forms they ask for beside --pipeline-list
    std::uint64_t census_ceiling = 0;     // --pipeline-ceiling <n>, with a shader census: materials that ask for more pipelines end it before it compiles a shader (manual 28, "The pipeline ceiling")
    std::string device_table;             // --device-table <name>, with --list-only: a null device answers as this device of the engine's tables (manual 08, "Device tables")
    std::string startup_report;           // a JSON file of the start's timeline, written when the run ends (manual 26, "Startup")
    std::string memory_report;            // --memory <json>: memory table at the run's end in format jage-memory-1 (manual 26, "Memory budget")
    std::string backend;                  // explicit RHI backend for jage memory --backend <b>; empty: native
    std::string platform_report;          // a built player's --platform-report: "exit" or "continue" after the report reached the diagnostics
    std::string java_report;              // a built player's --java-report: "exit" or "continue" after the Java calls' report (manual 26)
    std::string tts_report;               // a built player's --tts-report: "exit" or "continue" after the system voices' report (manual 26)
    platform::java::CostBounds java_bounds;  // --java-bounds, repeatable key by key: the device class's cost bounds the report checks
    bool java_cost_parts = false;         // --java-cost-parts: the report splits a call's cost into its parts
    std::uint32_t ar_report = 0;          // a built player's --ar-report: the AR session's report over this many camera frames, then the end
    std::string record_loads;
    std::string load_detail;
    std::string glyph_list;               // jage play: every glyph the UI drew into this file, sorted (jage build's census records them, manual 28 "Glyph pages")
    std::vector<std::string> left_out;    // --left-out: what the build this census plays for leaves out, as scene::LeftOutFiles names it (manual 28, "Shader census")
    std::string pipeline_list;            // jage play: every pipeline the run made into this file (jage build's census ships them, manual 26 "Loading screen")
    SplashMode splash = SplashMode::Auto;
    bool full_splash = false;  // --full-splash: the logos run to their end though the game is ready, as in a built game (manual 26, "Startup")
    std::optional<bool> late_input;  // --late-input on|off overrides player.late_input
    std::string frame_rate_policy;  // --frame-rate-policy display|adaptive|half; empty: project.json's player.frame_rate_policy, else display
    bool prewarm = true;  // false (--no-prewarm): the loader makes no pipeline list ahead, the cold path (manual 26, "Prewarm")
    bool prewarm_on_software = false;  // --prewarm: on a software device too, which else makes what it draws alone; nothing changes on any other

    // Runs before the device opens and any game code loads, on the loader thread: a built game's file
    // verification, which names the code. False with `error` ends the start.
    std::function<bool(Options& options, std::string& error)> before_code;
    // jage play's compile in a window, on a thread beside the standalone loader; false with `error` ends the start (Report::code_failed).
    std::function<bool(std::vector<std::string>& assemblies, std::string& error)> code_beside;
    // A built game's loader once its device chose where textures come from: the texture pack's format, empty without texture packs.
    std::function<void(std::string_view format)> inflate_ahead;
    std::optional<FailOn> fail_on;  // --fail-on; unset takes player.fail_on of the project, then none
    std::map<std::string, std::string> given_output_paths;  // option flag -> path text as passed on the command line
};

// One mark of the start (manual 26, "Startup").
struct StartupEvent {
    std::string name;
    std::int64_t ns = 0;  // after the kernel created the process
};

// A build noted during startup or play (manual 26, "Loading screen").
struct LateObject {
    std::uint64_t frame = 0;  // the game frame that found it built
    std::string kind, name, cause;
    std::vector<std::uint64_t> keys;
    std::uint64_t thread = 0;      // thread id that created the object (0 when not recorded)
    bool on_frame_thread = false;  // true when created on the frame's main or render thread
};
// A frame of a start that took longer than a quarter of a second, hidden ones included (manual 26, "Startup report").
struct StoodFrame {
    std::uint64_t frame = 0;
    std::int64_t took_ns = 0;
    std::int64_t draw_wait_ns = 0, card_wait_ns = 0;  // of it: until the frame before was recorded, and until the card had finished an earlier one
    std::map<std::string, std::uint64_t> built;       // what was built in it, by kind
    std::uint64_t made_itself = 0, load_waits = 0;    // where a worker makes the start's programs: those it made on its own threads, and its waits for loading
};

// A streamed world's run (manual 26, "Streamed worlds"; manual 41, "Client residency").
struct StreamingReport {
    bool active = false;
    std::uint32_t chunks_active = 0, chunks_loaded = 0;  // at the end, loaded includes active
    [[nodiscard]] std::string summary() const;
    std::string world, sequence;   // the residency's sequence hash, hex
    std::uint32_t chunks = 0, baked = 0, reused = 0;  // the world's packages, and of them baked or reused for this run
    std::uint64_t loads = 0, activations = 0, deactivations = 0, unloads = 0, failures = 0, late = 0, transitions = 0;
    std::uint32_t reads_unanswered = 0;  // reads queued for or inside the I/O thread when the report was taken
    std::uint64_t entry_misses = 0;  // a source entered a chunk with a unit of an Activated layer that was not Activated
    std::uint64_t entries = 0, graph_entries = 0;  // chunks the sources entered, and of them graph chunks (interiors, start regions)
    std::uint64_t layer_changes = 0;  // layer states the client took over from its server
    std::uint64_t ground_holds = 0;  // the simulation held because the chunk under a source that needs its ground was late
    std::int64_t ground_hold_ns = 0;
    std::uint64_t loading_frames = 0;  // frames drawn while the first rings came in; not counted in the run's frames
    std::int64_t loading_longest_ns = 0;  // the longest of them, start to start
    std::int64_t loading_render_longest_ns = 0;  // the longest recording of the render thread in them
    std::uint64_t world_changes = 0, jumps = 0;  // the chunks went into another world; the rings of one world came in anew (manual 26)
    std::int64_t load_ns = 0, load_frame_max_ns = 0;  // the last loading of rings, and its longest frame after a change or a jump, wall
    std::uint32_t load_frames = 0;
    std::uint32_t activated_peak = 0, loaded_peak = 0;
    std::int64_t commit_max_ns = 0, commit_p99_ns = 0, update_max_ns = 0;  // thread CPU on the frame thread
    std::uint64_t commits = 0;
    std::uint64_t idle_frames = 0;
    std::int64_t idle_mean_ns = 0, idle_max_ns = 0;  // update and commit of a frame that changed nothing, thread CPU
    std::int64_t spawn_hold_ns = 0;                  // the first frame's wait for the source's rings
    double spawn_hold_limit_s = 0;                   // the limit the spawn hold ran under (manual 26, "The spawn hold")
    std::int64_t spawn_hold_derivation_ns = 0;       // in a run that waits: of the wait, the time a derivation made progress, which the limit does not count
    std::uint64_t derivations = 0;                   // derivations into the cache the streamed assets ran
    std::uint64_t upload_bytes = 0, upload_frame_peak = 0;
    // the instance store's share of the budget (manual 15, "Entering and leaving"): record bytes a frame at most, with the assets' step
    std::uint64_t store_bytes_peak = 0, frame_bytes_peak = 0, store_entered = 0, store_left = 0;
    std::uint32_t store_entered_peak = 0, store_left_peak = 0, store_waiting_peak = 0, store_records_peak = 0;
    std::uint64_t store_waiting_frames = 0;           // frames in which records waited for the budget
    std::int64_t upload_step_peak_ns = 0;            // the render thread's longest upload step, thread CPU
    std::uint64_t assets_bound = 0, assets_released = 0, assets_failed = 0, assets_hurried = 0;
    std::uint64_t gpu_resident_peak = 0;             // streamed assets' GPU bytes
    std::uint64_t chunk_data_peak = 0, charged_peak = 0, memory_budget = 0;
    std::uint64_t footprint_peak = 0;                // the process footprint's peak (platform::peak_resident_bytes)
    double interest_radius = 0;                      // the server's leave radius the client ring was checked against; 0: none
    // the far ring (manual 41, "Far ring"): its radius, the proxy packages, their loads and unloads, late ones, sets bound and failed
    std::int32_t proxy_radius = 0;
    std::uint32_t proxy_chunks = 0, proxies_packed = 0, proxies_stale = 0;
    std::uint64_t proxy_loads = 0, proxy_unloads = 0, proxy_late = 0, proxy_failures = 0, proxy_read_bytes = 0;
    std::uint64_t proxy_sets_bound = 0, proxy_sets_failed = 0, proxy_upload_bytes = 0;
    std::uint64_t proxy_gpu_peak = 0, proxy_cpu_peak = 0;  // GPU bytes of the bound sets, CPU bytes of packages and prepared sets in flight
    std::uint32_t stand_ins = 0, stand_ins_hidden_peak = 0;  // ChunkStandIn entities, and of them hidden at most in one frame
    std::int64_t stand_ins_max_ns = 0;                       // thread CPU of their switch in one frame
    std::uint32_t proxy_shown_peak = 0, proxy_sets_peak = 0;  // sets drawing their proxies, sets resident, in one frame at most
    std::uint32_t proxy_shown_min = 0;                         // after the spawn hold, the fewest sets drawing in a frame
    std::int64_t hlod_max_ns = 0, hlod_mean_ns = 0;           // the renderer's far-field bookkeeping a frame (wall)
    // a built game's content release (manual 26, "Content patches"): running, its world version, swaps, the frame's apply and swap at most
    std::string content_state, content_build, content_world, content_refusal_text;
    std::uint16_t content_refusal = 0;  // the server's ZoneRefusalCode when it refused this client, with its text
    std::uint64_t content_sequence = 0, content_swaps = 0, content_units_swapped = 0, content_fetched_bytes = 0, content_refetched = 0;
    std::int64_t content_swap_max_ns = 0;
    // the terrain (manual 42, "Streaming"): far tiles, chunk tiles asked for, drawn, removed, without a slot, failed, bound on the frame thread
    bool terrain = false;
    std::uint32_t far_tiles = 0, terrain_slots = 0;
    std::uint64_t terrain_wanted = 0, terrain_added = 0, terrain_removed = 0, terrain_slot_misses = 0, terrain_failed = 0, terrain_hurried = 0;
    std::uint64_t terrain_upload_bytes = 0, terrain_frame_peak = 0, terrain_gpu_peak = 0;
    std::uint64_t terrain_clamped_frames = 0;                 // frames whose far terrain drew a node coarser than the camera asks
    std::uint32_t terrain_clamped_peak = 0;
    std::int64_t terrain_build_max_ns = 0;                    // the longest tile build on a job
    std::uint64_t upload_combined_peak = 0;                   // the most one frame uploaded, chunk assets, proxies and terrain together
};

// The exit code of a run in which game code threw into the engine (manual 22, "Faults").
inline constexpr int kFaultExitCode = 5;
// The exit code of a run that was clean by its game and its faults but emitted a diagnostic at or above its fail level (manual 26, "Issues and the exit code").
inline constexpr int kUncleanExitCode = 6;

struct Report {
    std::uint64_t frames = 0, steps = 0, entities = 0;
    std::uint64_t world_hash = 0;  // ecs::world_hash at the run's end, compared across platforms in headless runs at --fixed-hz
    std::uint64_t overlapped = 0;  // frames simulated while the render thread recorded the one before, no script waiting for it
    bool async_loads = false;  // the run asked for loading as in play
    std::uint64_t input_steps = 0;  // the input script's steps applied, with or without a window
    std::uint64_t paced_frames = 0;  // frames that slept in platform::pace_frame for the target rate
    std::int64_t simulate_ns = 0;   // the simulation's time over the run
    std::int64_t wait_ns = 0;       // the main thread's wait for the render thread after each simulation
    std::uint64_t particles_peak = 0, gpu_particles_peak = 0, emitters_peak = 0, particles_emitted = 0;  // the world's VFX system over the run
    std::uint64_t graph_effects_peak = 0, graph_systems_peak = 0, graph_gpu_systems_peak = 0, graph_particles_peak = 0;
    core::json::Array scene_loads;    // what the start's scenes cost, stage by stage (scene::load_times_json)
    core::json::Value audio_sources;  // audio::source_report at the run's end; null without audio
    // at the end of the run: the renderer's live meshes, materials and textures, the bound collider meshes, the process footprint
    std::uint64_t live_meshes = 0, live_materials = 0, live_textures = 0, collider_meshes = 0, footprint_bytes = 0;
    std::uint64_t low_memory = 0, low_memory_released = 0;  // the system's low memory warnings and what each release freed in sum
    std::uint64_t suspends = 0, unannounced_resumes = 0;  // Suspending events, and Resumed events no Suspending came before (manual 26, "Suspend and resume")
    std::int64_t slept_ns = 0;          // the time away the Resumed events reported, summed
    std::int64_t suspend_save_ns = 0;   // the longest suspend handler: the game's save with the engine's share
    std::int64_t away_ns = 0;           // the time the Resumed events took out of the frame clock, summed
    std::int64_t background_held_ns = 0;  // the time hold_in_background took out of the frame clocks, summed
    std::int64_t frame_real_ns = 0;       // real frame time handed to the simulation after the first frame (unpaced headless without a splash: span - real == away + held)
    std::int64_t frame_span_ns = 0;       // monotonic wall span from the first game frame to the last (snapping, feeding steps and rebases adjust real separately)
    std::uint64_t suspend_overruns = 0;  // suspend handlers over their bound
    std::uint64_t clamped_frames = 0;    // frames the simulation clamped as hitches (sim::Stats, manual 17)
    std::int64_t shortest_frame_ns = 0;  // the shortest real time a frame gave the simulation and the services; 0 before the first
    std::int64_t resume_frame_ns = 0;    // the longest real time one of the first three frames after a Resumed gave the simulation, before its hitch clamp
    std::vector<std::string> scenes;  // the scene documents loaded when the run ended
    std::vector<std::string> units;   // the game code that loaded
    std::vector<std::string> issues;  // the boot's and the asset binding's, the faults of game code, every diagnostic from Warning up (manual 26)
    std::uint64_t warnings = 0, errors = 0;  // every emission of the run at that severity, repeats counted; Fatal counts as an error
    FailOn fail_on = FailOn::None;           // the level the run resolved
    std::string backend;
    std::string audio = "none";  // the audio device the run mixed on: none, offline, null or the system's
    std::uint32_t width = 0, height = 0;  // the frame in pixels
    std::array<double, 3> camera{};  // where the last frame's view stood, with camera_known
    bool camera_known = false, camera_virtual = false;  // a virtual camera was live: a rig or a shot, not the scene's own camera
    std::uint32_t render_width = 0, render_height = 0;  // the last frame's scene at its render scale, 0 when it presented none (manual 15, "Render scale")
    // the frame GPU time (manual 26, "Frame GPU time"): whether collected, frames with a reading, their median and 95th percentile
    bool gpu_frame_collected = false;
    std::uint64_t gpu_frames = 0;
    // GPU memory by name at the run's end (manual 26, "Frame GPU time"): all of it, and the transient attachments' reserve and commitment
    std::uint64_t gpu_memory_bytes = 0, transient_reserved = 0, transient_committed = 0;
    bool transient_attachments = false;  // the device's Capabilities::transient_attachments
    double gpu_frame_median_ms = 0, gpu_frame_p95_ms = 0;
    std::string tier;  // the water and weather tier of the settings the last frame rendered with ("auto": the platform's)
    core::json::Value hardware_test;
    std::string adapter, adapter_driver;  // the graphics device the run drew on, as its driver names it
    core::json::Value first_start;  // the first start's choice of the tier, when this run made it
    std::string quality_tier;  // the quality tier the player resolved at start, then the last change's
    std::string quality_tier_base;  // memory budget row after resolving deck and project tiers
    bool dynamic_gi = false;  // true when the scene clipmap was active at the end of the run (manual 26, "Memory budget")
    std::uint64_t clipmap_bytes = 0;  // live clipmap-* GPU bytes at the end of the run
    core::MemoryReport memory;  // engine-owned memory and named pools after the last frame, render thread idle
    std::string texture_profile;  // the profile its material textures bind with: a built pack's table's, empty for a pack without a readable one
    std::string texture_pack;     // an Android client's texture format, "astc" or "etc2" (manual 28, "Texture packs"); empty elsewhere
    bool gpu_cull = false;     // the last frame's cull stage ran on the GPU (manual 15, "Cull stage")
    // the last frame's exposure: the EV100 it rendered at, Auto's target and whether the camera metered (manual 15, "Auto exposure")
    float exposure_ev100 = 15, exposure_target_ev100 = 15;
    bool exposure_auto = false;
    // A tier change without a restart (manual 15, "Changing the tier without a restart"): asked at one frame, drawn from another.
    struct QualityChangeRecord {
        std::string tier;
        std::uint64_t asked_frame = 0, commit_frame = 0;
        std::uint64_t objects_after = 0;  // shader objects and pipelines made in the commit frame and the 30 after it
        std::uint64_t replayed = 0, hidden_objects = 0;  // this change's
        double hidden_ms = 0;
        std::uint32_t textures_rebound = 0;  // bound textures moved to the tier's mip limit before the hidden frame
        std::uint64_t texture_bytes = 0;     // the texture store's level bytes at the commit
        bool replaced = false;  // a later request came before its commit
        core::json::Value keys = core::json::Value(core::json::Object{});  // the registry keys over the tier, under their current names
    };
    std::vector<QualityChangeRecord> quality_changes;
    std::uint32_t camera_cuts = 0;  // RenderStats::camera_cuts of the last frame
    std::int64_t wall_ns = 0;
    int exit_code = 0;
    bool game_quit = false;  // the game ended the run: Application.Quit, a close it did not refuse or a termination signal
    std::string build;       // a built game's identity: product, version, build id, engine, platform
    std::string product;     // the product name the run was filed under
    bool windowed = false;   // the run had a window
    bool fullscreen = false; // resolved fullscreen mode for the run
    int vsync = 1;           // resolved initial vsync count applied for the run
    bool splash = false;     // the splash ran before the first game frame
    std::uint32_t validation_devices = 0;   // --validation: the process's devices that enabled the platform validation layer
    std::uint64_t validation_messages = 0;  // and the warnings and errors it reported over the process
    std::uint64_t splash_held_frames = 0;  // game frames the splash stayed up alone for the game's Application.HoldSplash
    std::uint64_t splash_settle_frames = 0;  // game frames under the splash until one followed a frame that built no shader and no pipeline
    // The game's frames hidden under the splash (manual 26, "Startup"), from its load to the fade's start.
    std::uint64_t hidden_frames = 0;
    std::uint64_t released_frame = 0;  // the game frame that found the game ready (its release, the settle, the hold's time); 0: none
    std::uint64_t logos_frame = 0;     // the first game frame that found the logos run out; 0: none
    bool hidden_audio_paused = false;  // every hidden frame found the game's audio paused
    std::string failure;                   // a startup step failed: why
    bool code_failed = false;  // the failure is the compiler's (Options::code_beside): jage play prints it and exits 2
    bool option_refused = false;  // the failure names a start option the project has no value for: the same in jage play, a built game shows its box
    bool start_refused = false;           // a StartGate BeforeWindow() method called Application.RefuseStart before the window
    bool start_refused_show_box = false;  // whether the refusal asked for the engine's fatal message box
    std::string start_refused_title;
    std::string start_refused_text;
    rhi::DeviceRefusal device_refusal;     // and for a person where no graphics device was made; empty for any other failure
    std::string device_lost;               // the graphics device was lost during the run: why (rhi::Device::lost_reason)
    std::string gpu_pause_line;            // the card stopped answering and drawing waited for it: how often and how long (rhi::pauses_text)
    std::uint64_t images_pending_at_release = 0, image_held_frames = 0;  // UI images pending when the release came, and frames it waited for them
    double image_held_ms = 0, glyph_held_ms = 0;  // wall time the release waited for UI images, and for glyphs and texts drawn waiting
    std::uint64_t ui_released_frame = 0;  // the splash's: the frame after the handover whose UI was whole, the first one shown
    std::vector<std::string> images_pending_names;  // the elements showing them, sorted by name
    std::uint64_t image_decodes_at_release = 0;     // UI image decodes started by the release
    std::uint64_t glyphs_pending_at_release = 0, glyph_held_frames = 0;  // glyphs and rectangles pending when the release came, and frames it waited for them
    std::uint64_t texts_waiting_at_release = 0;  // texts the last paint drew waiting when the release came
    std::uint64_t environment_held_frames = 0;  // frames the release waited for the light of the last one under the cover
    std::uint64_t programs_at_release = 0, program_held_frames = 0;  // programs still in the making at the first shown frame, and frames the cover waited for them
    std::uint64_t programs_made_by_frames = 0;  // shader objects and pipelines a hidden frame made on its own thread and so stood for
    double program_held_ms = 0, programs_late_ms = 0;  // wall time it waited, and from that frame until the last of them was made
    bool program_hold_timed_out = false;  // it waited its longest time: the picture went with programs still in the making
    std::uint64_t prefabs_pending_at_release = 0, prefab_held_frames = 0;  // async prefab binds pending when the release came, and frames it waited for them
    // A hold without a splash (Application.HoldSplash, manual 26, "Startup"): its loading frames, the frame play began at, and whether its time ran out.
    std::uint64_t hold_frames = 0, hold_released_frame = 0;
    bool hold_timed_out = false;
    bool glyph_clock_wall = false;  // glyphs and fallback faces on background jobs: the wall-clock player (manual 13, "Glyph pages")
    std::uint64_t job_workers = 0;  // the job pool's threads, the main one included
    // the first frame somebody sees (not hidden under the splash, not held): its number, its text elements and those waiting for glyphs
    std::uint64_t first_shown_frame = 0, first_shown_texts = 0, first_shown_texts_waiting = 0;
    std::uint64_t first_shown_glyphs = 0;  // glyph quads that frame's screen paint drew
    std::uint64_t first_shown_levels_later = 0;  // meshes that frame drew at their full level, their others still derived
    std::uint64_t texts_whole_frame = 0;   // the first shown frame with every text drawn (0: none)
    std::uint64_t frames_without_light = 0;  // shown frames with the clear colour in the world's place, its first light still in the making
    std::uint64_t prelude_creates_with_data = 0;  // the device's creates with data before play, the load's included (its render gate opens the first frame)
    std::map<std::string, std::uint64_t> prelude_creates;  // the object journal's creates with data before play, by object name
    std::uint64_t glyph_pages_at_load = 0, glyph_pages_unseen = 0, glyph_page_bands = 0;  // glyph pages made at load with data, taken in bands on a frame, band copies
    // the UI's glyph counters over the whole run (ui::GlyphStats): from page sets, on jobs, on the calling thread; face files on jobs and inline
    std::uint64_t glyphs_from_sets = 0, glyphs_on_jobs = 0, glyphs_inline = 0, faces_on_jobs = 0, faces_inline = 0;
    std::uint64_t glyph_page_bytes = 0, glyph_page_face_budget = 0, glyph_page_process_budget = 0, glyphs_refused_budget = 0;
    std::vector<std::pair<std::string, std::uint64_t>> glyph_face_bytes;
    // a wall-clock start without splash or hold: the first frame's faces and glyphs made at load on copies of the screen documents
    std::uint64_t faces_at_load = 0, glyphs_at_load = 0, text_at_load_documents = 0;
    double text_at_load_ms = 0;
    std::uint64_t built_before_ready = 0;  // shader objects and pipelines built by the frame before the ready one
    std::uint64_t splash_resizes = 0;      // resizes the splash's thread was stopped for
    std::uint64_t splash_pictures = 0;     // pictures the splash's thread presented while the game's frames were hidden
    std::int64_t hidden_longest_frame_ns = 0;      // the longest hidden frame
    std::uint64_t hidden_longest_frame_pictures = 0;  // the splash's pictures presented while it ran
    double hidden_waited_ms = 0;                      // wall time between hidden frames with nothing to take
    std::uint64_t pass_held_frames = 0;               // hidden frames the cover stayed for the engine's own passes
    // The loading screen (manual 26, "Loading screen"), from the logos' end to the fade's start.
    bool loading_shown = false;
    std::uint64_t loading_frames = 0;         // frames presented while loading
    std::uint64_t loading_static_frames = 0;  // of them: the picture of the frame before, which then stood for more than 100 ms
    std::int64_t loading_longest_still_ns = 0;  // the longest time one picture stood
    std::string loading_longest_still_words;    // the status line's words then
    std::uint64_t loading_play_frames = 0;    // game frames under a loading screen a scene load asked for
    std::uint64_t loading_status_lines = 0;   // status lines drawn
    std::vector<std::string> loading_engine_steps;  // the engine's step words as the load went through them, drawn or not
    std::uint64_t objects_shaders = 0, objects_warm = 0;  // shader objects and pipelines the renderer's start and the warm-up built
    std::uint64_t warm_frames = 0;                        // frames the warm-up drew
    std::uint64_t warm_placed = 0;                        // transforms composed before its first frame
    std::uint64_t listed_pipelines = 0, replayed_pipelines = 0;  // pipelines of the game's list, and those of them the loader made again
    std::uint64_t glyph_user_start = 0, glyph_user_records = 0;  // the per-user glyph list read at load: its last start's number and its records
    std::uint64_t glyphs_drawn = 0;  // the glyphs the UI drew this start, written to --glyph-list
    std::uint64_t glyphs_on_demand = 0;  // those of them no page set held, recorded in the per-user list
    std::uint64_t skipped_pipelines = 0;  // listed pipelines the start had already made before the replay, which it left out
    std::string listed_tier;              // the quality tier those lists are of
    std::uint64_t replay_pauses = 0;      // times the replay beside play stood back for pipelines play asked for
    std::uint64_t replay_lanes = 0;       // the most pipelines of the list made at once beside play
    std::uint64_t other_tier_pipelines = 0;  // made beside play after the first tier's list: another tier was asked for, or a check could still lower it
    std::uint64_t unmade_pipelines = 0;   // listed pipelines the replay tried and could not make: no shader in the pack or the cache, or refused
    std::uint64_t left_pipelines = 0;     // listed pipelines a software device left to the frames that draw with them
    std::uint64_t kept_pipelines = 0;     // pipelines the replay made that no create took, when the run ended (Device::kept_ahead)
    // Shader objects and pipelines made until the first game frame (manual 26, "Startup report"): from source or a compiled library, and the time in them.
    std::uint64_t shaders_from_source = 0, shaders_from_library = 0, pipelines_made = 0;
    std::int64_t shader_ns = 0, pipeline_ns = 0;
    std::int64_t replay_ns = 0;  // the replay of the pipeline list, wall time
    bool assets_opened_beside = false;  // the host's asset database opened on its own thread beside the device and the renderer (manual 26, "Startup")
    std::uint64_t asset_lists_read = 0;  // asset manifests and index files the run parsed until the first game frame
    std::uint64_t manifests_read = 0;    // reads of a built game's manifest.json in this process until then
    // the project's derivation cache in this run (manual 10, "What a project uses"); `counted`: the run could write it
    struct DerivedUse {
        bool counted = false;
        std::uint64_t made = 0, thrown_before = 0, used = 0, used_bytes = 0, kept_bytes = 0, limit = 0;
        double made_ms = 0;
    } derived;
    bool replay_in_play = false;  // the list was made on its own thread after play began, not by the loader (manual 26, "Prewarm")
    // The device's pipeline cache until the first game frame (rhi::PipelineCacheStats; manual 08, "One pipeline cache for every game").
    std::string pipeline_cache;  // the shared folder
    std::uint32_t pipeline_archives = 0, pipeline_archives_ignored = 0, pipeline_archive_keys = 0, pipeline_hits = 0, pipeline_misses = 0;
    std::uint64_t objects_late = 0;           // and those built from the fade's start to the end of the second after it
    std::uint64_t late_first_frame = 0;       // the first shown frame that found such an object built; 0: none
    std::vector<LateObject> late;  // first journal of unexpected builds in the warning window
    std::map<std::string, std::uint64_t> late_counts, intended_streaming;
    std::uint64_t fade_restarts = 0;  // scene loads with the loading screen that held the start's fade again
    std::uint64_t fade_held_frames = 0;   // game frames under such a hold
    std::uint64_t fade_environment_bake_frames = 0;  // frames of the fade that recorded an environment bake: a change under the cover bakes at once there
    double fade_largest_weight_step = 0;  // the largest change of the scene's weight between two frames of the start's fade
    std::uint64_t fade_frames = 0, after_fade_frames = 0;  // the frames of the fade and of the second after it (a fixed-rate run: of its simulated second)
    std::int64_t fade_longest_frame_ns = 0, after_fade_longest_frame_ns = 0;  // the longest of them, start to start
    std::uint64_t stood_frames = 0;  // the start's frames that stood, up to play's first
    std::vector<StoodFrame> stood;   // the longest 32 of them, in the frames' order
    // Play (manual 26, "Builds in play"): the frames after the start, what they built and the ones that took long while building.
    std::uint64_t play_frames = 0, play_built_objects = 0, play_built_on_frame = 0, play_build_frames = 0, play_hitches = 0;
    std::int64_t play_longest_frame_ns = 0;
    std::uint64_t play_longest_frame = 0;  // which frame of play, from 1, took play_longest_frame_ns
    double play_frame_budget_ms = 1000.0 / 60.0;
    std::uint64_t play_frames_over_budget = 0;
    std::uint64_t play_mips_built = 0, play_mips_built_runtime = 0;
    std::uint64_t play_mips_asset_bind = 0, play_mips_derivation = 0, play_mips_terrain = 0, play_mips_water = 0, play_mips_other = 0;
    std::uint64_t play_textures_derived = 0, play_textures_decoded = 0;
    std::uint64_t play_prefab_binds_async = 0, play_prefab_upload_frames = 0, play_prefab_hurries = 0;
    std::uint64_t play_first_frame = 0;         // the run's frame number (as gpu_wait_frames counts) of play's frame 1
    std::uint64_t play_prefab_shown_frame = 0;  // the frame of play (as longest_frame counts) whose upload step ended play's first async prefab group; 0: none
    std::uint64_t play_impostors_bound = 0, play_impostors_made = 0, play_impostors_left = 0;  // drawn, baked or captured beside the frames, not made at the end
    double play_prefab_hurry_ms = 0;
    std::uint64_t play_prefab_prepared_peak_bytes = 0;
    std::uint64_t screen_prefab_held_frames = 0;  // frames loading screens in play stayed up for async prefab binds after their loads
    std::uint64_t screen_environment_held_frames = 0;  // and for the switch of a spread environment bake their last frames began
    std::string_view play_upscaler = "none";
    std::uint32_t play_store_waiting_peak = 0;   // the most entering instance records one frame of play held back for the store's upload budget
    std::uint64_t play_store_waiting_frames = 0;  // frames of play in which entering records waited for that budget
    std::uint32_t play_environment_bake_frames = 0;     // frames of play that recorded an environment bake or a part of a spread one
    std::uint64_t play_environment_bake_work_peak = 0;  // the most one of them recorded (renderer::kEnvironmentFrameWork bounds a spread bake's)
    std::uint64_t play_environment_bake_work_budget = 0;  // renderer::kEnvironmentFrameWork, what a frame of a spread bake may record
    std::uint32_t play_environment_bakes = 0;           // the bakes those frames began
    std::uint64_t play_worker_jobs = 0;  // pipelines and stages frames of play handed the renderer's worker, made or not by the run's end
    std::uint64_t play_worker_jobs_unfinished = 0;  // the worker's jobs not finished at the run's end; a pipeline taken from the loader's replay is finished
    std::uint64_t play_rebound_assets = 0;  // assets the renderer bound at a frame start of play: an entity drew them before anything bound them off the frame
    std::uint64_t play_awaited_assets = 0;        // ids a MeshRenderer named unbound in play, bound off the frame while its row waited
    std::uint64_t play_awaited_frames_peak = 0;   // the most frames one of them waited
    std::uint64_t play_bound_ahead_bytes = 0;     // bytes Assets.Bind bound ahead of their first use in play
    std::vector<LateObject> play_built;  // the first kMaxPlayBuilt of them
    std::uint64_t play_gpu_waits = 0, play_creates_with_data = 0;  // FrameStats::gpu_waits and creates_with_data over the frames of play
    std::uint64_t play_ui_images_uploaded = 0;  // UiImageStats::images_uploaded over the frames of play
    std::uint64_t play_ui_image_copies = 0, play_ui_image_repaints_skipped = 0;  // in-place copies of repainted runtime images in play
    std::uint64_t ui_image_copy_bytes_per_frame = 0, ui_image_staging_bytes = 0;  // the profile's bounds of those copies
    // the UI's glyphs over the frames of play (ui::GlyphStats): rasterised and font files read on the frame thread, and on background jobs
    std::uint64_t play_glyphs_rasterised_on_frame = 0, play_font_files_read_on_frame = 0, play_glyphs_rasterised_on_jobs = 0, play_font_files_read_on_jobs = 0;
    // a picture's settle in play (a screenshot, a photo, a recording's frame) rasterises and reads on purpose: counted apart, as readback_waits are
    std::uint64_t play_picture_glyphs_rasterised = 0, play_picture_font_files_read = 0;
    // frames of play whose screen had a text waiting for glyphs or a face, and the first and last of them
    std::uint64_t play_text_wait_frames = 0, play_text_wait_first = 0, play_text_wait_last = 0;
    std::uint64_t screen_glyph_held_frames = 0;  // frames loading screens in play stayed up for glyphs after their loads
    double screen_glyph_held_ms = 0, screen_image_held_ms = 0;  // wall time loading screens in play stayed up for glyphs, and for UI images
    // the device's creates with data over the run (Device::upload_stats) and the texture store's staging pool (staging_stats)
    std::uint64_t upload_batches = 0, upload_in_flight_peak = 0, upload_cap_waits = 0, upload_creates = 0, upload_dropped = 0, store_staging_peak = 0, store_staging_waits = 0, store_staging_uploads = 0;
    std::uint64_t play_readback_waits = 0;
    std::uint64_t screen_image_held_frames = 0;  // frames loading screens in play stayed up for UI images after their loads  // the GPU waits of play frames' own readbacks (captures, photos), counted apart from gpu_waits
    std::vector<std::pair<std::uint64_t, std::uint32_t>> play_gpu_wait_frames;  // frame and waits of each frame of play with any, the first 64
    std::uint64_t pack_misses = 0;       // requests the build's shader pack did not answer (shaders::cache_misses)
    std::uint64_t clips_derived_at_load = 0;  // audio clips a load decoded and encoded (audio::clips_derived_at_load)
    std::uint64_t threaded_pipelines = 0, threaded_pipelines_late = 0;  // made on the renderer's worker, and of them after their frame's wait
    std::uint64_t threaded_stages = 0;  // material program variants whose stages the renderer's worker made
    std::uint64_t switched_pipelines = 0;  // made behind the splash in the forms a material reaches by a value (emission, alpha clip)
    std::vector<StartupEvent> startup;  // the start's marks in the order of their times
    core::json::Value verification;     // a built game's check counters by mark (manual 28, "Verified as read")
    bool window_known = false;          // `window` is what the window system said of the game window: at its first input, then as the log's window state line
    platform::WindowState window;
    std::optional<platform::SafeArea> simulated_safe_area;  // --safe-insets: the safe area the run gave Screen.SafeArea
    // the game window's drawable when it was shown or the offscreen target, its pixels per point and the run's drawable scale (manual 26, "High DPI and captures")
    std::uint32_t drawable_width = 0, drawable_height = 0;
    float drawable_pixels_per_point = 0, drawable_scale = 1;
    double screen_scale = 0, screen_native_scale = 0;  // iOS: the window screen's UIScreen scale and nativeScale; 0 elsewhere
    std::uint32_t occlusion_tested = 0, occlusion_culled = 0;  // entries in the last available camera counts
    std::uint64_t occlusion_tested_triangles = 0, occlusion_culled_triangles = 0;
    std::string frame_summary_line;     // --frame-summary: the line printed after the played line, empty without the option
    std::string frame_rate_line;        // a policy other than display: its line, after the frame summary's
    std::string pass_summary_lines;     // --pass-times -: the lines printed after the frame summary, each ending in a newline
    core::json::Value long_frames;
    core::json::Array view_work;
    core::json::Value frame_summary;    // --frame-summary: the same numbers as an object for --json, null without the option
    // the device's live drawables and the machine's shared events after the first game frame and when the run ended (manual 08, "Shared events and drawables")
    std::uint32_t drawables_first = 0, drawables_last = 0, system_shared_events_first = 0, system_shared_events_last = 0;
    std::string presented_world;        // the world presented on the last frame ("host", session name, or "custom")
    std::uint64_t presented_step = 0;   // the simulation step the last frame drew that world at
    core::FrameLoadWaits load_waits;  // the frame and render threads' waits for loading; none but in a run on a fixed clock
    StreamingReport streaming;
};

// An embedded host's owner (manual 26, "The host"): its device, its render gate, the bound window and the world to present.
// A streamed world's start in an embedded host that never waits: the first step holds until the ground around the start is in (manual 26).
enum class StreamStage : std::uint8_t { Reading, Opening, Ground, Running };  // its files, on a thread of their own; terrain and vegetation; the chunks
struct StreamStart {  // a change of the presented world goes through Opening and Ground again; a joined world's own body waits then, never its clock
    StreamStage stage = StreamStage::Running;
    std::uint32_t active = 0, needed = 0;   // chunks of the ground around the start
    std::string missing{};                  // nothing moves any more and these chunks under a source are not there
};

// What an embedded run makes on the device besides its renderer: the programs that present, scale and copy a picture and the script UI's canvases.
// `make` runs on the renderer's start thread (RendererStart::also); without one each is made at its first use.
struct FirstPicture {
    std::shared_ptr<scripting::bindings::UiCanvases> canvases;
    void make(renderer::Renderer& renderer, rhi::Device& device);
};

struct EmbedDesc {
    rhi::Device* device = nullptr;             // the owner's; the host never begins or ends a frame of the owner's and never destroys the device
    // The owner's render gate, often, under bindings::lock_services from any thread that calls a service: a device frame is open on return
    void (*open_frame)(void* user) = nullptr;
    void* user = nullptr;
    platform::WindowId window = 0;             // the window whose events and size the services bind (0: none)
    ecs::World* world = nullptr;
    sim::Simulation* sim = nullptr;            // null: nobody steps the world, time is 0
    std::string_view project;
    const scene::Document* document = nullptr; // whose assets bind; null: none
    std::span<const std::shared_ptr<scene::Document>> persistent;  // the persistent scenes beside it in the world, whose assets bind too
    bool waits = false;                        // the owner runs no frame loop: a streamed world is waited for, as a command that asks for it expects
    bool playing = false;                      // Application.isPlaying; isEditor answers true (bindings::set_host(true, playing))
    renderer::RendererStart* renderer = nullptr;  // made beside the owner's frames, read during embed only; null or for other shader settings: made in the call
    FirstPicture* picture = nullptr;           // made with `renderer`, taken during embed; null: the first picture makes it
    renderer::QualitySettings* quality = nullptr;  // the owner's, which game code asked before this host and keeps after it; null: the host's own
};

// Whether this build has the development annotation overlay (JAGE_PLAYER_ANNOTATE_OVERLAY).
[[nodiscard]] bool annotate_overlay_built() noexcept;

// For a world opened as a scene with no client stream. Count on the loader, check the game's own loads before reporting.
struct WorldChunks {
    std::string scene;
    std::size_t count = 0;
    [[nodiscard]] std::string warning(ecs::World& world, bool headless = false) const;
};
[[nodiscard]] WorldChunks world_chunks(const scene::Project& project, std::string_view name);

// The world a run streams: the option, else the project's streaming.client.world; empty: none.
[[nodiscard]] std::string streamed_world(const scene::Project& project, std::string_view option);

class Host {
public:
    explicit Host(Options options);
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    // Standalone: read the project and settings; frame() advances the load. False with `error` if the project fails.
    [[nodiscard]] bool start(std::string& error);
    // Attached: the owner steps `world` (made from `document`, whose assets bind) and polls the platform, presenting into this host's window; pipelines are made in the frame that asks.
    [[nodiscard]] bool attach(ecs::World& world, sim::Simulation& sim, std::string_view project, const scene::Document* document, std::string& error);
    // Embedded: draws into a texture on the owner's device inside the owner's device frame; no window, no device of its own.
    [[nodiscard]] bool embed(const EmbedDesc& desc, std::string& error);
    // Embedded: presents `world` from the next frame on; a world made from the same scene binds no asset again.
    [[nodiscard]] bool retarget(ecs::World& world, sim::Simulation* sim, const scene::Document* document, bool playing, std::string& error,
                                std::span<const std::shared_ptr<scene::Document>> persistent = {});
    void release_world() noexcept;                  // no world: the frame is black with the screen panels
    // Embedded: binds what `document` names into this host's renderer; the streamer brings its assets, its effects too without `effects_now`.
    [[nodiscard]] bool bind_document(scene::Project& project, assets::Database& db, const scene::Document& document, std::string& error, bool effects_now = false);
    void set_stream_world(std::string_view name);   // before retarget: the world a played world streams; empty: the project's setting
    // Embedded, before the owner steps a played world, first after the game's code loaded: its chunks follow the sources. False: one did not load.
    [[nodiscard]] bool step_streaming(std::string& error);
    [[nodiscard]] StreamStart stream_start() const;
    [[nodiscard]] bool start_drawn() const;  // the chunks around the start are drawn, not their colliders alone in the world
    void end_stream();                              // embedded: the presented world goes on without its chunks, until the next retarget
    void start_anyway();                            // the first step, or the world presented now, no longer waits for the ground
    void set_change_asks(bool asks);                // a change of the presented world is shown to someone who can say so
    [[nodiscard]] bool streaming_settled() const;  // every chunk the sources ask for is in the world, or no world streams
    // After it: the owner holds the played world's simulation while this is true, its frames go on; the first rings' share that is in.
    [[nodiscard]] bool stream_loading() const noexcept;
    [[nodiscard]] float stream_progress() const noexcept;
    void set_window(platform::WindowId window);
    void resize(std::uint32_t width, std::uint32_t height, float dpi_scale);
    // Outside the owner's device frame: annotation requests and a tier change's hidden frame, drawn in device frames of the host's own,
    // waiting for the GPU; inside one (a gate call opened it since the owner's last end_frame) it holds them with one Warning.
    void pump();
    void upload_without_picture();  // embedded: one upload step in the owner's frame while the view is hidden
    void rest() noexcept;                           // embedded, between two frames: nobody sees the target, so it and the renderer's targets go until the next present_in_frame
    void present_in_frame(float dt, bool whole_step = false);  // the owner can pause a group of worlds without pausing their clocks
    void release_idle_transients() noexcept;        // drops unused frame-heap transients once an embedded view settles
    // Real time the automatic exposure of an embedded host's Edit Mode picture adapts over; below 0 it is taken at once. `since`: that time when the picture last changed.
    void set_exposure_seconds(double seconds, double since = 0) noexcept;
    // Where an embedded host's exposure begins at that place; `holds`: until it is metered the target keeps its picture, and is invalid without one.
    void set_exposure_start(const renderer::MeteredExposure& known, bool holds) noexcept;
    [[nodiscard]] bool exposure_waits() const noexcept;  // the last frame's exposure started again and has no whole picture's metering yet
    // on: nobody sees an embedded host's frames yet, so several threads compile and an upload step takes up to 8 ms (manual 14, "First frame")
    void set_picture_waits(bool on);
    // on: an embedded host draws a surface whose program is in the making in a plain one, if its renderer has them (Renderer::make_stand_in_surfaces)
    void set_stand_in_surfaces(bool on);
    // on: a window shows an embedded host's frames, so none waits for a bake's ambient probe or a reflection probe's capture (manual 15, "The ambient probe beside the frames", "Captures beside the frames")
    void set_environment_beside(bool on);
    // Read after every present_in_frame: a resize makes a new texture; sampled from the first present on, in ShaderRead.
    [[nodiscard]] rhi::TextureHandle target() const noexcept;
    [[nodiscard]] renderer::Renderer* renderer() noexcept;  // an embedded host's, for its owner's counters and features
    [[nodiscard]] bool stencil_pending() const noexcept;    // the stencil scan of an embedded host or a loose project's player has not answered yet, or its frames still draw without the answer
    [[nodiscard]] bool mirrored_scan_pending() const noexcept;  // the project's scan for mirrored materials has not answered yet
    [[nodiscard]] std::size_t prefabs_pending() const;      // async prefab groups waiting on the streamer to bind and commit
    [[nodiscard]] std::size_t assets_pending() const;       // awaited or ahead-bound assets waiting on the streamer
    [[nodiscard]] std::string pending_names() const;        // those prefabs and assets, the first eight
    [[nodiscard]] std::string late_chunks() const;          // the chunks due in the presented world and not in, the first four
    // An embedded host's streamer reads the project's index again: a new asset loads, a changed one binds again where it was bound.
    [[nodiscard]] bool refresh_streamed_assets(std::string& error);
    [[nodiscard]] bool index_under_way() const;  // an embedded host's streamer opens the index of that call: a coming frame takes it
    // Of an embedded host's changed assets: those bound in the place of what they had bound so far, and those still drawn as before.
    struct ReplacedAssets { std::uint64_t replaced = 0; std::uint32_t replacing = 0; };
    [[nodiscard]] ReplacedAssets replaced_assets() const;
    // A tier, or "key=value" over the running tier, asked for as a game's Quality.SetTier asks: drawn from the frame after its warm-up.
    void request_quality(std::string_view spec);
    // The newest frame GPU span the graph resolved (Options::gpu_frame_times), frames in flight back; 0 before one.
    [[nodiscard]] double last_gpu_frame_ms() const noexcept;
    // The wait_for value the host's present graph last encoded on `waiting` for `signaling`, 0 when none.
    [[nodiscard]] std::uint64_t last_graph_waited(rhi::QueueType waiting, rhi::QueueType signaling) const noexcept;
    // One startup step or game frame, without pacing; starts an unstarted host. False at the end; errors in report().failure.
    bool frame();
    // Attached: the presentation half of a frame, after the owner stepped the world and ran the services frame.
    void present(float dt);
    // An event of this host's window; standalone hosts poll their own.
    void handle_event(const platform::Event& e);
    // The native caller's loop: startup steps and game frames with pacing, then the exit code.
    int run();
    // Reads back the next presented frame; after it, `captured` holds it as RGBA8 rows top-down.
    void capture_next_frame() noexcept;
    [[nodiscard]] bool captured(std::vector<std::uint8_t>& rgba, std::uint32_t& width, std::uint32_t& height);
    [[nodiscard]] bool captured_splash() const noexcept;  // that frame was hidden behind the splash: the picture is the splash's
    // Live pooled and in-flight asynchronous readback buffers held by this host across every RHI backend.
    [[nodiscard]] std::uint32_t async_capture_buffer_count() const noexcept;
    void set_glyph_clock_wall(bool on) noexcept;
    [[nodiscard]] platform::WindowId window() const noexcept;
    [[nodiscard]] bool closed() const noexcept;  // the user closed the window or quit
    [[nodiscard]] const Report& report() const noexcept JAGE_LIFETIMEBOUND;
    // The world this host presents on the current frame (override, else first joined client world with an active camera, else host world).
    [[nodiscard]] ecs::World* presented_world() const noexcept;
    // True while this host's development annotation overlay is open and holding simulation.
    [[nodiscard]] bool annotate_overlay_open() const noexcept;
    // The draft's pins in its picture's unit square (u, v), in the order placed, also while the overlay is closed; empty without one.
    [[nodiscard]] std::vector<std::array<float, 2>> annotate_draft_pins() const;
    // A draft with marks outlives its host: the owner takes it before the host ends and hands it to the next one.
    [[nodiscard]] std::shared_ptr<annotate::KeptDraft> take_annotate_draft();
    void give_annotate_draft(std::shared_ptr<annotate::KeptDraft> draft);
    // DraftCopy::keeper of the draft, null without one; it may outlive the host.
    [[nodiscard]] std::function<std::string()> annotate_draft_keeper(std::uint64_t& state);
    bool discard_annotate_draft();  // false without one
    // The pointer's shape over the open overlay, the arrow without one.
    [[nodiscard]] platform::CursorShape annotate_cursor() const noexcept;
    // Invoked on the host thread after a development annotation package is saved.
    void set_on_annotate_saved(std::function<void(const std::string&)> cb);

private:
    friend void detail::attach_bench(Host&, core::BenchSession*) noexcept;
    friend bool detail::recapture_settled(const Host&) noexcept;
    friend bool detail::recapture_capture_frame(Host&, bool, std::vector<std::uint8_t>&, std::uint32_t&, std::uint32_t&, annotate::Telemetry&, std::string&);
    friend bool detail::recapture_pick_3d(Host&, float, float, annotate::Pick3D&);
    friend annotate::WorldInfo detail::recapture_world_info(const Host&);
    friend annotate::CameraPose detail::recapture_effective_camera(const Host&);
    friend std::string detail::recapture_backend_name(const Host&);
    friend std::string detail::recapture_quality_tier(const Host&);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Decided engine-owned memory budget for an engine tier and framebuffer size (manual 26, "Memory budget").
// What a process holds that the engine does not own: mapped code, the language runtime, the driver's own heap and the window's buffers.
inline constexpr std::uint64_t kSystemShareBytes = std::uint64_t{128} << 20;
struct MemoryBudget {
    std::uint64_t fixed = 0;          // base fixed bytes
    std::uint64_t per_pixel = 0;      // bytes per pixel
    std::uint64_t clipmap_adder = 0;  // per-tier dynamic-GI clipmap adder when dynamic_gi is true
    std::uint64_t total = 0;          // fixed + clipmap_adder + per_pixel * width * height
    std::uint64_t footprint = 0;      // total + kSystemShareBytes: what the whole process may cost the system
};
// Fixed dynamic-GI clipmap adder for an engine tier, zero for an unknown tier.
[[nodiscard]] std::uint64_t clipmap_budget_bytes(std::string_view tier) noexcept;
// Deck uses the low budget. An unknown tier returns total == 0.
[[nodiscard]] MemoryBudget memory_budget(std::string_view tier, std::uint32_t width, std::uint32_t height, bool dynamic_gi = false) noexcept;

// The project's game code, project.json "player": "assemblies" and "modules", as paths below the project folder.
struct GameCode {
    std::vector<std::string> assemblies, modules;
};
[[nodiscard]] GameCode project_game_code(std::string_view project);
// The name a project's game files its saves, preferences and cache under: player.product_name, else the project's name.
[[nodiscard]] std::string game_name(const scene::Project& project);
[[nodiscard]] GameCode project_game_code(const scene::Project& project);  // reads no file
// The game's code of a project that names its assemblies (player.assemblies), for the protocol version: before they load (manual 27).
void set_named_code(std::string_view project);
// Its two halves: the project's sources hashed, on any thread, and their hash set as the running code.
struct NamedCode {
    bool hashed = false;
    std::string hash, why;
};
[[nodiscard]] NamedCode read_named_code(std::string_view project);
void set_named_code(const NamedCode& code);

// Whether the fatal exit may show its native box: an interactive run, outside batch mode (--batch-mode, JAGE_BATCH=1) and CI, with a display.
[[nodiscard]] bool fatal_box_allowed(bool interactive);
// The fatal exit (English and German, code, log path) to stderr and the log; a native box only where fatal_box_allowed says so. `log` empty: the player's log.
int fatal_exit(std::string_view what, std::string_view detail, int code, bool interactive, std::string_view log = {});
// The fatal exit of a start without a graphics device: what the computer has, what the game needs and what helps, in English and German, and `detail` as the last line.
int fatal_no_device(const rhi::DeviceRefusal& refusal, std::string_view detail, int code, bool interactive, std::string_view log = {});
// The same exit for a run that ended after its start ("stopped" instead of "could not start").
int fatal_stop(std::string_view what, std::string_view detail, int code, bool interactive, std::string_view log = {});
// What `jage play` and a built player run: start, frames, the screenshot, the fatal path when the start fails.
int run(const Options& options, Report* report = nullptr);
// A built player's options: player.json beside the executable, paths relative to it, then the command line's overrides.
[[nodiscard]] bool built_player_options(int argc, char** argv, Options& out, std::string& error);
// The player log (<persistent data path>/player.log, a macOS bundle's ~/Library/Logs/<name>/<role folder>/player.log) of this process.
[[nodiscard]] std::string log_path();
// A game started from its application bundle on macOS or iOS logs below ~/Library/Logs/<name>; empty for every other start.
[[nodiscard]] std::string bundle_log_base();
// The previous run's log beside it (player-prev.log).
[[nodiscard]] std::string previous_log_path();
// Keeps the log at `path` as `previous` (an older previous one goes); true when there was a log to keep.
[[nodiscard]] bool keep_previous_log(std::string_view path, std::string_view previous);
// Whether a start by another program (Android's intent jage.args) may pass arguments: the trusted manifest key is the development key.
[[nodiscard]] bool accepts_intent_arguments(std::string_view trusted_manifest_key);
// Sets the world the player presents each frame; nullptr or world destruction clears the override back to automatic selection.
void present_world(ecs::World* world) noexcept;
// The world the active player host currently presents (override, else connected client with active screen camera, else host); nullptr when none.
[[nodiscard]] ecs::World* presented_world() noexcept;
// The world a game that runs in `host` shows, with or without a host that draws it: the one present_world() set, else a joined client's with an
// active screen camera, else `host`. `shown` is the last one's id: a client that changes its connection stays it.
[[nodiscard]] ecs::World& shown_world(ecs::World& host, std::uint64_t shown);
// The films of the world the active host presents go on by `seconds` (GameFrame::services, once a frame).
void advance_movies(double seconds);
// The jage program's main, for its own command `play` alone: a shader census ends the process and leaves its device to the system.
void set_play_ends_process() noexcept;
// A built player's main: player.json, the command line, the run. A NativeAOT or static game passes its entry and exit.
int main_entry(int argc, char** argv, std::string_view static_name = {}, JageModuleEntryFn entry = nullptr, JageModuleExitFn exit = nullptr, JageStartGateFn start_gate = nullptr);

}  // namespace jage::player
