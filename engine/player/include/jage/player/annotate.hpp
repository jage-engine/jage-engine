#pragma once
#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/player/annotate_pose.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/scripting/bindings.hpp"

namespace jage::assets { class Database; class Manifest; }
namespace jage::ecs { class World; }
namespace jage::renderer { class Renderer; }
namespace jage::scene { class SceneManager; }
namespace jage::streaming { class WorldIndex; class Residency; }

namespace jage::player::annotate {

inline constexpr std::uint32_t kFormatVersion = 1;
inline constexpr std::size_t kMaxStrokes = 256;
inline constexpr std::size_t kMaxFreehandPoints = 4096;
inline constexpr std::size_t kMaxPins = 64;
inline constexpr std::size_t kMaxTextBytes = 8192;
inline constexpr std::size_t kMaxDiagnostics = 64;
inline constexpr std::size_t kMaxPassTimes = 256;

struct ChunkInfo {
    std::uint32_t unit = 0;
    std::uint32_t chunk = 0;
    std::uint32_t layer = 0;
    std::string name;
    std::optional<std::int32_t> cx;
    std::optional<std::int32_t> cz;
    std::string state;
};

struct Pick3D {
    bool hit = false;
    std::string source;  // "physics", "mesh", "terrain", or "editor_id"
    std::string entity_stable_id;
    std::string entity_name;
    std::string scene;
    std::string asset_path;
    std::string subasset;
    std::string material_path;
    std::string shader;
    std::string shader_graph;
    std::optional<ChunkInfo> chunk;
    std::array<float, 3> world_pos = {0, 0, 0};
    std::array<float, 3> world_normal = {0, 1, 0};
    float distance = 0;
};

struct PickUI {
    bool hit = false;
    std::string document;
    float sorting_order = 0;
    std::uint64_t element_id = 0;
    std::string element_name;
    std::string element_type;
    std::string selector;
    std::vector<std::string> classes;
    std::vector<std::pair<std::string, std::string>> tokens;
    std::string loc_term;
    std::string text;
    std::array<float, 4> bounds_px = {0, 0, 0, 0};
};

struct Stroke {
    std::string kind;  // "arrow", "rect", "freehand"
    std::string color = "#ff4d4d";
    float width = 3.0f;
    std::array<float, 2> from = {0, 0};
    std::array<float, 2> to = {0, 0};
    std::array<float, 2> min_pt = {0, 0};
    std::array<float, 2> max_pt = {0, 0};
    std::vector<std::array<float, 2>> points;
    std::optional<Pick3D> pick_3d;
    std::optional<PickUI> pick_ui;
    std::string note;
};

struct Pin {
    std::uint32_t number = 1;
    std::array<float, 2> position = {0, 0};
    std::array<std::int32_t, 2> pixel = {0, 0};
    std::string color = "#ff4d4d";
    std::string note;
    std::optional<Pick3D> pick_3d;
    std::optional<PickUI> pick_ui;
};

struct WorldInfo {
    std::string scene;
    std::vector<std::string> scenes;
    std::string streamed_world;
    std::vector<ChunkInfo> active_chunks;
    std::optional<std::array<double, 3>> floating_origin_ecef;
};

struct EnvironmentInfo {
    std::string engine_version;
    std::string engine_commit;
    std::string project_commit;
    std::optional<bool> project_dirty;
    std::string game_build;
    std::string profile;
    std::string quality_tier;
    std::string backend;
    std::uint64_t frame = 0;
    std::uint64_t sim_step = 0;
};

struct PassTimeEntry {
    std::string name;
    double gpu_us = 0.0;
};

struct DiagnosticEntry {
    std::string severity;
    std::string subsystem;
    std::string message;
    std::uint32_t count = 1;
};

struct Telemetry {
    double gpu_frame_ms = 0.0;
    std::vector<PassTimeEntry> pass_times_us;
    std::vector<DiagnosticEntry> diagnostics;
};

struct FilesInfo {
    std::string raw = "raw.png";
    std::string annotated = "annotated.png";
    std::string clip;
    std::string after;
    std::string animation;  // a figure's last seconds, kAnimationFile when the editor captured a running play
};

struct ImageInfo {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    float dpi_scale = 1.0f;
    std::string raw_sha256;
    std::string annotated_sha256;
};

struct Annotation {
    std::string id;
    std::string project_id;
    std::string source = "player";  // "player", "editor", "cli"
    std::string status = "inbox";   // "inbox", "attached", "promoted"
    std::string item_id;
    std::string category = "look";
    std::string summary;
    std::string created_utc;
    FilesInfo files;
    ImageInfo image;
    CameraPose camera;
    WorldInfo world;
    EnvironmentInfo environment;
    std::vector<Stroke> strokes;
    std::vector<Pin> pins;
    Telemetry telemetry;
};

struct Latest {
    std::string id;
    std::string project_id;
    std::string package_rel;
    std::string annotation_rel;
    std::string raw_rel;
    std::string annotated_rel;
    std::string category;
    std::string summary;
    std::string item_id;
    std::string shared_utc;
};

struct InboxEntry {
    std::string origin;  // "project" or "packaged"
    std::string root;
    std::string package_dir;
    Annotation annotation;
};

struct ImportedPackage {
    std::string source_id;
    std::string id;
    std::string package_dir;
    bool source_kept = false;  // copied: the MCP call may only read the source, which stays as it was
};

struct SkippedPackage {
    std::string path;
    std::string reason;
};

struct ImportResult {
    std::vector<ImportedPackage> imported;
    std::vector<SkippedPackage> skipped;
};

// Bounded ring of recent Warning/Error diagnostics installed only in development runs.
class DiagnosticsRing {
public:
    DiagnosticsRing();
    explicit DiagnosticsRing(std::string_view project_folder);
    void record(core::Severity severity, std::string_view subsystem, std::string_view message);
    [[nodiscard]] std::vector<DiagnosticEntry> snapshot() const;
    void clear();

private:
    mutable std::mutex mutex_;
    std::deque<DiagnosticEntry> entries_;
    std::vector<std::pair<std::string, std::string_view>> roots_;
    [[nodiscard]] std::string redact(std::string_view text) const;
};

// Global active diagnostics ring pointer installed by LogScope in development player runs.
void set_active_diagnostics_ring(DiagnosticsRing* ring) noexcept;
[[nodiscard]] DiagnosticsRing* active_diagnostics_ring() noexcept;

// Validation & path helpers.
[[nodiscard]] bool valid_id(std::string_view id) noexcept;
[[nodiscard]] bool valid_category(std::string_view category) noexcept;
[[nodiscard]] bool valid_source(std::string_view source) noexcept;
[[nodiscard]] bool valid_status(std::string_view status) noexcept;
[[nodiscard]] bool stays_below_relative(std::string_view rel) noexcept;
[[nodiscard]] std::string project_id_slug(std::string_view name);
[[nodiscard]] std::string project_root(std::string_view project_folder);
// The packaged build's annotations in the user's data, formed and not made. Empty with `why`: the product name (or the project's) is no plain
// folder name, or this thread serves an MCP call that no --allow or --allow-read lets read there.
[[nodiscard]] std::string packaged_root_for_project(std::string_view project_folder, std::string* why = nullptr);
[[nodiscard]] std::string read_project_git_commit(std::string_view project_folder);
[[nodiscard]] double clean_number(double v) noexcept;
[[nodiscard]] inline double clean_number(float v) noexcept { return clean_number(static_cast<double>(v)); }
[[nodiscard]] PickUI pick_ui_from_binding(const scripting::bindings::UiPickInfo& info);

// Canonical JSON serialization, parsing, and deterministic ID derivation.
[[nodiscard]] core::json::Value to_json(const Annotation& a);
[[nodiscard]] bool from_json(const core::json::Value& v, Annotation& out, std::string& error);
[[nodiscard]] core::json::Value to_json(const Latest& latest);
[[nodiscard]] bool from_json(const core::json::Value& v, Latest& out, std::string& error);
[[nodiscard]] std::string derive_annotation_id(const Annotation& a);
[[nodiscard]] std::string choose_unused_inbox_id(std::string_view annotations_root, std::string_view base_id);

// What the program puts into a package beside the pictures, asked on the thread that writes it. The editor sets one for the figures of a play;
// a built game has none.
inline constexpr std::string_view kAnimationFile = "figure.animrewind";
using PackageCompanion = std::vector<std::uint8_t> (*)();  // the bytes of kAnimationFile, none for an annotation without it
void set_package_companion(PackageCompanion companion) noexcept;

// Store I/O: atomic writes, dual-inbox listing, safe fixed-file import, latest.json.
[[nodiscard]] bool write_annotation(std::string_view annotations_root, Annotation& a, std::span<const std::uint8_t> raw_png,
                                    std::span<const std::uint8_t> annotated_png, std::string& package_dir_out, std::string& error,
                                    std::span<const std::uint8_t> clip = {});
[[nodiscard]] bool rewrite_annotation_json(std::string_view package_dir, const Annotation& a, std::string& error);
[[nodiscard]] bool read_annotation(std::string_view package_dir, Annotation& out, std::string& error);
[[nodiscard]] bool write_latest(std::string_view annotations_root, const Annotation& a, std::string_view shared_utc, std::string& error);
[[nodiscard]] bool read_latest(std::string_view annotations_root, Latest& out, std::string& error);
// `packaged_refused` says why the packaged build's part is left out, empty when it is read.
[[nodiscard]] std::vector<InboxEntry> list_inbox(std::string_view project_folder, std::string_view origin_filter = "all",
                                                 std::string_view category_filter = {}, std::string* packaged_refused = nullptr);
// Moves the packages into the project's inbox; copies them where this thread serves an MCP call that may not write the source.
[[nodiscard]] bool import_directory(std::string_view project_folder, std::string_view source_dir, ImportResult& out, std::string& error);

// Deterministic CPU RGBA8 SDF compositor (Class A FP source in tools/gates/fp_sources.txt).
void composite_rgba8(std::span<const std::uint8_t> raw_rgba, std::uint32_t width, std::uint32_t height, float dpi_scale,
                     std::span<const Stroke> strokes, std::span<const Pin> pins, std::vector<std::uint8_t>& out_rgba);

// Unified 3D raycast pick (physics + static block + renderer instances/triangles + streaming units + assets/materials).
struct Pick3DContext {
    ecs::World* world = nullptr;
    const renderer::Renderer* renderer = nullptr;
    const streaming::WorldIndex* stream_index = nullptr;
    const streaming::Residency* stream_residency = nullptr;
    const scene::SceneManager* scenes = nullptr;
    const assets::Manifest* manifest = nullptr;
    assets::Database* assets_db = nullptr;
    std::string project_folder;
    std::string active_scene_name;
    renderer::Ray ray{};
    float far_plane = 1000.0f;
};
[[nodiscard]] bool pick_3d(const Pick3DContext& ctx, Pick3D& out);
[[nodiscard]] std::vector<ChunkInfo> collect_active_chunks(const streaming::WorldIndex& index, const streaming::Residency& residency);

// Development annotation script service (JAGE_ABI_ANNOTATE provider in annotate_service.cpp).
struct CaptureRequest {
    std::string category;
    std::string summary;
    bool share = false;
    std::vector<Pin> pins;
    std::vector<Stroke> strokes;
};
void set_service_available(bool available) noexcept;
[[nodiscard]] bool service_available() noexcept;
[[nodiscard]] bool take_open_request(std::uint32_t& flags_out);
[[nodiscard]] bool take_capture_request(CaptureRequest& req_out);
void post_service_event(std::uint32_t kind, std::string_view path, std::string_view detail = {});
void reset_service_state();
[[nodiscard]] bool parse_capture_request_json(std::string_view json_text, std::uint32_t flags, CaptureRequest& out, std::string& error);

// Committed tracked items (annotations/items/<item-id>.json + copied PNG stills only; never MP4).
struct ItemChunkAnchor {
    std::string name;
    std::optional<std::int32_t> cx;
    std::optional<std::int32_t> cz;
};

struct ItemAnchors {
    std::vector<std::string> entity_stable_ids;
    std::vector<std::string> asset_paths;
    std::vector<std::string> material_paths;
    std::vector<std::string> shader_graphs;
    std::vector<ItemChunkAnchor> chunks;
    std::vector<std::array<double, 3>> world_points;
    std::vector<std::string> ui_selectors;
    std::vector<std::string> ui_loc_terms;
    std::vector<std::string> tokens;
};

struct ItemEvidence {
    std::string annotation_id;
    std::string category = "look";
    std::string summary;
    std::string raw;
    std::string annotated;
    std::string after;
    std::string clip;
    std::string animation;
    ImageInfo image;
    CameraPose camera;
    WorldInfo world;
    EnvironmentInfo environment;
    std::vector<Pin> pins;
    std::vector<Stroke> strokes;
};

struct Item {
    std::string id;
    std::string status = "open";  // "open" or "resolved"
    std::string title;
    std::string category = "look";
    std::string external_id;
    std::string created_utc;
    std::string updated_utc;
    std::string resolved_utc;
    std::string resolution;
    std::string primary_annotation_id;
    std::vector<std::string> annotations;
    std::vector<ItemEvidence> evidence;
    ItemAnchors anchors;
};

struct MatchCandidate {
    std::string item_id;
    std::string title;
    std::string status;
    std::string category;
    std::uint32_t score_bp = 0;
    std::uint32_t s_entity = 0;
    std::uint32_t s_ui = 0;
    std::uint32_t s_asset = 0;
    std::uint32_t s_spatial = 0;
    std::uint32_t s_text = 0;
    std::uint32_t s_category = 0;
    std::vector<std::string> reasons;
};

struct MatchResult {
    std::string annotation_id;
    std::string recommendation = "promote";  // "attach", "review", "promote"
    std::vector<MatchCandidate> candidates;
};

struct CapturePoseRequest {
    std::string project_folder;
    std::string scene;
    std::string stream_world;
    std::string profile = "desktop";
    std::string tier;
    std::uint32_t width = 1280;
    std::uint32_t height = 720;
    std::optional<CameraPose> camera;
    std::optional<std::array<double, 3>> floating_origin_ecef;
    std::string category = "look";
    std::string summary;
    std::vector<Pin> pins;
    std::vector<Stroke> strokes;
    std::string explicit_id;
    bool share = false;
    bool with_telemetry = false;
    std::string source = "cli";
};

struct CapturePoseResult {
    Annotation annotation;
    std::string package_dir;
    bool shared = false;
};

struct RecaptureRequest {
    std::string project_folder;
    std::string id;  // ann-* or item-*
    std::string out_path;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool with_telemetry = false;
};

struct RecaptureResult {
    std::string annotation_id;
    std::string item_id;
    std::string out_path;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    double mean_diff = 0.0;
    std::uint32_t max_diff = 0;
    std::uint64_t over_8 = 0;
    bool compared = false;
    std::uint32_t settle_frames = 0;
};

// Tracked item JSON, validation, deterministic IDs, anchor recomputation and store operations.
[[nodiscard]] bool valid_item_status(std::string_view status) noexcept;
[[nodiscard]] bool valid_external_id(std::string_view external_id) noexcept;
[[nodiscard]] std::vector<std::string> tokenize_note_text(std::string_view text);
[[nodiscard]] core::json::Value to_json(const Item& item);
[[nodiscard]] bool from_json(const core::json::Value& v, Item& out, std::string& error);
void recompute_anchors(Item& item);
[[nodiscard]] std::string derive_item_id(std::string_view initial_annotation_id, std::string_view title,
                                         std::string_view category, const ItemAnchors& anchors);
[[nodiscard]] std::string choose_unused_item_id(std::string_view annotations_root, std::string_view base_id);
[[nodiscard]] bool read_item(std::string_view annotations_root, std::string_view item_id, Item& out, std::string& error);
[[nodiscard]] bool write_item(std::string_view annotations_root, const Item& item, std::string& error);
[[nodiscard]] std::vector<Item> list_items(std::string_view project_folder, std::string_view status_filter = "all",
                                           std::string_view category_filter = {});
[[nodiscard]] bool find_inbox_package(std::string_view project_folder, std::string_view annotation_id, InboxEntry& out, std::string& error);
[[nodiscard]] bool promote_annotation(std::string_view project_folder, std::string_view annotation_id, std::string_view title,
                                      std::string_view external_id, std::string_view explicit_item_id, std::string_view utc,
                                      Item& out, std::string& error);
[[nodiscard]] bool attach_annotation(std::string_view project_folder, std::string_view annotation_id, std::string_view item_id,
                                     std::string_view utc, Item& out, std::string& error);
[[nodiscard]] bool resolve_item(std::string_view project_folder, std::string_view item_id, bool reopen, std::string_view note,
                                std::optional<std::string_view> external_id, std::string_view utc, Item& out, std::string& error);

// Deterministic integer basis-point matcher (annotate_match.cpp).
[[nodiscard]] MatchResult match_inbox(const Annotation& a, std::span<const Item> items, std::size_t limit = 5, bool include_resolved = false);
[[nodiscard]] core::json::Value to_json(const MatchResult& match);

// Offscreen player-Host pose renderer (annotate_recapture.cpp).
[[nodiscard]] bool render_camera_pose(const CapturePoseRequest& req, CapturePoseResult& out, std::string& error);
[[nodiscard]] bool recapture_annotation(const RecaptureRequest& req, RecaptureResult& out, std::string& error);

}  // namespace jage::player::annotate
