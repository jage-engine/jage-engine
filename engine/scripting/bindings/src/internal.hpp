#pragma once
// Shared state of the engine services (manual chapter 22, "Engine services").
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/window.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/text_output.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/scripting/bindings.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::sim { class Simulation; }
namespace jage::platform { class ResolvedRoot; }
namespace jage::text { class LocalizationManager; class LocalizationSource; }

namespace jage::rhi {
class Device;
class CommandList;
}  // namespace jage::rhi
namespace jage::renderer {
class RuntimeTexture;
class Renderer;
class StreamedAssets;
struct RenderSettings;
struct DrawBindings;
}  // namespace jage::renderer
namespace jage::ui {
class FontSet;
class LocalizedAssetResolver;
struct TextureRef;
class Document;
}  // namespace jage::ui
namespace jage::scene {
class Project;
class Document;
}  // namespace jage::scene
namespace jage::assets {
class Database;
}  // namespace jage::assets
namespace jage::water { struct DryAsset; }

namespace jage::scripting::bindings::detail {

struct AchievementHooks {
    decltype(JageApi::achievement_command) command = nullptr;
    void (*frame)(float) = nullptr;
    void (*save)() = nullptr;
    void (*reset)() = nullptr;
};
AchievementHooks& achievement_hooks();
void poll_start_scenes(renderer::StreamedAssets& stream);
[[nodiscard]] bool scene_detail_ready(JageWorld* world, std::uint32_t id, bool whole);
void ui_passive(std::uint64_t id);

struct MenuHooks {
    decltype(JageApi::menu_command) command = nullptr;
    void (*boundary)(sim::Simulation&) = nullptr;
    void (*frame)(float) = nullptr;
    void (*reset)() = nullptr;
    std::string (*dump)() = nullptr;
    void (*drain_storage)() = nullptr;
    bool (*paused_beside)(const sim::Simulation&) = nullptr;
    void (*pause_beside)(sim::Simulation&, bool) = nullptr;
};
MenuHooks& menu_hooks();
decltype(JageApi::framework_platform)& platform_hook();

struct SettingHooks {
    decltype(JageApi::setting_command) command = nullptr;
    bool (*load)(std::string& error) = nullptr;
    bool (*window)(std::string_view, platform::WindowId, std::uint32_t&, std::uint32_t&, std::string&) = nullptr;
    void (*frame)(float) = nullptr;
    float (*vibration)() = nullptr;
    void (*reset)() = nullptr;
};
SettingHooks& setting_hooks();
renderer::QualitySettings* game_quality();

struct RunProject;
struct Host {
    renderer::Renderer* renderer = nullptr;
    renderer::StreamedAssets* prefab_streamer = nullptr;
    rhi::Device* device = nullptr;
    std::uint32_t window = 0, width = 0, height = 0;
    float dpi = 0;  // framebuffer pixels per window point as the host bound it; 0: the platform's for the window
    float view_x = 0, view_y = 0, view_scale = 0;  // set_pointer_view: window points to target points; scale 0: none
    int focused = -1;        // the host's own word on its window's focus (set_focus); -1: the platform's for the window
    int window_mode = -1;    // initial window mode from host options/settings; -1: ask the platform window
    bool geometry = false;   // set_screen_geometry: the host's safe area and orientation, else the platform's for the window
    platform::SafeArea safe_area;
    platform::ScreenOrientation orientation = platform::ScreenOrientation::Unknown;
    static constexpr std::uint64_t kNoBlurFrame = ~std::uint64_t{0};
    std::atomic<std::uint32_t> blur_released_pad_buttons[platform::kMaxGamepads] = {};
    std::atomic<std::uint64_t> blur_released_frame{kNoBlurFrame};
    std::uint32_t cursor_mode = 0;  // the game's JAGE_CURSOR_* wish and whether its cursor shows
    bool cursor_visible = true;
    bool cursor_held = false;       // hold_cursor: the wish waits, the cursor is free
    std::atomic<std::uint32_t> input_gate{0};  // JAGE_INPUT_GATE_* bits held while a rebind waits
    std::atomic<bool> text_entry{false};       // a screen panel takes what is typed, as the last routed frame left it
    std::string project;
    std::shared_ptr<const platform::ResolvedRoot> project_root;  // the bound project's; null with none bound
    std::shared_ptr<RunProject> run;
    std::string project_version;
    std::string storefront;
    std::string store_settings;
    std::shared_ptr<const renderer::ProjectShaders> project_shaders;
    bool built_project = false;
    assets::Database* assets = nullptr;  // bind_assets: the editor's live database, else each service opens the project's on disk
    bool editor = false, playing = false;
    bool development = false;  // set_development
    bool headless = false, offscreen = false;
    bool in_start_gate = false;
    StartRefusal start_refusal;
    bool ui_hot_reload = false;  // set_ui_hot_reload
    std::optional<StartPose> start_pose;
    int quit_state = 0;
    int quit_reason = 0;
    unsigned quit_watch = 0;
    int quit_grace_ms = 0;  // 0 unbounded: only a standalone host sets a bound
    int quit_grace_default_ms = 0;
    bool quit_refused = false;
    int quit_code = 0;
    unsigned suspend_watch = 0;     // app_suspend_watch: bit 0 a Suspending handler, bit 1 a Resumed handler
    int suspend_save_ms = 2000;     // the project's bound of a Suspending handler (player.suspend_save_seconds)
    bool splash_held = false;       // Application.HoldSplash without its ReleaseSplash
    std::int64_t screen_end_ns = -1, cover_end_ns = -1;
    struct Lighting {
        bool settled = true, sped_up = false;
        std::uint32_t sped_up_frames = 0;
        std::uint32_t screen = 0, scene = 0, cover = 0, splash = 0;
    } lighting;
    float splash_timeout = 0;       // seconds of game frames the hold lasts at most
    void (*gate)(void* user) = nullptr;  // a pipelined host's: waits for its render thread and opens the device frame
    void* gate_user = nullptr;
    void (*on_scene_bound)(std::string_view scene_name, const renderer::DrawBindings& draws, void* user) = nullptr;
    void* on_scene_bound_user = nullptr;
};
Host& host();
[[nodiscard]] inline bool is_development_build() noexcept {
#if defined(NDEBUG)
    return host().editor || host().development;
#else
    return true;
#endif
}
// The game's end (JAGE_APP_QUIT_STATE), under the services' lock; the reasons are JAGE_APP_QUIT_REASON's.
constexpr int kQuitByCode = 1, kQuitByWindow = 2, kQuitBySystem = 3, kQuitBySessionEnd = 4, kQuitBySignal = 5, kQuitByPlayMode = 6;
void quit_request(int reason, int code, bool askable = true) noexcept;
// Settles what no handler can refuse or hear; true once the host may end.
[[nodiscard]] bool quit_ready(int& code) noexcept;
void quit_reset() noexcept;
void quality_run_end() noexcept;
void quit_watchdog_start() noexcept;
void quit_watchdog_stop() noexcept;
[[nodiscard]] bool quit_watchdog_running() noexcept;
// Window points to the bound target's pixels: what pointer positions and motion are multiplied with.
[[nodiscard]] float pointer_scale() noexcept;
// The pointer view of an editor's game view: a window point to a target point, a scale of deltas, pixels at pointer_scale to target pixels.
void view_point(float& x, float& y) noexcept;
void unview_point(float& x, float& y) noexcept;  // a target point back to window points
[[nodiscard]] float view_scale() noexcept;
void view_pixels(float& x, float& y) noexcept;
// Every service call holds it: scripts call from job workers and managed tasks, the services' state is not thread-safe.
ServicesMutex& services_mutex();
// A world's release on any thread: a waiter the next frame hold lets in first (lock_services_for_frame).
std::unique_lock<ServicesMutex> lock_services_waiting();
[[nodiscard]] bool world_kept(const ecs::World& world);  // bindings::keep_world named it and it has not ended
template <auto F> struct Serialized;
template <typename R, typename... A, R (*F)(A...)> struct Serialized<F> {
    static R call(A... a) {
        const std::lock_guard lock(services_mutex());
        return F(a...);
    }
};
// The table entry of a service function: the function under the services' lock, no allocation.
template <auto F> constexpr auto serialized() noexcept { return &Serialized<F>::call; }

// Before a service touches the renderer or the device: the host's render gate, under the services' lock.
inline void gate() {
    const std::lock_guard lock(services_mutex());
    if (host().gate != nullptr) host().gate(host().gate_user);
}

[[nodiscard]] inline std::string_view view(const char* text, std::uint32_t length) noexcept {
    return text != nullptr ? std::string_view(text, length) : std::string_view();
}
inline std::uint32_t copy_out(std::string_view text, TextOutput out) { return out.copy(text); }
// Copies text into the caller's buffer (cut to the capacity) and returns its full length.
inline std::uint32_t copy_out(std::string_view text, char* out, std::uint32_t capacity) noexcept {
    if (out != nullptr && capacity > 0) std::memcpy(out, text.data(), text.size() < capacity ? text.size() : capacity);
    return static_cast<std::uint32_t>(text.size());
}
// A folder as the game sees it: absolute, a relative one taken from the working directory of this call (the folder `jage play .` names).
[[nodiscard]] std::string absolute_folder(std::string_view folder);
// The project folder the services read: the bound one, else the data path.
[[nodiscard]] std::string project_folder();
[[nodiscard]] std::shared_ptr<scene::Project> run_project(std::string& error);
[[nodiscard]] std::string read_project_version();
// A UI source's sprite after "sprite:" (manual 13, "Sprite images"): a runtime sprite's or the project's, and its texture's image source.
[[nodiscard]] bool ui_sprite(std::string_view spec, JageSpriteInfo& info, std::string& texture_source);

void fill_ui(JageApi& t);
void fill_input(JageApi& t);
void input_loading(bool loading) noexcept;
void input_close(bool closed) noexcept;
void input_overlay(bool active) noexcept;
[[nodiscard]] bool input_is_closed() noexcept;
void input_apply_cursor();  // the game's cursor wish to the platform, a free cursor while the host holds it
void input_clear_gate() noexcept;
void input_reset() noexcept;
void ui_cancel_mouse_pointers();
void fill_app(JageApi& t);
void record_frame_interval_ns(std::int64_t ns) noexcept;
void fill_scenes(JageApi& t);
void fill_assets(JageApi& t);
void fill_render(JageApi& t);

void ui_frame(float dt);
void ui_layout_screen();
[[nodiscard]] bool ui_modal_visible();  // a modal screen panel is up
[[nodiscard]] bool ui_holds_contact(std::uint64_t contact);  // a screen panel claimed or captured this contact (manual 13)
void ui_prepare_screen(std::uint32_t format);
void ui_draw_screen(rhi::CommandList& cl, std::uint32_t width, std::uint32_t height);
void ui_record_screen_uploads(rhi::CommandList& cl);
[[nodiscard]] std::uint64_t ui_targets_value() noexcept;
void ui_set_unbounded_uploads(bool on);
void ui_set_image_copy_limits(std::uint64_t copy_bytes_per_frame, std::uint64_t staging_bytes);
void ui_set_system_font_weights(bool real);
ecs::World* ui_presented();
void ui_release_labels(ecs::World& world);
void ui_release_panels(ecs::World& world);
void ui_mark_panel(std::uint64_t document, std::uint64_t world, ecs::Entity entity);
void ui_label_options(const core::json::Value* v, std::vector<std::string>& issues);
void ui_set_sdf_size(float size);
void ui_set_picture_frame(bool on);
[[nodiscard]] UiImageStats ui_image_stats();
[[nodiscard]] std::string ui_images_pending_names();
[[nodiscard]] std::vector<std::string> ui_images_pending_list();
void ui_reset();
void ui_documents_sync();     // the scene documents of the presented world (ui_documents.cpp), between scenes_frame and ui_frame
void ui_documents_reset();    // the registry forgets every scene document; ui_reset freed them
void ui_documents_world_destroyed(ecs::World& world);
void ui_component_bindings_world_destroyed(ecs::World& world);
void fill_ui_documents(JageApi& t);
[[nodiscard]] std::uint64_t ui_document_of_entity(const ecs::World& world, ecs::Entity entity);
[[nodiscard]] std::vector<UiDocumentInfo> ui_documents_info();
[[nodiscard]] UiLookStats ui_look_stats();
[[nodiscard]] UiLookState ui_look_state();
[[nodiscard]] std::uint32_t ui_documents_reload(std::uint64_t document);  // ui_reload
[[nodiscard]] std::uint64_t ui_documents_revision();                       // ui_documents_revision
[[nodiscard]] std::string ui_documents_file(std::uint64_t document, std::string_view source);  // ui_document_file
// a <Style src> below assets: `asset:<path>` as it is, else relative to `folder` (the markup's), with . and .. resolved
[[nodiscard]] std::string style_src_path(std::string_view folder, std::string_view src);
[[nodiscard]] ui::Document* ui_document_by_id(std::uint64_t id);  // a script document's tree, null for an id that names none
[[nodiscard]] std::uint64_t ui_document_sequence(std::uint64_t id);  // the creation rank equal sort orders draw by
void ui_document_set_sequences(std::span<const std::pair<std::uint64_t, std::uint64_t>> documents);  // document, rank; then sorts
void ui_release_device();  // the canvas renderers, while the device they were made on still lives
void scenes_frame();
[[nodiscard]] bool scenes_waiting_loads() noexcept;
[[nodiscard]] bool scenes_screen_requested() noexcept;
[[nodiscard]] bool scenes_pending() noexcept;
[[nodiscard]] bool scenes_screen_loads();  // a scene load that asked for the loading screen is in flight
[[nodiscard]] float scenes_screen_progress();  // the least progress of those loads in flight; -1 for none
void loading_reset();                      // the loading screen's progress and status line are not set again
[[nodiscard]] LoadingState loading_snapshot();
void loading_shown(bool shown) noexcept;
void frames_hidden(bool on) noexcept;  // what app_hidden answers
void loading_hold(bool held);  // the hold as loading_snapshot tells it
void world_loading(WorldLoading state, float progress) noexcept;
void waits_for_ground(bool waits) noexcept;
void world_loading_source(bool (*now)(void*), void* context) noexcept;
void scenes_reset();
void loc_reset();  // the project's localisation sources load again on first use
// The localisation sources below a project folder and what did not load; any thread.
struct LocSources {
    std::vector<std::shared_ptr<text::LocalizationSource>> sources;
    std::vector<std::string> issues;
};
[[nodiscard]] LocSources read_loc_sources(const std::string& folder, const platform::ResolvedRoot* root);
void loc_await();                // until loc_take or loc_reset the terms from before serve and no use reads
void loc_take(LocSources read);  // the first use of the terms takes them instead of reading
void loc_frame();  // commits completed off-frame language table loads atomically on the frame thread
[[nodiscard]] std::shared_ptr<text::LocalizationManager> project_localization();  // LocalizationManager.Current's manager, owned by the bindings
[[nodiscard]] std::uint64_t project_localization_loads();  // counts the loads of the project's localisation: a document notices a reload by it
[[nodiscard]] bool loc_reload();  // the project's terms read again aside, taken when every source loads (language kept); false keeps the old
[[nodiscard]] std::shared_ptr<const assets::Manifest> current_asset_manifest();
[[nodiscard]] std::shared_ptr<ui::FontSet> ui_font_set();
[[nodiscard]] std::shared_ptr<ui::FontSet> ui_font_set_if_ready();
[[nodiscard]] std::shared_ptr<ui::LocalizedAssetResolver> bindings_localized_asset_resolver();
[[nodiscard]] bool inside_project_folder(const std::string& relative);  // a relative path stays inside the bound project's root
void scenes_release(JageWorld* world);  // a world went: its scene flow goes with it
void scenes_world_destroyed(ecs::World& world);  // the same from a World's destructor (services_world_destroyed)
void scenes_world_released(JageWorld* world);  // the same from world_destroy, which a script may call on any thread
std::string entity_name_of(const ecs::World& w, ecs::Entity e);  // EntityName, else the name its scene document gave
[[nodiscard]] ecs::Entity resolve_prefab(JageWorld* world, std::uint32_t handle);  // the world's template of a prefab handle
void prepare_prefab_models(const scene::Project& project, scene::Document& doc, std::vector<std::uint64_t>& waiting);
void request_document_models(const scene::Project& project, const scene::Document& doc);
void finish_prefab_models(scene::Document& doc, std::span<const std::uint64_t> models);
// the renderer's materials and meshes of a scene's or a prefab template's document, theirs until no user names them; true when bound to a live renderer
[[nodiscard]] bool render_bind_document(const scene::Project& project, const scene::Document& expanded, std::string_view what, const renderer::RenderSettings* settings, renderer::DrawBindings* draws = nullptr);
// Binds the particle assets a scene names from the services' database under their lock (manual 31, "Particle assets").
[[nodiscard]] bool vfx_bind_document(const scene::Document& expanded, std::string& error);
void render_release_unused(const scene::AssetUsers& users);  // at the renderer's next frame start
void render_release_candidates(std::vector<std::uint64_t>& out);  // the renderer's scene assets, appended
[[nodiscard]] bool physics_rebind(std::uint64_t id, const std::shared_ptr<const platform::ResolvedRoot>& root);  // the same for a collider's mesh (physics::set_mesh_binder)
[[nodiscard]] std::string csg_bind(std::uint64_t id, bool now, const std::shared_ptr<const platform::ResolvedRoot>& root);  // a CsgBody's mesh (csg::set_mesh_binder)
void water_bind_dry(std::span<const water::DryAsset> wanted, const std::shared_ptr<const platform::ResolvedRoot>& root);  // the meshes and masks of dry volumes (water::set_dry_binder)
[[nodiscard]] std::uint64_t scenes_last_release_rows();
struct ReleasedAssets {
    std::size_t documents = 0, templates = 0, collider_meshes = 0;
    std::uint64_t rows = 0;
    [[nodiscard]] std::size_t count() const { return documents + templates + collider_meshes; }
};
// The scenes' assets no world's entities, prepared load or cached prefab names: collider meshes now, the renderer's at its next frame.
ReleasedAssets scenes_release_assets();
ReleasedAssets scenes_release_unused(JageWorld* world);  // the world's flow's release (its prefab documents too), else scenes_release_assets
[[nodiscard]] const renderer::RenderSettings& render_settings_bound();
[[nodiscard]] bool scenes_boot(JageWorld* world, std::string_view only, std::vector<std::string>& issues);
[[nodiscard]] bool scenes_enter(JageWorld* world, std::vector<scene::MadeScene> scenes, OpenDocuments open, std::string& error);
[[nodiscard]] std::vector<std::string> scenes_loaded(JageWorld* world);
[[nodiscard]] core::json::Array scenes_load_times(JageWorld* world);
extern float g_lod_bias;
extern std::uint8_t g_water_weather_tier;
extern std::atomic<bool> g_freeze_culling;
void render_bind(renderer::Renderer* renderer, rhi::Device* device);
void render_apply_staged(renderer::Renderer& renderer);
void render_project_globals(renderer::ShaderGlobals values);
bool render_retry_project_globals();
[[nodiscard]] std::uint64_t render_globals_revision() noexcept;
[[nodiscard]] renderer::ShaderGlobals render_globals();
[[nodiscard]] std::array<std::uint32_t, 3> render_global_texture(std::uint64_t id, const rhi::Device& device);
void render_reset();
void edit_stage_begin(renderer::Renderer& r, rhi::Device& device, std::uint32_t owner);
void edit_stage_end();
void edit_stage_release();
[[nodiscard]] std::uint64_t edit_stage_releases() noexcept;
void edit_stage_globals();
[[nodiscard]] std::size_t edit_stage_objects(std::uint32_t owner);
void render_clear_missing_materials();
[[nodiscard]] std::uint64_t render_material_bind_attempts() noexcept;
[[nodiscard]] RenderBindingStats render_binding_stats() noexcept;
void render_world_destroyed(ecs::World& world);
void release_bind_groups();  // every open Assets.Bind group ends: a script reload, the host's detach
void release_bind_groups_locked();  // the same under the services lock
// Assets.Bind groups and prefabs asked for while the renderer's awaiter follows: kept, then handed to the streamer that binds.
void hold_prefab_for_streamer(std::uint64_t group, std::string name, scene::Document document);
void hand_waiting_binds(renderer::StreamedAssets& streamer);
void drop_waiting_prefabs();
void render_finish_imports();
void render_prune_property_blocks();
void render_give_back_models();
void render_settings(const renderer::RenderSettings& settings);

// What the UI painter takes from the render service: a runtime texture's RGBA8 pixels, a texture's size and its key.
[[nodiscard]] bool texture_rgba8(std::uint64_t texture, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>* rgba);
[[nodiscard]] std::uint64_t texture_version(std::uint64_t texture) noexcept;  // its pixel version: pixel writes, not a sampler change or an apply
// Only expand a packed texture for the UI when its pixel version changes.
struct RuntimePixels {
    const renderer::RuntimeTexture* texture = nullptr;
    std::vector<std::uint8_t> expanded;
    [[nodiscard]] std::span<const std::uint8_t> bytes();
    std::uint32_t width = 0, height = 0;
    bool rgba_float = false;
};
[[nodiscard]] bool runtime_texture_pixels(std::uint64_t texture, RuntimePixels& out) noexcept;
// The file of a project asset by its id (an absolute path), empty when the manifest has none.
[[nodiscard]] std::string asset_file(std::uint64_t id);
[[nodiscard]] std::uint64_t asset_find_quiet(std::string_view key, std::uint32_t by);
// Pack-aware asset reads through the manifest/database with loose-file fallback for relative paths.
struct AssetStamp {
    std::uint64_t generation = 0;
    const assets::Database* db = nullptr;
    std::uint64_t db_revision = 0;
    bool operator==(const AssetStamp&) const noexcept = default;
};
[[nodiscard]] AssetStamp asset_stamp() noexcept;
void asset_forget_bytes() noexcept;  // the last read's kept bytes: a file changed under them
[[nodiscard]] bool asset_read_by_id(std::uint64_t id, std::vector<std::uint8_t>& out, std::string* label = nullptr);
[[nodiscard]] bool asset_canonical_relative(std::string_view relative, std::string& out);
[[nodiscard]] bool asset_id_of_path(std::string_view canonical, std::uint64_t& id);
[[nodiscard]] bool asset_path_of_id(std::uint64_t id, std::string& path);
[[nodiscard]] bool asset_read_by_path(std::string_view relative, std::vector<std::uint8_t>& out, std::string* label = nullptr);
// The files those reads try, in order, located as they locate them and not read: an image decode off the frame reads them on its job.
[[nodiscard]] bool asset_files_by_id(std::uint64_t id, std::vector<std::string>& files, std::string* label = nullptr);
[[nodiscard]] bool asset_files_by_path(std::string_view relative, std::vector<std::string>& files, std::string* label = nullptr);
void asset_read_succeeded(std::string_view relative);
// An image asset's pixel size from its record (the texture importer's width and height): nothing is read from its file.
[[nodiscard]] bool asset_image_size_by_id(std::uint64_t id, std::uint32_t& width, std::uint32_t& height);
[[nodiscard]] bool asset_image_size_by_path(std::string_view canonical, std::uint32_t& width, std::uint32_t& height);
// Whether the bound database answers for the files below assets/: an editor's, whose passes list them, and one that has listed them once.
[[nodiscard]] bool asset_folder_known();
// Project .ttf/.otf fonts by the manifest; loose files below assets/ too, listed here, where no database answers for the folder.
struct ProjectFont { std::string family, path, relative; };  // its file, and that below assets/
[[nodiscard]] std::vector<ProjectFont> asset_project_fonts();
// The project's font files (.ttf, .otf) into the UI fonts under their file names' stems, as the content converter names their families.
void ui_project_fonts();
// What a bind changes for the UI: its images, and its fonts, looked up now with `look`, otherwise at the next use or paint of a font.
void ui_project_bound(bool look);
[[nodiscard]] bool ui_late_fonts();  // of a window: fonts its database listed after the read
[[nodiscard]] std::shared_ptr<ProjectTexts> ui_texts_to_read();  // the fonts then wait for take_texts()
void take_texts();
void drop_texts();  // what is still being read for a play is not taken
void ui_images_reset();
// every document's tree with rects and resolved styles, documents in creation order
std::string ui_dump();
void ui_profile_texts(jage::ui::FontSet& fonts, std::size_t& texts, std::size_t& bytes);
std::string ui_markup();
[[nodiscard]] bool is_render_texture(std::uint64_t texture) noexcept;
[[nodiscard]] bool render_texture_declared(std::uint64_t texture, std::uint32_t& width, std::uint32_t& height);  // declared render texture size (bindings or manifest asset), independent of renderer
[[nodiscard]] bool render_texture_extent(std::uint64_t texture, std::uint32_t& width, std::uint32_t& height) noexcept;  // a render texture's size, the renderer's or the CPU store's
[[nodiscard]] rhi::TextureHandle render_texture_handle(std::uint64_t texture) noexcept;  // the GPU texture of a render texture, invalid without a renderer

}  // namespace jage::scripting::bindings::detail
JAGE_FP_STRICT_END
