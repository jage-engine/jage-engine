// The engine services' host side and their installation into the ABI table (manual chapter 22, "Engine services").
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/presentation.hpp"

#include "jage/animation/system.hpp"
#include "jage/animation/components.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/renderer/cloth.hpp"
#include <cmath>
#include "jage/scripting/animation_view.hpp"
#include "jage/audio/audio.hpp"
#include "jage/csg/body.hpp"
#include "jage/physics/physics.hpp"
#include "jage/water/dry.hpp"
#include "jage/physics/project_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/streamed_assets.hpp"

#include <algorithm>
#include <atomic>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "internal.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/packages.hpp"
#include "jage/build/build.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/pointer.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/speech.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scripting/project_assets.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/run.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_loader.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/transform.hpp"
#include "jage/ui/text_layout.hpp"

namespace jage::scripting::bindings {
namespace { constexpr char kServicesProject = 0; }  // its address owns the project settings the script services loaded
namespace detail {

Host& host() {
    static auto* h = new Host();
    return *h;
}

float pointer_scale() noexcept {
    const Host& h = host();
    return h.dpi > 0 ? h.dpi : h.window != 0 ? platform::dpi_scale(h.window) : 1.0f;
}

void view_point(float& x, float& y) noexcept {
    const Host& h = host();
    if (h.view_scale <= 0) return;
    x = (x - h.view_x) * h.view_scale;
    y = (y - h.view_y) * h.view_scale;
}
void unview_point(float& x, float& y) noexcept {
    const Host& h = host();
    if (h.view_scale <= 0) return;
    x = x / h.view_scale + h.view_x;
    y = y / h.view_scale + h.view_y;
}
float view_scale() noexcept { return host().view_scale > 0 ? host().view_scale : 1.0f; }
void view_pixels(float& x, float& y) noexcept {
    if (host().view_scale <= 0) return;
    const float ps = pointer_scale();
    x /= ps;
    y /= ps;
    view_point(x, y);
    x *= ps;
    y *= ps;
}

ServicesMutex& services_mutex() {
    static auto* m = new ServicesMutex();
    return *m;
}

namespace {
std::atomic<std::uint64_t> g_waiters_asked{0}, g_waiters_served{0};
constinit thread_local std::uint32_t t_services_depth = 0;

struct KeptWorlds {
    std::mutex mutex;  // taken under the services lock or without it; nothing else is taken under it
    std::set<const ecs::World*> worlds;
};
KeptWorlds& kept_worlds() {
    static auto* k = new KeptWorlds();
    return *k;
}
}  // namespace

bool world_kept(const ecs::World& world) {
    KeptWorlds& k = kept_worlds();
    const std::lock_guard lock(k.mutex);
    return k.worlds.contains(&world);
}

std::unique_lock<ServicesMutex> lock_services_waiting() {
    // a thread that already holds the services lock takes the nested hold directly so it never waits behind a waiter blocked on its outer hold
    if (ServicesMutex::held_here() != 0) return std::unique_lock(services_mutex());
    const std::uint64_t ticket = g_waiters_asked.fetch_add(1, std::memory_order_seq_cst);
    for (std::uint64_t served = g_waiters_served.load(std::memory_order_seq_cst); served < ticket; served = g_waiters_served.load(std::memory_order_seq_cst))
        g_waiters_served.wait(served, std::memory_order_seq_cst);
    std::unique_lock lock(services_mutex());
    g_waiters_served.store(ticket + 1, std::memory_order_seq_cst);
    g_waiters_served.notify_all();
    return lock;
}

std::string absolute_folder(std::string_view folder) {
    if (folder.empty() || platform::is_absolute(folder)) return std::string(folder);
    const std::string here = platform::current_directory();
    return here.empty() ? std::string(folder) : platform::normalize(platform::join(here, folder));
}

std::string project_folder() { return absolute_folder(host().project.empty() ? platform::data_path() : host().project); }

void assets_reset();

namespace {

std::uint32_t available(std::uint32_t service) { return service >= JAGE_SERVICE_UI && service <= JAGE_SERVICE_RENDER ? 1u : 0u; }

void services_frame(float dt) {
    // a host without a window turns no loop: Apple's speech events arrive on this one
    if (platform::speech::speaking() && !platform::has_display()) (void)platform::speech::wait(0);
    bindings::frame(dt);
}

std::uint64_t menu_command(std::uint32_t op, const char* text, std::uint32_t length, std::uint64_t value, JageMenuFn callback) {
    const auto command = menu_hooks().command;
    return command ? command(op, text, length, value, callback) : 0;
}

std::int32_t setting_command(std::uint32_t op, const char* key, std::uint32_t size, const char* text,
                             std::uint32_t length, JageSettingFn callback) {
    const auto command = setting_hooks().command;
    return command ? command(op, key, size, text, length, callback) : 0;
}

std::uint32_t achievement_command(std::uint32_t op, const char* text, std::uint32_t length, double value,
                                  std::uint64_t token, char** output) {
    if (output) *output = nullptr;
    const auto command = achievement_hooks().command;
    return command ? command(op, text, length, value, token, output) : 0;
}

std::int32_t framework_platform(const char* json, std::uint32_t length, const std::uint8_t* bytes, std::uint32_t size,
                                JagePlatformFn gateway, std::uint32_t* count, void** data) {
    if (data) *data = nullptr;
    if (count) *count = 0;
    const auto call = platform_hook();
    return call && data && count && json && (!size || bytes) ? call(json, length, bytes, size, gateway, count, data) : -1;
}

void fill(JageApi& t) {
    t.setting_command = serialized<&setting_command>();
    t.achievement_command = serialized<&achievement_command>();
    t.framework_platform = serialized<&framework_platform>();
    t.menu_command = serialized<&menu_command>();
    t.service_available = &available;
    t.services_frame = serialized<&services_frame>();
    fill_ui(t);
    fill_input(t);
    fill_app(t);
    fill_scenes(t);
    fill_assets(t);
    fill_render(t);
}

// a project a command binds (script test, tool, input-overrides) by its absolute folder, with its asset database and audio project as jage play binds them
void bind_command_project(std::string_view folder) {
    static auto* owned = new std::unique_ptr<assets::Database>();
    if (*owned != nullptr) {
        if (bindings::bound_assets() == owned->get()) bindings::bind_assets(nullptr);
        owned->reset();
    }
    scripting::set_native_library_rule({});
    scripting::set_package_closure({});
    if (folder.empty()) {
        bindings::bind_project({});
        audio::set_project_root(nullptr);
        scene::unload_project(&kServicesProject);
        return;
    }
    const std::string full = platform::is_absolute(folder) ? std::string(folder) : platform::join(platform::current_directory(), folder);
    bindings::bind_project(full);
    audio::set_project_root(bindings::project_root());
    // the project's and its packages' native libraries resolve by name as in jage play (manual 45, "Play")
    if (platform::exists(platform::join(full, "project.json"))) {
        build::DevelopmentNativeCode code;
        std::string error;
        const auto project = scene::detail::read_project_for_run(full, error);
        if (project) {
            for (const std::string& i : scene::load_project(scene::ProjectHost::ScriptTest, *project, {}, {}, &kServicesProject)) core::emit(core::Severity::Warning, "scripting", i);
            scene::report_project_settings();
        }
        if (!project || !build::development_native_code(full, project->settings(), code, error)) {
            core::emit(core::Severity::Error, "scripting", "the native code of the project at " + full + " does not load: " + error);
        } else {
            for (const std::string& note : code.notes) core::emit(core::Severity::Info, "scripting", note);
            scripting::set_native_library_rule({false, std::move(code.libraries)});
            std::string lines;
            for (const assets::GamePackage& p : code.closure) lines += p.name + " " + p.version + " " + p.prefix + "\n";
            scripting::set_package_closure(std::move(lines));
        }
    }
    if (bindings::bound_assets() != nullptr) return;
    auto database = std::make_unique<assets::Database>(bindings::project_root());
    if (!database->open()) {
        core::emit(core::Severity::Error, "scripting", "the project's asset database at " + full + " did not open");
        return;
    }
    database->ensure_indexed();
    bindings::bind_assets(database.get());
    *owned = std::move(database);
}

}  // namespace

// One hook for all: the hooks are a fixed table. A world nothing is kept of ends without the services lock: a job may end its own while a load waits for it.
void services_world_destroyed(ecs::World& world) {
    {
        KeptWorlds& k = kept_worlds();
        const std::lock_guard lock(k.mutex);
        if (k.worlds.erase(&world) == 0) return;
    }
    scenes_world_destroyed(world);
    render_world_destroyed(world);
    ui_component_bindings_world_destroyed(world);
    ui_documents_world_destroyed(world);
}
}  // namespace detail

detail::AchievementHooks& detail::achievement_hooks() {
    static AchievementHooks hooks;
    return hooks;
}

decltype(JageApi::framework_platform)& detail::platform_hook() {
    static decltype(JageApi::framework_platform) hook = nullptr;
    return hook;
}

detail::MenuHooks& detail::menu_hooks() {
    static MenuHooks hooks;
    return hooks;
}

detail::SettingHooks& detail::setting_hooks() {
    static SettingHooks hooks;
    return hooks;
}

bool prepare_game_window(std::string_view project, platform::WindowId window, std::uint32_t& width,
                         std::uint32_t& height, std::string& error) {
    if (auto fn = detail::setting_hooks().window) return fn(project, window, width, height, error);
    return true;
}

bool load_game_settings(std::string& error) {
    if (auto fn = detail::setting_hooks().load) return fn(error);
    return true;
}

void menu_boundary(sim::Simulation& simulation) {
    if (auto fn = detail::menu_hooks().boundary) fn(simulation);
}

bool host_paused(const sim::Simulation& simulation) {
    const auto fn = detail::menu_hooks().paused_beside;
    return fn != nullptr ? fn(simulation) : simulation.paused();
}

void host_pause(sim::Simulation& simulation, bool paused) {
    if (const auto fn = detail::menu_hooks().pause_beside) fn(simulation, paused);
    else simulation.pause(paused);
}

void install() {
    static std::atomic<bool> done{false};
    if (done.exchange(true)) return;
    animation::set_lod_view_source([](ecs::World& w) -> animation::LodProjector {
        const auto cameras = renderer::cameras_in_render_order(w);
        if (cameras.empty()) return {};
        const auto& settings = detail::render_settings_bound();
        const float shadows = shadow_reach(w, settings.shadows ? settings.shadow_distance : 0);
        const auto& h = detail::host();
        std::vector<animation::LodProjector> views;
        for (const auto& entry : cameras) {
            const auto& camera = entry.camera;
            auto width = h.width, height = h.height;
            if (camera.target_texture.id != 0) (void)detail::render_texture_extent(camera.target_texture.id, width, height);
            views.push_back(animation_view(camera, entry.world, renderer::camera_aspect(camera, width, height), shadows));
        }
        if (views.size() == 1) return std::move(views.front());
        return [views = std::move(views)](schema::Vec3 center, float radius) {
            auto result = views.front()(center, radius);
            for (std::size_t i = 1; i < views.size(); ++i) result = animation::combine_views(result, views[i](center, radius));
            return result;
        };
    });
    animation::set_ground_relief([](ecs::World&) -> animation::GroundRelief {
        const renderer::Renderer* r = detail::host().renderer;
        if (r == nullptr) return {};
        return [r](double x, double z, float& ground, float& height) { return r->terrain_relief(x, z, ground, height); };
    });
    provide(&detail::fill);
    on_world_released(&detail::scenes_world_released);
    ecs::on_world_destroy(&detail::services_world_destroyed);
    set_prefab_resolver(&detail::resolve_prefab);
    set_project_binder(&detail::bind_command_project);
    set_project_assets(&bound_assets);
    scene::detail::set_project_reader([](std::string_view folder, std::string& error) -> std::shared_ptr<const scene::Project> {
        const auto lock = lock_services();
        const auto& root = detail::host().project_root;
        const auto full = platform::absolute_path(folder);
        // a folder behind a link has two spellings
        if (root == nullptr || (detail::host().project != full && (root->resolved().empty() || root->resolved() != platform::resolved_path(full)))) return {};
        return detail::run_project(error);
    });
    on_code_left(&detail::release_bind_groups);
}

namespace {
Composer composer = nullptr;
}

void set_presented_composer(Composer compose) { composer = compose; }

renderer::Renderer::PresentedFrame presented_frame(const ecs::World& world) {
    const auto p = animation::presented(world);
    const renderer::Renderer::PresentedFrame frame{p.worlds, p.shares, p.skin_limits};
    return composer ? composer(world, frame) : frame;
}

namespace {
// The second of its clip an entity's voice is heard at, the output's latency behind the mixer; -1 once the last of it is heard.
double heard_voice_time(ecs::World& world, std::uint64_t entity) {
    struct Tail { std::uint64_t world, entity; double at, rate; std::int64_t from, until; };
    static std::vector<Tail> tails;
    auto& mixer = audio::engine();
    const std::int64_t now = platform::monotonic_ns();
    std::erase_if(tails, [&](const Tail& t) { return t.until <= now; });
    const auto tail = std::find_if(tails.begin(), tails.end(), [&](const Tail& t) { return t.world == world.id() && t.entity == entity; });
    const auto voice = audio::source_voice(world, entity);
    if (!mixer.active(voice)) return tail == tails.end() ? -1.0 : tail->at + static_cast<double>(now - tail->from) * 1e-9 * tail->rate;
    const auto state = mixer.voice(voice);
    double at = mixer.audible_seconds(voice);
    if (state.looping && state.length > 0) at = std::fmod(at, state.length);
    const Tail queued{world.id(), entity, at, static_cast<double>(state.pitch), now, mixer.audible_until_ns(voice)};
    if (tail != tails.end()) *tail = queued;
    else if (queued.until > now) tails.push_back(queued);
    return at;
}
}  // namespace

void bind_renderer(renderer::Renderer* renderer, rhi::Device* device) {
    const std::lock_guard lock(detail::services_mutex());
    // a host unbinds before it destroys its device: the screen panels' canvases go on it, under the gate of the host that bound it
    if (device != detail::host().device && detail::host().device != nullptr) {
        detail::gate();
        detail::ui_release_device();
    }
    detail::render_bind(renderer, device);
    animation::set_voice_clock(&heard_voice_time);
    if (renderer) renderer->set_shape_source(animation::shape_weights);
    // skins without bone entities take their animator's pose (chapter 32)
    if (renderer != nullptr) renderer->set_pose_source([](const ecs::World& w, ecs::Entity e, std::uint64_t mesh, std::span<scene::Mat4> bones) { return animation::model_bones(w, e, mesh, bones); });
    if (renderer != nullptr) renderer->set_presentation_source(&presented_frame);
    // the renderer's warnings name entities as scripts see them
    if (renderer != nullptr) renderer->set_entity_name_source([](const ecs::World& w, ecs::Entity e) { return std::string(detail::entity_name_of(w, e)); });
    if (renderer != nullptr && detail::host().prefab_streamer != nullptr) {
        renderer::StreamedAssets* ps = detail::host().prefab_streamer;
        renderer->set_material_hurry([ps](std::uint64_t id) { detail::gate(); return ps->hurry_material_metadata(id); });
        renderer->set_mesh_bounds_hurry([ps](std::uint64_t id, schema::Vec3& lo, schema::Vec3& hi) { return ps->hurry_mesh_bounds(id, lo, hi); });
        renderer->set_asset_awaiter([ps](std::span<const std::uint64_t> ids) { ps->want_assets(ids); }, [ps](renderer::AwaitedDocument&& d) { ps->want_document(std::move(d)); });
    } else if (renderer != nullptr) {
        renderer->set_material_hurry({});
        renderer->set_mesh_bounds_hurry({});
        renderer->set_asset_awaiter({});
    }
}

void set_start_pose(const std::optional<StartPose>& pose) {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().start_pose = pose;
}
std::optional<StartPose> start_pose() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::host().start_pose;
}

void edit_stage_begin(renderer::Renderer& renderer, rhi::Device& device, std::uint32_t owner) {
    const std::lock_guard lock(detail::services_mutex());
    detail::edit_stage_begin(renderer, device, owner);
}
void edit_stage_end() {
    const std::lock_guard lock(detail::services_mutex());
    detail::edit_stage_end();
}
void edit_stage_release() {
    const std::lock_guard lock(detail::services_mutex());
    detail::edit_stage_release();
}
std::uint64_t edit_stage_releases() noexcept {
    const std::lock_guard lock(detail::services_mutex());
    return detail::edit_stage_releases();
}
void edit_stage_globals() {
    const std::lock_guard lock(detail::services_mutex());
    detail::edit_stage_globals();
}
std::size_t edit_stage_objects(std::uint32_t owner) {
    const std::lock_guard lock(detail::services_mutex());
    return detail::edit_stage_objects(owner);
}

void set_project_globals(renderer::ShaderGlobals values) {
    const std::lock_guard lock(detail::services_mutex());
    detail::render_project_globals(std::move(values));
}
bool retry_project_globals() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::render_retry_project_globals();
}
std::uint64_t globals_revision() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::render_globals_revision();
}
renderer::ShaderGlobals shader_globals() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::render_globals();
}
std::array<std::uint32_t, 3> global_texture(std::uint64_t id, const rhi::Device& device) {
    const std::lock_guard lock(detail::services_mutex());
    return detail::render_global_texture(id, device);
}

void bind_prefab_streamer(renderer::StreamedAssets* streamer) {
    const std::lock_guard lock(detail::services_mutex());
    // the groups of the streamer that goes end with it
    if (streamer == nullptr) { detail::release_bind_groups_locked(); detail::drop_waiting_prefabs(); }
    detail::host().prefab_streamer = streamer;
    if (renderer::Renderer* r = detail::host().renderer) {
        if (streamer != nullptr) {
            r->set_material_hurry([streamer](std::uint64_t id) { detail::gate(); return streamer->hurry_material_metadata(id); });
            r->set_mesh_bounds_hurry([streamer](std::uint64_t id, schema::Vec3& lo, schema::Vec3& hi) { return streamer->hurry_mesh_bounds(id, lo, hi); });
            r->set_asset_awaiter([streamer](std::span<const std::uint64_t> ids) { streamer->want_assets(ids); }, [streamer](renderer::AwaitedDocument&& d) { streamer->want_document(std::move(d)); });
            detail::poll_start_scenes(*streamer);
            detail::hand_waiting_binds(*streamer);
        } else {
            r->set_material_hurry({});
            r->set_mesh_bounds_hurry({});
            r->set_asset_awaiter({});
            r->set_await_assets(false);
        }
    }
}

rhi::Device* bound_device() noexcept { return detail::host().device; }

void bind_window(std::uint32_t window, std::uint32_t width, std::uint32_t height, float dpi_scale) {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().window = window;
    detail::host().width = width;
    detail::host().height = height;
    detail::host().dpi = dpi_scale;
    if (window == 0 && width == 0 && height == 0) detail::host().window_mode = -1;
}

void set_window_mode_default(int mode) {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().window_mode = mode;
}

void apply_window_mode_default(std::uint32_t window) {
    int mode = -1;
    {
        const std::lock_guard lock(detail::services_mutex());
        std::swap(mode, detail::host().window_mode);
    }
    if (mode > 0) platform::set_window_mode(window, static_cast<platform::WindowMode>(mode));
}

void set_focus(bool focused, bool run_in_background) {
    bool stop_rumble = false;
    {
        const std::lock_guard lock(detail::services_mutex());
        const bool was_focused = (detail::host().focused != 0);
        detail::host().focused = focused ? 1 : 0;
        platform::set_ignore_unfocused_gamepads(!run_in_background);
        if (was_focused && !focused) {
            if (auto fn = detail::achievement_hooks().save) fn();
            if (platform::ignore_unfocused_gamepads()) {
                detail::host().blur_released_frame.store(platform::input_frame(), std::memory_order_release);
                for (std::uint32_t i = 0; i < platform::kMaxGamepads; ++i) {
                    const platform::GamepadState g = platform::gamepad_snapshot(i);
                    std::uint32_t bits = 0;
                    if (g.connected) {
                        for (std::uint32_t b = 0; b < static_cast<std::uint32_t>(platform::GamepadButton::Count); ++b)
                            if (g.buttons[b]) bits |= 1u << b;
                    }
                    detail::host().blur_released_pad_buttons[i].store(bits, std::memory_order_release);
                }
            } else {
                for (auto& slot : detail::host().blur_released_pad_buttons) slot.store(0u, std::memory_order_release);
                detail::host().blur_released_frame.store(detail::Host::kNoBlurFrame, std::memory_order_release);
            }
            stop_rumble = true;
        } else if (focused || !platform::ignore_unfocused_gamepads()) {
            for (auto& slot : detail::host().blur_released_pad_buttons) slot.store(0u, std::memory_order_release);
            detail::host().blur_released_frame.store(detail::Host::kNoBlurFrame, std::memory_order_release);
        }
    }
    if (stop_rumble) platform::stop_gamepad_rumble();
}

std::uint32_t input_gate() noexcept {
    return detail::host().input_gate.load(std::memory_order_relaxed);
}

bool text_entry() noexcept {
    return detail::host().text_entry.load(std::memory_order_relaxed);
}

void set_screen_geometry(const platform::SafeArea& safe_area, platform::ScreenOrientation orientation) {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().geometry = true;
    detail::host().safe_area = safe_area;
    detail::host().orientation = orientation;
}

void clear_screen_geometry() {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().geometry = false;
}

void hold_cursor(bool held) {
    const std::lock_guard lock(detail::services_mutex());
    if (detail::host().cursor_held == held) return;
    detail::host().cursor_held = held;
    detail::input_apply_cursor();
}

void bind_project(std::string_view folder) { bind_project_root(folder.empty() ? nullptr : std::make_shared<const platform::ResolvedRoot>(platform::normalize(folder))); }

namespace {
// jage run --project
void bind_run_project(std::string_view folder) {
    bind_project(folder);
    audio::set_project_root(project_root());
    std::string error;
    const auto project = project_root() && platform::exists(platform::join(folder, "project.json")) ? scene::detail::read_project_for_run(folder, error) : nullptr;
    if (project) {
        for (const std::string& i : scene::load_project(scene::ProjectHost::Play, *project, {}, {}, &kServicesProject)) core::emit(core::Severity::Warning, "scripting", i);
    } else {
        scene::unload_project(&kServicesProject);
    }
}
[[maybe_unused]] const bool g_run_project = (sim::set_run_project_binder(&bind_run_project), true);
}  // namespace

std::shared_ptr<const platform::ResolvedRoot> project_root() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::host().project_root;
}

void bind_project_root(std::shared_ptr<const platform::ResolvedRoot> root) {
    const std::lock_guard lock(detail::services_mutex());
    const std::string folder = root != nullptr ? detail::absolute_folder(platform::normalize(root->as_given())) : std::string();
    if (auto fn = detail::achievement_hooks().reset) fn();
    if (auto fn = detail::menu_hooks().reset) fn();
    if (auto fn = detail::setting_hooks().reset) fn();
    detail::host().project = folder;
    if (!root || root != detail::host().project_root) detail::host().run.reset();
    detail::host().project_root = std::move(root);
    detail::host().project_version = detail::read_project_version();
    detail::host().storefront.clear();
    detail::host().store_settings.clear();
    platform::set_store_capabilities({}, 0);
    detail::input_overlay(false);
    detail::host().project_shaders.reset();
    detail::host().built_project = false;
    if (folder.empty()) {
        physics::set_mesh_binder({});
        csg::set_mesh_binder({});
        water::set_dry_services({});
    } else {
        physics::set_mesh_binder([bound = detail::host().project_root](std::uint64_t id) { return detail::physics_rebind(id, bound); });
        csg::set_mesh_binder([bound = detail::host().project_root](std::uint64_t id, bool now) { return detail::csg_bind(id, now, bound); });
        water::set_dry_services([bound = detail::host().project_root](std::span<const water::DryAsset> wanted) { detail::water_bind_dry(wanted, bound); });
    }
    animation::bind_project(detail::host().project);
    renderer::StreamedAssets::set_foreign_reader([](std::uint64_t id, std::string_view path) {
        if (path.ends_with(".json") || path.find(" clip:") != std::string_view::npos) animation::read_ahead({&id, 1});
    });
    renderer::StreamedAssets::set_skin_reader(&animation::take_skin);
    animation::set_name_resolver([](const ecs::World& w, ecs::Entity e) { return detail::entity_name_of(w, e); });
    detail::scenes_reset();
    detail::assets_reset();
    detail::render_clear_missing_materials();
    detail::loc_reset();
    detail::ui_project_bound(false);
}

void bind_assets(assets::Database* database, std::shared_ptr<const renderer::ProjectShaders> shaders) {
    if (database && !shaders) shaders = build::read_project_shaders(*database->manifest_snapshot(), *database->resolved_root());
    const std::lock_guard lock(detail::services_mutex());
    detail::host().project_shaders = std::move(shaders);
    detail::host().assets = database;
    audio::bind_clip_assets(database);
    detail::assets_reset();
    detail::render_clear_missing_materials();
    if (database != nullptr) detail::ui_project_bound(true);
    else {
        detail::ui_images_reset();
        detail::drop_texts();
    }
}

std::shared_ptr<ProjectTexts> bind_assets_beside(assets::Database* database) {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().project_shaders.reset();
    detail::host().assets = database;
    audio::bind_clip_assets(database);
    detail::assets_reset();
    detail::render_clear_missing_materials();
    detail::ui_project_bound(false);
    return detail::ui_texts_to_read();
}

std::shared_ptr<ProjectTexts> late_project_fonts() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_late_fonts() ? detail::ui_texts_to_read() : nullptr;
}

void bind_built_version(std::string_view version, std::string_view storefront, std::string_view store_settings) {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().project_version = version;
    detail::host().storefront = storefront;
    detail::host().store_settings = store_settings;
    detail::host().built_project = true;
}

assets::Database* bound_assets() noexcept { return detail::host().assets; }

void set_run_mode(bool headless, bool offscreen) {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().headless = headless;
    detail::host().offscreen = offscreen;
}
void begin_start_gate() {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().in_start_gate = true;
    detail::host().start_refusal = StartRefusal{};
}
bool start_refused() noexcept {
    const std::lock_guard lock(detail::services_mutex());
    return detail::host().start_refusal.refused;
}
StartRefusal end_start_gate() {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().in_start_gate = false;
    return std::exchange(detail::host().start_refusal, StartRefusal{});
}
void set_development(bool development) {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().development = development;
}

void set_ui_hot_reload(bool on) {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().ui_hot_reload = on;
}

UiLookStats ui_look_stats() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_look_stats();
}

UiLookState ui_look_state() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_look_state();
}

void set_host(bool editor, bool playing) {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().editor = editor;
    detail::host().playing = playing;
}

void frame(float dt) {
    const std::lock_guard lock(detail::services_mutex());
    // the host's frame time, what FrameTimes reads as the main thread's
    static core::Nanoseconds last = 0;
    const core::Nanoseconds now = core::now();
    if (last != 0) {
        const core::Nanoseconds span = now - last;
        detail::record_frame_interval_ns(span);
        core::counter("frame-ns", "host", span);
    }
    last = now;
    detail::scenes_frame();
    detail::loc_frame();
    detail::ui_documents_sync();
    detail::ui_frame(dt);
    if (auto fn = detail::setting_hooks().frame) fn(dt);
    if (auto fn = detail::menu_hooks().frame) fn(dt);
    if (auto fn = detail::achievement_hooks().frame) fn(dt);
    if (!detail::host().built_project) detail::render_finish_imports();
    detail::render_prune_property_blocks();
    detail::render_give_back_models();
}

void layout_screen_documents() {
    const std::lock_guard lock(detail::services_mutex());
    detail::ui_layout_screen();
}

void prepare_screen_panels(rhi::Format format) {
    const std::lock_guard lock(detail::services_mutex());
    detail::ui_prepare_screen(static_cast<std::uint32_t>(format));
}

// no services lock: the render thread records here while a script may hold it and wait in the gate for this very frame
void draw_screen_panels(rhi::CommandList& cl, std::uint32_t width, std::uint32_t height) { detail::ui_draw_screen(cl, width, height); }
// the render thread, as draw_screen_panels: the render gate keeps the main thread's paint out
void record_screen_uploads(rhi::CommandList& cl) { detail::ui_record_screen_uploads(cl); }
std::uint64_t ui_targets_submitted() noexcept { return detail::ui_targets_value(); }
void set_ui_image_copy_limits(std::uint64_t copy_bytes_per_frame, std::uint64_t staging_bytes) {
    const std::lock_guard lock(detail::services_mutex());
    detail::ui_set_image_copy_limits(copy_bytes_per_frame, staging_bytes);
}
void set_ui_system_font_weights(bool real) {
    const std::lock_guard lock(detail::services_mutex());
    detail::ui_set_system_font_weights(real);
}
namespace {
ui::ImageCopyLimits g_image_copies;  // under the services lock
bool g_font_weights = false;         // under the services lock
constexpr std::string_view kUi[] = {"ui"};
// the bounds of the in-place image copies and the platform font's weights: the family's, the project's `ui` settings over them (manual 13)
void load_ui(const scene::ProjectLoad& p, std::vector<std::string>& issues) {
    ui::ImageCopyLimits limits = ui::image_copy_limits_for_family(p.family);
    ui::SystemFontOptions font;
    float sdf = 0;
    if (const core::json::Value* v = p.find("ui")) {
        sdf = ui::project_sdf_size(*v, issues);
        limits = ui::image_copy_limits_from_json(*v, limits, issues);
        font = ui::system_font_options_from_json(*v, font, issues);
    }
    set_ui_image_copy_limits(limits.copy_bytes_per_frame, limits.staging_bytes);
    set_ui_system_font_weights(font.real_weights);
    const std::lock_guard lock(detail::services_mutex());
    detail::ui_label_options(p.find("ui.world.labels"), issues);
    detail::ui_set_sdf_size(sdf);
    g_image_copies = limits;
    g_font_weights = font.real_weights;
}
core::json::Value effective_ui() {
    const std::lock_guard lock(detail::services_mutex());
    const ui::ImageCopyLimits l = g_image_copies;
    return core::json::Value(core::json::Object{{"ui.image_copy_bytes_per_frame", core::json::Value(static_cast<std::int64_t>(l.copy_bytes_per_frame))},
                                                {"ui.image_staging_bytes", core::json::Value(static_cast<std::int64_t>(l.staging_bytes))},
                                                {"ui.system_font_weights", core::json::Value(g_font_weights)}});
}
JAGE_PROJECT_LOADER("ui", kUi, scene::kClientHosts, "a server paints no UI", &load_ui, &effective_ui);
}  // namespace
ui::ImageCopyLimits ui_image_copy_limits() {
    const std::lock_guard lock(detail::services_mutex());
    return g_image_copies;
}
void set_ui_unbounded_uploads(bool on) {
    const std::lock_guard lock(detail::services_mutex());
    detail::ui_set_unbounded_uploads(on);
}
RenderBindingStats render_binding_stats() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::render_binding_stats();
}
UiImageStats ui_image_stats() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_image_stats();
}
std::string ui_images_pending_names() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_images_pending_names();
}
std::vector<std::string> ui_images_pending_list() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_images_pending_list();
}

void set_render_gate(void (*gate)(void* user), void* user) {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().gate = gate;
    detail::host().gate_user = user;
}

void apply_staged_draws() {
    const std::lock_guard lock(detail::services_mutex());
    if (renderer::Renderer* r = detail::host().renderer) detail::render_apply_staged(*r);
}

std::size_t staged_draws() {
    const std::lock_guard lock(detail::services_mutex());
    const renderer::Renderer* r = detail::host().renderer;
    return r != nullptr ? r->staged_texture_draws() : 0;
}

void set_on_scene_bound(void (*fn)(std::string_view scene_name, const renderer::DrawBindings& draws, void* user), void* user) {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().on_scene_bound = fn;
    detail::host().on_scene_bound_user = user;
}

void set_render_settings(const renderer::RenderSettings& settings) {
    const std::lock_guard lock(detail::services_mutex());
    detail::render_settings(settings);
}

bool boot_scenes(ecs::World& world, std::string_view scene, std::vector<std::string>& issues) {
    const std::lock_guard lock(detail::services_mutex());
    return detail::scenes_boot(handle(world), scene, issues);
}

bool enter_scenes(ecs::World& world, std::vector<scene::MadeScene> scenes, OpenDocuments open, std::string& error) {
    const std::lock_guard lock(detail::services_mutex());
    return detail::scenes_enter(handle(world), std::move(scenes), std::move(open), error);
}

std::vector<std::string> loaded_scenes(ecs::World& world) {
    const std::lock_guard lock(detail::services_mutex());
    return detail::scenes_loaded(handle(world));
}

core::json::Array scene_load_times(ecs::World& world) {
    const std::lock_guard lock(detail::services_mutex());
    return detail::scenes_load_times(handle(world));
}

std::size_t release_unused_assets(ecs::World& world) {
    const std::lock_guard lock(detail::services_mutex());
    const detail::ReleasedAssets r = detail::scenes_release_unused(handle(world));
    detail::render_give_back_models();
    return r.count();
}

void ServicesMutex::lock() {
    mutex_.lock();
    ++detail::t_services_depth;
}

void ServicesMutex::unlock() {
    --detail::t_services_depth;
    mutex_.unlock();
}

bool ServicesMutex::try_lock() {
    if (!mutex_.try_lock()) return false;
    ++detail::t_services_depth;
    return true;
}

std::uint32_t ServicesMutex::held_here() noexcept { return detail::t_services_depth; }

std::unique_lock<ServicesMutex> try_lock_services() { return std::unique_lock(detail::services_mutex(), std::try_to_lock); }
std::unique_lock<ServicesMutex> lock_services() { return std::unique_lock(detail::services_mutex()); }
void keep_world(const ecs::World& world) {
    detail::KeptWorlds& k = detail::kept_worlds();
    const std::lock_guard lock(k.mutex);
    k.worlds.insert(&world);
}

std::unique_lock<ServicesMutex> lock_services_for_frame() {
    if (ServicesMutex::held_here() != 0) {
        core::emit(core::Severity::Error, "scripting", "the frame's hold of the services lock is taken by a thread that already holds it: a waiting world release would never be let in");
        return std::unique_lock(detail::services_mutex());
    }
    const std::uint64_t asked = detail::g_waiters_asked.load(std::memory_order_seq_cst);
    for (std::uint64_t served = detail::g_waiters_served.load(std::memory_order_seq_cst); served < asked; served = detail::g_waiters_served.load(std::memory_order_seq_cst))
        detail::g_waiters_served.wait(served, std::memory_order_seq_cst);
    return std::unique_lock(detail::services_mutex());
}

std::uint64_t services_waiters() noexcept {
    const std::uint64_t served = detail::g_waiters_served.load(std::memory_order_seq_cst);
    return detail::g_waiters_asked.load(std::memory_order_seq_cst) - served;
}

ServicesWaiterCounts services_waiter_counts() noexcept {
    ServicesWaiterCounts counts;
    counts.served = detail::g_waiters_served.load(std::memory_order_seq_cst);
    counts.asked = detail::g_waiters_asked.load(std::memory_order_seq_cst);
    return counts;
}

bool quit_requested(int& code) noexcept {
    const std::lock_guard lock(detail::services_mutex());
    return detail::quit_ready(code);
}

bool quit_watchdog_running() noexcept {
    const std::lock_guard lock(detail::services_mutex());
    return detail::quit_watchdog_running();
}

bool take_quit_refusal() noexcept {
    const std::lock_guard lock(detail::services_mutex());
    const bool refused = detail::host().quit_refused;
    detail::host().quit_refused = false;
    return refused;
}

void request_quit(QuitReason reason, int code, bool askable) noexcept {
    const std::lock_guard lock(detail::services_mutex());
    detail::quit_request(static_cast<int>(reason), code, askable);
}

bool quit_pending() noexcept {
    const std::lock_guard lock(detail::services_mutex());
    return detail::host().quit_state != 0;
}

void set_quit_grace(float seconds) noexcept {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().quit_grace_default_ms = static_cast<int>(std::clamp(seconds, 0.0f, 600.0f) * 1000.0f);
    detail::host().quit_grace_ms = detail::host().quit_grace_default_ms;
}

void set_suspend_save(float seconds) noexcept {
    const std::lock_guard lock(detail::services_mutex());
    detail::host().suspend_save_ms = static_cast<int>(std::clamp(seconds, 0.1f, 30.0f) * 1000.0f + 0.5f);
}

RunSettings run_settings() noexcept {
    const std::lock_guard lock(detail::services_mutex());
    const detail::Host& h = detail::host();
    return {h.editor, h.playing, h.development, h.ui_hot_reload, h.quit_grace_default_ms, h.suspend_save_ms};
}

void restore_run_settings(const RunSettings& settings) noexcept {
    const std::lock_guard lock(detail::services_mutex());
    detail::Host& h = detail::host();
    h.editor = settings.editor;
    h.playing = settings.playing;
    h.development = settings.development;
    h.ui_hot_reload = settings.ui_hot_reload;
    h.quit_grace_default_ms = h.quit_grace_ms = settings.quit_grace_ms;
    h.suspend_save_ms = settings.suspend_save_ms;
}

std::int64_t suspend_save_ns() noexcept {
    const std::lock_guard lock(detail::services_mutex());
    return static_cast<std::int64_t>(detail::host().suspend_save_ms) * 1'000'000;
}

bool notify_suspending(const platform::SuspendNotice&) {
    const std::lock_guard lock(detail::services_mutex());
    if (auto fn = detail::achievement_hooks().save) fn();
    const bool has_handler = (detail::host().suspend_watch & 1u) != 0;
    detail::input_clear_gate();
    if (managed_attached()) (void)managed_control(JAGE_CONTROL_SUSPEND_FRAME);
    if (auto fn = detail::menu_hooks().drain_storage) fn();
    return has_handler;
}

void notify_resumed(std::int64_t) {
    const std::lock_guard lock(detail::services_mutex());
    if (managed_attached()) (void)managed_control(JAGE_CONTROL_SUSPEND_FRAME);
}

bool splash_held(float& timeout_seconds) noexcept {
    const auto& h = detail::host();
    timeout_seconds = h.splash_held ? h.splash_timeout : std::numeric_limits<float>::max();
    return h.splash_held || h.lighting.splash != 0;
}
void release_splash() noexcept {
    detail::host().lighting.splash = 0;
    detail::host().splash_held = false;
    detail::loading_hold(false);
}

namespace {
std::int64_t cover_clock() noexcept {
    const auto fixed = scripting::host_clock();
    return fixed >= 0 ? fixed : platform::monotonic_ns();
}
std::int64_t cover_deadline(float seconds) noexcept {
    const float duration = std::isfinite(seconds) ? std::clamp(seconds, 0.0f, 600.0f) : 30.0f;
    return cover_clock() + static_cast<std::int64_t>(duration * 1000.0f + 0.5f) * 1'000'000;
}
}  // namespace
void show_loading_screen(float timeout_seconds) noexcept {
    const auto lock = lock_services();
    detail::host().screen_end_ns = cover_deadline(timeout_seconds);
}
void hide_loading_screen() noexcept {
    const auto lock = lock_services();
    detail::host().screen_end_ns = -1;
}
void begin_cover(float timeout_seconds) noexcept {
    const auto lock = lock_services();
    detail::host().cover_end_ns = cover_deadline(timeout_seconds);
}
void end_cover() noexcept {
    const auto lock = lock_services();
    detail::host().cover_end_ns = -1;
}
bool cover_active() noexcept {
    const auto lock = lock_services();
    const auto& h = detail::host();
    return h.cover_end_ns >= 0 || h.lighting.cover != 0;
}
void advance_covers() {
    const auto lock = lock_services();
    auto& h = detail::host();
    if (h.screen_end_ns < 0 && h.cover_end_ns < 0) return;
    const auto now = cover_clock();
    if (h.screen_end_ns >= 0 && now >= h.screen_end_ns) {
        h.screen_end_ns = -1;
        h.lighting.screen = 0;
        core::emit(core::Severity::Warning, "player", "loading screen timed out without Application.HideLoadingScreen");
    }
    if (h.cover_end_ns >= 0 && now >= h.cover_end_ns) {
        h.cover_end_ns = -1;
        h.lighting.cover = 0;
        core::emit(core::Severity::Warning, "player", "game cover timed out without Application.EndCover");
    }
}

bool lighting_settled() noexcept {
    const auto lock = lock_services();
    return detail::host().lighting.settled;
}
void wait_for_lighting(std::uint32_t max_frames) noexcept {
    const auto lock = lock_services();
    auto& h = detail::host();
    auto& light = h.lighting;
    const auto frames = std::min(max_frames, kLightingFrameLimit);
    if (h.screen_end_ns >= 0 || !frames) light.screen = frames;
    if (h.cover_end_ns >= 0 || !frames) light.cover = frames;
    if (h.splash_held || !frames) light.splash = frames;
    if (detail::scenes_screen_requested() || !frames) light.scene = frames;
}
bool begin_lighting_frame(bool covered) noexcept {
    const auto lock = lock_services();
    auto& light = detail::host().lighting;
    if (!covered) light.sped_up_frames = 0;
    light.sped_up = covered && light.sped_up_frames < kLightingFrameLimit;
    return light.sped_up;
}
void end_lighting_frame(bool settled, bool worked) noexcept {
    const auto lock = lock_services();
    auto& h = detail::host();
    auto& light = h.lighting;
    light.settled = settled;
    if (std::exchange(light.sped_up, false) && worked) ++light.sped_up_frames;
    // Count from the first draw after each release so the previous camera cannot open the picture.
    const auto tick = [settled](std::uint32_t& left) {
        if (left != 0) left = settled ? 0 : left - 1;
    };
    if (h.screen_end_ns < 0) tick(light.screen);
    if (h.cover_end_ns < 0) tick(light.cover);
    if (!h.splash_held) tick(light.splash);
    if (light.scene && !detail::scenes_screen_requested()) tick(light.scene);
}

LoadingState loading_state() { return detail::loading_snapshot(); }
void set_loading_screen_shown(bool shown) noexcept { detail::loading_shown(shown); }
void set_hidden(bool hidden) noexcept { detail::frames_hidden(hidden); }
void set_world_loading(WorldLoading state, float progress) noexcept { detail::world_loading(state, progress); }
void set_waits_for_ground(bool waits) noexcept { detail::waits_for_ground(waits); }
void bind_world_loading(bool (*now)(void* context), void* context) noexcept { detail::world_loading_source(now, context); }
void set_input_loading(bool loading) noexcept { detail::input_loading(loading); }
void set_input_closed(bool closed) noexcept { detail::input_close(closed); }
bool input_closed() noexcept { return detail::input_is_closed(); }
void set_pointer_view(float origin_x, float origin_y, float scale) noexcept {
    const std::lock_guard lock(detail::services_mutex());
    detail::Host& h = detail::host();
    h.view_x = origin_x;
    h.view_y = origin_y;
    h.view_scale = scale > 0 ? scale : 0.0f;
}
void reset_loading() { detail::loading_reset(); }
bool loading_for_input() noexcept {
    const std::lock_guard lock(detail::services_mutex());
    const auto& h = detail::host();
    return h.screen_end_ns >= 0 || h.cover_end_ns >= 0 ||
           h.lighting.screen || h.lighting.scene || h.lighting.cover ||
           detail::scenes_screen_requested() || detail::scenes_pending();
}
bool loading_screen_wanted() {
    const std::lock_guard lock(detail::services_mutex());
    const auto& h = detail::host();
    return detail::scenes_screen_loads() || h.screen_end_ns >= 0 || h.lighting.screen != 0 || h.lighting.scene != 0;
}
float loading_screen_progress() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::scenes_screen_progress();
}

float lod_bias() noexcept { return detail::g_lod_bias; }
std::uint8_t water_weather_tier() noexcept { return detail::g_water_weather_tier; }
bool freeze_culling() noexcept { return detail::g_freeze_culling.load(std::memory_order_relaxed); }
void apply_script_settings(renderer::RenderSettings& s) noexcept {
    // with a key store bound, the LOD bias and the water tier come through the quality keys
    if (!quality_bound()) {
        s.lod_bias += detail::g_lod_bias - 1.0f;
        if (detail::g_water_weather_tier != 0) s.water_weather_tier = static_cast<renderer::WaterWeatherTier>(detail::g_water_weather_tier);
    }
    s.freeze_culling = s.freeze_culling || freeze_culling();
}

void ui_profile_texts(jage::ui::FontSet& fonts, std::size_t& texts, std::size_t& bytes) {
    const std::lock_guard lock(detail::services_mutex());
    detail::ui_profile_texts(fonts, texts, bytes);
}

std::string ui_markup() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_markup();
}

std::string menu_dump() {
    const std::lock_guard lock(detail::services_mutex());
    if (auto fn = detail::menu_hooks().dump) return fn();
    return "[]";
}

std::string ui_dump() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_dump();
}

std::uint64_t ui_document_of(const ecs::World& world, ecs::Entity entity) {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_document_of_entity(world, entity);
}

ui::Document* ui_document(std::uint64_t id) {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_document_by_id(id);
}

std::vector<UiDocumentInfo> ui_documents() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_documents_info();
}

std::uint32_t ui_reload(std::uint64_t document) {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_documents_reload(document);
}

std::uint64_t ui_documents_revision() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_documents_revision();
}

std::string ui_document_file(std::uint64_t document, std::string_view source) {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_documents_file(document, source);
}

void reset() {
    const std::lock_guard lock(detail::services_mutex());
    detail::gate();  // a render thread may still draw the screen panels this releases
    if (auto fn = detail::achievement_hooks().reset) fn();
    if (auto fn = detail::menu_hooks().reset) fn();
    if (auto fn = detail::setting_hooks().reset) fn();
    detail::ui_reset();
    detail::input_reset();
    detail::scenes_reset();
    detail::host().run.reset();
    detail::render_reset();
    detail::quit_reset();
    detail::quality_run_end();
    detail::host().suspend_watch = 0;
    detail::host().start_pose.reset();
    detail::host().splash_held = false;
    detail::loading_hold(false);
    detail::loading_reset();
    detail::host().screen_end_ns = detail::host().cover_end_ns = -1;
    detail::host().lighting = {};
    detail::loading_shown(false);
    detail::frames_hidden(false);
    detail::input_loading(false);
    detail::host().focused = -1;
    for (auto& slot : detail::host().blur_released_pad_buttons) slot.store(0u, std::memory_order_release);
    detail::host().blur_released_frame.store(detail::Host::kNoBlurFrame, std::memory_order_release);
    platform::set_ignore_unfocused_gamepads(true);
    // a game that ends lets the cursor go
    detail::host().headless = false;
    detail::host().offscreen = false;
    detail::host().in_start_gate = false;
    detail::host().start_refusal = StartRefusal{};
    detail::host().cursor_mode = JAGE_CURSOR_NONE;
    detail::host().cursor_visible = true;
    detail::host().cursor_held = false;
    detail::input_apply_cursor();
}

namespace {
// A game another host of the process plays keeps its services: that host's own end resets them.
void run_end() {
    if (!run_settings().playing) reset();
}
bool quit_source() noexcept {
    int code = 0;
    return quit_requested(code);
}
void cloth_shapes(const ecs::World& world, ecs::Entity entity, const renderer::SkinnedMesh& skin,
                  std::span<const schema::StringId> names, std::vector<renderer::ClothBone>& out) {
    while (world.alive(entity)) {
        if (const auto* shapes = world.get_read<animation::SpringColliders>(entity)) {
            for (const auto& cap : shapes->colliders) {
                const auto it = std::find(names.begin(), names.end(), cap.bone);
                if (it != names.end()) out.push_back({static_cast<std::uint32_t>(it - names.begin()), cap.offset, cap.offset_end, cap.radius});
            }
            break;
        }
        const auto* parent = world.get_read<ecs::Parent>(entity);
        if (!parent) break;
        entity = ecs::Entity::from_id(parent->entity.id);
    }
    for (std::size_t j = 0; j < skin.bones.size(); ++j) {
        const auto bone = ecs::Entity::from_id(skin.bones[j].id);
        const auto* c = world.alive(bone) ? world.get_read<physics::Collider>(bone) : nullptr;
        if (!c || c->shape != physics::ShapeKind::Capsule || c->trigger) continue;
        const float radius = std::abs(c->size.x) * 0.5f;
        const float half = std::max(0.0f, std::abs(c->size.y) * 0.5f - radius);
        const auto axis = scene::Mat4::rotation(c->rotation).transform_point({0, half, 0});
        const auto p = c->center;
        out.push_back({static_cast<std::uint32_t>(j), {p.x - axis.x, p.y - axis.y, p.z - axis.z},
                       {p.x + axis.x, p.y + axis.y, p.z + axis.z}, radius});
    }
}

bool ground_ray(const ecs::World& world, schema::Vec3 from, schema::Vec3 to, schema::Vec3& hit, schema::Vec3& normal) {
    animation::Vec3 at{}, up{};
    if (!animation::detail::probe_static_ground(world, {from.x, from.y, from.z}, {to.x, to.y, to.z}, at, up)) return false;
    hit = {at.x, at.y, at.z};
    normal = {up.x, up.y, up.z};
    return true;
}

void cloth_extension(renderer::Renderer& renderer, bool attach) {
    renderer.set_cloth_source(attach ? &cloth_shapes : nullptr);
}

const bool g_installed = (install(), set_quit_source(&quit_source), set_run_end(&run_end), renderer::register_renderer_extension(&cloth_extension), renderer::register_cloth_ground(&ground_ray), true);
}  // namespace

}  // namespace jage::scripting::bindings
