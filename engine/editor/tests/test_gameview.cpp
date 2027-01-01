#include <cstring>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "canvas_paint.hpp"
#include "../../rhi/tests/forwarding_device.hpp"
#include "package_fixture.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/model_material.hpp"
#include "jage/assets/texture_set.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/csg/body.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/screenshot.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/foreground.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/profile_recording.hpp"
#include "jage/platform/window.hpp"
#include "jage/physics/document_meshes.hpp"
#include "jage/physics/physics.hpp"
#include "jage/player/annotate.hpp"
#include "jage/player/derive_ahead.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/text_layout.hpp"
#include "jage/ui/window_host.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sc = jage::scripting;
namespace ui = jage::ui;

namespace {
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }

// A project whose scene main has a UI document over its top-left quarter in magenta, and a camera when asked.
struct Project {
    jage::test::TempDir dir;
    std::string hud, camera;
    explicit Project(const char* tag) : dir(tag, false) {}
};

constexpr const char* kMagentaQuarter = R"(<UI><VisualElement style="position: absolute; left: 0; top: 0; width: 50%; height: 50%; background-color: #ff00ff"/></UI>)";

bool make_project(Project& out, bool camera, std::string& error, const char* markup = kMagentaQuarter) {
    const std::string& root = out.dir.path();
    if (!jage::scene::Project::create(root, "gameview", error)) return false;
    if (!p::create_directories(p::join(root, "assets/ui"))) { error = "no assets/ui"; return false; }
    if (!p::write_text(p::join(root, "assets/ui/hud.xml"), markup)) { error = "cannot write hud.xml"; return false; }
    ed::Session s;
    s.autosave_enabled = false;
    if (!s.open_project(root, error) || s.open_scene("main", error) == nullptr) return false;
    s.assets()->scan();
    const auto record = s.assets()->find_path("ui/hud.xml");
    if (record == nullptr) { error = "hud.xml did not import"; return false; }
    const ed::CommandResult hud = s.run("entity.create", obj({{"name", j::Value("Hud")}}));
    if (!hud.ok) { error = hud.error; return false; }
    out.hud = hud.value.find("created")->as_string();
    if (!s.run("component.add", obj({{"id", j::Value(out.hud)}, {"type", j::Value("UiDocument")}})).ok ||
        !s.run("property.set", obj({{"id", j::Value(out.hud)}, {"type", j::Value("UiDocument")}, {"field", j::Value("markup")}, {"value", j::Value(record->id.str())}})).ok) {
        error = "the UiDocument did not take its markup";
        return false;
    }
    if (camera) {
        const ed::CommandResult cam = s.run("entity.create", obj({{"name", j::Value("Camera")}}));
        if (!cam.ok || !s.run("component.add", obj({{"id", *cam.value.find("created")}, {"type", j::Value("Camera")}})).ok) { error = "no camera"; return false; }
        out.camera = cam.value.find("created")->as_string();
    }
    if (!s.run("scene.save").ok) { error = "scene.save failed"; return false; }
    s.close_project();  // writes the asset manifest with the markup's id
    s.shutdown();
    return true;
}

// The offscreen editor on the project with the Game tab in front by default.
struct Editor {
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    jage::rhi::LazyPipelineRequest pipelines;
    bool ok = false;
    explicit Editor(const std::string& root, bool threaded = false, bool window = false, const char* first_panel = "game") {
        s.autosave_enabled = false;
        s.open_world_in_background = window;
        app = std::make_unique<ed::EditorApp>(s, true);
        std::string error;
        ok = app->init(error) && app->open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr);
        if (ok && threaded) pipelines.reset(app->device());
        if (ok) { app->set_size(1280, 800); ok = s.run("window.show", obj({{"panel", j::Value(first_panel)}})).ok && app->frame(0.016f); }
        if (!ok) std::printf("    the editor did not start: %s\n", error.c_str());
    }
    ~Editor() {
        pipelines.reset();
        app.reset();
        s.shutdown();
    }
    bool frames(int n) { for (int i = 0; i < n; ++i) if (!app->frame(0.016f)) return false; return true; }
    // the Scene view's frames as a window draws them, each without waiting for its assets
    bool painted(int n) {
        std::string error;
        for (int i = 0; i < n; ++i) {
            if (!app->frame(0.016f) || !ed::scene_view(s).render_now(error, false)) { std::printf("    %s\n", error.c_str()); return false; }
        }
        return true;
    }
    ed::GameView& view() { return ed::game_view(s); }
};

namespace keyboard_now {
p::Modifiers mods;
bool a = false;
p::Modifiers modifiers() { return mods; }
bool key(p::Key k) { return k == p::Key::A && a; }
}  // namespace keyboard_now

// Cmd+Shift+4 over the Game view in Play while A moves the character: the crosshair takes the ups of Command, Shift and A; the game reads none held.
bool screenshot_shortcut_leaves_the_game_nothing_held(p::WindowId window, const std::function<bool(int)>& frames) {
    namespace now = keyboard_now;
    const JageApi& api = sc::api();
    const auto down = [&](p::Key k) { return api.input_key(static_cast<std::uint32_t>(k), JAGE_INPUT_DOWN) == 1; };
    const p::backend::KeyboardProbe before = p::backend::set_keyboard_probe({&now::modifiers, &now::key});
    now::mods = p::Modifiers{};
    now::mods.shift = now::mods.super = true;
    now::a = true;
    for (const p::Key k : {p::Key::A, p::Key::LeftSuper, p::Key::LeftShift}) {
        p::Event e;
        e.type = p::EventType::KeyDown;
        e.window = window;
        e.key = k;
        p::backend::queue_event(e);
    }
    bool ok = frames(1);
    const bool held = down(p::Key::A) && down(p::Key::LeftShift);
    now::mods = p::Modifiers{};
    // the probe lets a modifier go once it denied it for 50 ms
    const std::int64_t give_up = p::monotonic_ns() + 2'000'000'000;
    while (ok && (down(p::Key::LeftShift) || down(p::Key::LeftSuper)) && p::monotonic_ns() < give_up) {
        p::sleep_ns(10'000'000);
        ok = frames(1);
    }
    const bool a_still = down(p::Key::A), shift_after = down(p::Key::LeftShift), command_after = down(p::Key::LeftSuper);
    now::a = false;
    ok = ok && frames(1);
    const bool a_after = down(p::Key::A);
    std::printf("    shortcut over the Game view: held %d; Command and Shift let go: Command %d Shift %d, A %d; A let go: A %d\n", held, command_after, shift_after, a_still, a_after);
    (void)p::backend::set_keyboard_probe(before);
    return ok && held && a_still && !shift_after && !command_after && !a_after;
}

bool magenta(const std::uint8_t* px) { return px[0] > 200 && px[1] < 64 && px[2] > 200; }
bool black(const std::uint8_t* px) { return px[0] < 8 && px[1] < 8 && px[2] < 8; }
const std::uint8_t* at(const std::vector<std::uint8_t>& rgba, std::uint32_t width, std::uint32_t x, std::uint32_t y) { return rgba.data() + (static_cast<std::size_t>(y) * width + x) * 4u; }

bool capture(ed::GameView& v, std::vector<std::uint8_t>& rgba, std::uint32_t& w, std::uint32_t& h) {
    std::string error;
    if (v.render_now(error, &rgba, &w, &h)) return true;
    std::printf("    game view capture: %s\n", error.c_str());
    return false;
}
}  // namespace

JAGE_TEST(gameview, a_still_during_play_takes_the_whole_step_then_both_views_return_to_live_time) {
    if (!jage::test::require_native_backend("the Game and Scene views")) return;
    namespace rn = jage::renderer;
    struct Observe final : rn::RendererFeature {
        double& seconds;
        explicit Observe(double& out) : seconds(out) {}
        std::string_view name() const noexcept override { return "Picture clock"; }
        rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingOpaques; }
        void record(rn::FeatureFrame& frame) override { seconds = frame.settings.time_seconds; }
    };
    Project pr("view-still-clock");
    std::string error;
    if (!make_project(pr, true, error)) { JAGE_CHECK(false); return; }
    double game_time = -1, scene_time = -1;
    Editor e(pr.dir.path());
    if (!e.ok || !e.s.run("play.start").ok || !e.frames(3) || !e.s.simulation()) { JAGE_CHECK(false); return; }
    auto& game = e.view();
    auto& scene = ed::scene_view(e.s);
    scene.use_device(e.app->device());
    scene.set_size(160, 90);
    if (!game.render_now(error) || !scene.render_now(error) || !game.host() || !game.host()->renderer() || !scene.renderer()) {
        JAGE_CHECK(false);
        return;
    }
    game.host()->renderer()->add_feature(std::make_unique<Observe>(game_time));
    scene.renderer()->add_feature(std::make_unique<Observe>(scene_time));
    auto& clock = *e.s.simulation();
    auto state = clock.state();
    state.step = 361;
    JAGE_CHECK(state.base_hz == 30 && clock.restore(state, error) && !e.s.paused());
    clock.present(0, 0.5);
    scene.set_size(192, 108);
    const double live = (12e9 + 0.5 * 33'333'333) / 1e9, whole = clock.elapsed_seconds();
    const auto both = [&](double expected) {
        JAGE_CHECK(game.render_now(error) && scene.render_now(error));
        JAGE_CHECK(game_time == expected && scene_time == expected);
    };
    both(live);
    std::vector<std::uint8_t> pixels;
    std::uint32_t width = 0, height = 0;
    JAGE_CHECK(game.render_whole(error, pixels, width, height) && scene.read_whole(pixels, error));
    JAGE_CHECK(game_time == whole && scene_time == whole && clock.step() == 361);
    both(live);
    e.s.pause(true);
    both(whole);
}

JAGE_TEST(gameview, the_game_tab_shows_the_played_world_on_the_editors_device) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-play");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    JAGE_CHECK(e.s.run("play.start").ok && e.s.playing() && e.frames(3));
    ed::GameView& v = e.view();
    // the embedded host draws the play world on the editor's own device: no window, no device of its own
    JAGE_CHECK(v.host() != nullptr && v.device() == e.app->device() && v.target().valid());
    if (v.host() == nullptr) return;
    JAGE_CHECK(v.host()->presented_world() == e.s.world());
    const j::Value status = e.s.run("game.status").value;
    JAGE_CHECK(status.find("mode")->as_string() == "play" && status.find("documents")->as_int() == 1);
    // the Game tab in the editor's picture shows the frame: its magenta quarter is on the main window's screenshot
    std::vector<std::uint8_t> shot;
    JAGE_CHECK(e.app->screenshot(shot, error));
    std::size_t m = 0;
    for (std::size_t i = 0; i + 3 < shot.size(); i += 4) m += magenta(shot.data() + i) ? 1 : 0;
    const double share = shot.empty() ? 0.0 : static_cast<double>(m) / static_cast<double>(shot.size() / 4);
    std::printf("    play world presented, the editor's picture %.3f magenta\n", share);
    JAGE_CHECK(share > 0.02);
    JAGE_CHECK(e.s.run("play.stop").ok && e.frames(1));
}

// Bug: an editor without a window made the game's renderer at the first Play on the thread that answers its clients, and all of them waited for it.
JAGE_TEST(gameview, a_clients_first_play_makes_the_renderer_beside_the_frames) {
    if (!jage::test::require_native_backend("a client's first Play")) return;
    const jage::test::TempDir dir("client-play-renderer", false), io("client-play-renderer-io");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "demo", error));
    const jage::test::HangDeadline wait(240);
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(dir.path(), error) && s.open_scene("main", error) != nullptr);
    ed::AttachServer server(s, "", p::join(io.path(), "attach.json"), ed::ToolSurface::Full);
    JAGE_CHECK(server.start(error));  // it brings the job system, as in jage editor
    for (int i = 0; i < 5; ++i) JAGE_CHECK(app.frame(0.016f));
    ed::GameView& game = ed::game_view(s);
    const auto press = [&] { const ed::Session::Unattended client(s); return s.run("play.start", obj({{"compile", j::Value(false)}})); };
    jage::core::reset_frame_load_waits();
    ed::CommandResult pressed = press(), answer;
    JAGE_CHECK(pressed.ok && static_cast<bool>(pressed.later));
    double shortest = 1;
    int beside = 0;
    for (; !s.playing() && beside < 5 && wait.open(); p::sleep_ns(1'000'000)) {
        JAGE_CHECK(app.frame(0.016f));
        if (game.renderer_starts()) { ++beside; shortest = std::min(shortest, app.idle_wait()); }
    }
    std::printf("    %d frames while the renderer is made, the loop waits %.1f ms between two\n", beside, shortest * 1e3);
    JAGE_CHECK(beside > 0 && !s.playing() && shortest > 0.01);
    // a stop ends the start at once, its renderer serves the next one
    JAGE_CHECK(s.run("play.stop").ok && pressed.later && pressed.later(s, answer) && !answer.ok && answer.error == s.play_refusal());
    pressed = press();
    JAGE_CHECK(pressed.ok && static_cast<bool>(pressed.later));
    while (!s.playing() && wait.open()) { JAGE_CHECK(app.frame(0.016f)); p::sleep_ns(1'000'000); }
    JAGE_CHECK(pressed.later && pressed.later(s, answer) && answer.ok);
    while (game.host() == nullptr && s.playing() && wait.open()) JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(s.playing() && game.host() != nullptr);
    for (const std::string& cause : jage::core::frame_load_waits().causes) {
        std::printf("    a frame waited: %s\n", cause.c_str());
        JAGE_CHECK(cause.find("the start of a renderer") == std::string::npos);
    }
    JAGE_CHECK(s.run("play.stop").ok);
    s.shutdown();
}

JAGE_TEST(gameview, the_first_play_makes_its_pipelines_beside_the_frames_and_keeps_them_for_derive) {
    if (!jage::test::require_native_backend("the pipelines of Play")) return;
    namespace r = jage::rhi;
    const jage::test::TempDir tmp("play-pipelines");
    const package_fixture::EnvVar cache("JAGE_USER_CACHE_DIR", tmp.child("cache")), archives("JAGE_PIPELINE_CACHE", tmp.child("archives"));
    Project project("play-camera"), other("another-camera");
    std::string error;
    if (!make_project(project, true, error) || !make_project(other, true, error)) { JAGE_CHECK(false); return; }
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    for (const bool client : {true, false}) {
        ed::Session s;
        s.autosave_enabled = false;
        s.open_world_in_background = !client;
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error) && app.open_project(project.dir.path(), error) && (s.active() != nullptr || s.open_scene("main", error)));
        s.start_jobs();
        s.walk_in_background = client;
        for (int i = 0; i < 5; ++i) JAGE_CHECK(app.frame(0.016f));
        ed::GameView& game = ed::game_view(s);
        (void)r::take_noted_objects();
        r::note_objects(true);
        {
            const ed::Session::Unattended attached(s);
            JAGE_CHECK(s.run("play.start", obj({{"compile", j::Value(false)}})).ok);
        }
        unsigned here = 0, beside = 0;
        const auto count = [&] {
            for (const r::NotedObject& o : r::take_noted_objects())
                if (o.kind == "pipeline" || o.kind == "compute pipeline") ++(o.thread == p::current_thread_id() ? here : beside);
        };
        bool counted = false, settled = false;
        const jage::test::HangDeadline wait(240);
        while (wait.open()) {
            count();
            JAGE_CHECK(app.frame(0.016f));
            count();
            const std::string note = s.play_note();
            if (!counted && note.contains("pipelines") && note.contains(" of ")) {
                counted = true;
                const ed::CommandResult status = s.run("play.status");
                const j::Value* step = status.value.find("starting");
                std::printf("    %s\n", note.c_str());
                JAGE_CHECK(status.ok && step && step->as_string() == note);
            }
            if (s.simulation() && s.simulation()->step() && !s.play_starting() && game.stats().renders >= 8 &&
                !game.shader_wait().waiting() && !s.background_running("play-pipelines")) { settled = true; break; }
            p::sleep_ns(1'000'000);
        }
        r::note_objects(false);
        count();
        const r::PipelineCacheStats stored = app.device()->pipeline_cache_stats();
        std::printf("    %s: %u pipelines on the frame, %u beside it, counted %d, stored %u, hits %u\n", client ? "client" : "window", here, beside, counted, stored.stored, stored.hits);
        JAGE_CHECK(s.playing() && settled && here == 0 && beside > 0);
        if (!client) JAGE_CHECK(counted);
        if (app.device()->capabilities().backend == r::Backend::Metal) JAGE_CHECK(stored.stored == 0 && stored.hits == 0);  // a Mac keeps no pipeline archive
        JAGE_CHECK(s.run("play.stop").ok);
    }
    p::set_batch_mode(batch);
    const auto replayed = [&](const Project& from) {
        jage::player::DeriveAheadResult made;
        (void)r::take_noted_objects();
        r::note_objects(true);
        JAGE_CHECK(jage::player::derive_ahead({.project = from.dir.path(), .world = {}, .platform = {}, .shaders_only = true}, made, error));
        r::note_objects(false);
        const auto n = std::ranges::count_if(r::take_noted_objects(), [](const r::NotedObject& o) {
            return (o.kind == "pipeline" || o.kind == "compute pipeline") && o.name == "listed";
        });
        std::printf("    derive replayed %lld pipelines\n", static_cast<long long>(n));
        return n;
    };
    JAGE_CHECK(replayed(project) > 0);
    JAGE_CHECK(replayed(other) == 0);
}

namespace {
// A device of the Game view that the test keeps: `late` counts the pipelines ended on it once the view has let go of it.
class KeptDevice final : public jage::rhi::testing::ForwardingDevice {
public:
    KeptDevice(std::unique_ptr<jage::rhi::Device> inner, const jage::rhi::Device& real) : ForwardingDevice(std::move(inner), "kept"), real_(real) {}
    const jage::rhi::Capabilities& capabilities() const noexcept override { return real_.capabilities(); }
    jage::rhi::PipelineHandle create_graphics_pipeline(const jage::rhi::GraphicsPipelineDesc& d) override {
        const jage::rhi::PipelineHandle made = ForwardingDevice::create_graphics_pipeline(d);
        if (made.valid() && std::string_view(d.name) == "editor-viewport-ids") ++ids;
        return made;
    }
    using ForwardingDevice::destroy;
    void destroy(jage::rhi::PipelineHandle h) override {
        if (let_go) ++late;
        ForwardingDevice::destroy(h);
    }
    std::atomic<int> ids{0}, late{0};
    std::atomic<bool> let_go{false};

private:
    const jage::rhi::Device& real_;
};
}  // namespace

// Bug: the id pass's programs, made with the Game view's renderer, stayed when the view let go of a lost device before its first picture, and ended on that device later.
JAGE_TEST(gameview, a_device_lost_before_the_first_picture_takes_the_id_programs_with_it) {
    constexpr const char* kWhat = "a device lost before the Game view's first picture";
    if (!jage::test::require_native_backend(kWhat)) return;
    std::unique_ptr<jage::rhi::Device> native = jage::test::try_create_native_device("gameview-kept", true);
    if (!jage::test::require_graphics_device(native, kWhat)) return;
    const jage::rhi::Device& real = *native;
    KeptDevice lost(std::move(native), real);
    const jage::test::TempDir dir("lost-before-first-picture", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "demo", error));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    JAGE_CHECK(app.init(error) && app.open_project(dir.path(), error) && s.open_scene("main", error) != nullptr && app.frame(0.016f));
    ed::GameView& game = ed::game_view(s);
    // an editor that serves clients makes the renderer beside its frames; no frame runs here, so no host comes and the app gives the view no device
    s.walk_in_background = true;
    const jage::test::HangDeadline wait(240);
    const auto made = [&](const auto& all) {
        while (!(game.renderer_ready() && all()) && wait.open()) p::sleep_ns(1'000'000);
        return game.renderer_ready() && all() && game.host() == nullptr;
    };
    game.use_device(&lost, {});
    JAGE_CHECK(made([&] { return lost.ids == 2; }));
    game.use_device(nullptr, {});  // what the editor does with a lost device before it frees it
    lost.let_go = true;
    game.use_device(app.device(), {});
    JAGE_CHECK(made([] { return true; }));
    std::printf("    %d id pipelines made on the lost device, %d ended after the view had let go of it\n", lost.ids.load(), lost.late.load());
    JAGE_CHECK(lost.late == 0);
}

// Bug: a serving editor's first Play that starts at once loaded the game's code before the renderer stood, and its Game view stayed empty.
JAGE_TEST(gameview, a_serving_editors_first_play_loads_the_games_code_once_the_renderer_stands) {
    if (!jage::test::require_native_backend("a serving editor's first Play")) return;
    for (const bool client : {false, true}) {
        const jage::test::TempDir dir("serving-play-code", false), io("serving-play-code-io");
        std::string error, text;
        JAGE_CHECK(jage::scene::Project::create(dir.path(), "demo", error));
        {
            ed::Session made;
            made.autosave_enabled = false;
            JAGE_CHECK(made.open_project(dir.path(), error) && made.run("scene.new", obj({{"name", j::Value("other")}})).ok && made.run("scene.save-all").ok);
        }
        // a module that is not there: its error line says when the code was to load
        j::Value doc;
        j::ParseError pe;
        JAGE_CHECK(p::read_text(p::join(dir.path(), "project.json"), text) && j::parse(text, doc, pe));
        j::Value settings = doc.find("settings") != nullptr ? *doc.find("settings") : obj({});
        settings.set("player", obj({{"modules", j::Value(j::Array{j::Value("code/absent")})}}));
        doc.set("settings", settings);
        JAGE_CHECK(p::write_text(p::join(dir.path(), "project.json"), j::write(doc)));
        const jage::test::HangDeadline wait(240);
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error) && app.open_project(dir.path(), error) && s.open_scene("main", error) != nullptr);
        ed::AttachServer server(s, "", p::join(io.path(), "attach.json"), ed::ToolSurface::Full);
        JAGE_CHECK(server.start(error));
        for (int i = 0; i < 5; ++i) JAGE_CHECK(app.frame(0.016f));
        ed::GameView& game = ed::game_view(s);
        const auto loaded = [&] { return std::ranges::any_of(s.console(), [](const auto& e) { return e.message.starts_with("game module ") && e.message.find("code/absent") != std::string::npos; }); };
        ed::CommandResult r, answer;
        if (client) {
            const ed::Session::Unattended nobody(s);
            r = s.run("play.scene", obj({{"name", j::Value("other")}, {"compile", j::Value(false)}}));
        } else {
            r = s.run("play.start", obj({{"compile", j::Value(false)}}));
        }
        JAGE_CHECK(r.ok && static_cast<bool>(r.later) == client && s.playing() != client && !loaded());
        for (; !loaded() && wait.open(); p::sleep_ns(1'000'000)) JAGE_CHECK(app.frame(0.016f));
        std::printf("    %s: the code loads %s\n", client ? "a client's scene" : "a Play at once", game.host() != nullptr ? "with the renderer" : "without a renderer");
        JAGE_CHECK(s.playing() && game.host() != nullptr);
        for (const std::uint64_t before = game.stats().renders; game.stats().renders < before + 2 && wait.open();) JAGE_CHECK(app.frame(0.016f));
        JAGE_CHECK(!client || (r.later && r.later(s, answer) && answer.ok));
        JAGE_CHECK(s.run("play.stop").ok);
        s.shutdown();
    }
}

JAGE_TEST(gameview, edit_mode_draws_the_frame_camera_with_the_documents_and_redraws_only_on_change) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-edit");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    ed::GameView& v = e.view();
    JAGE_CHECK(e.frames(12) && !e.s.playing() && v.host() != nullptr);
    if (v.host() == nullptr) return;
    // Edit Mode presents the edit mirror: no game code, the frame camera and the document over it
    JAGE_CHECK(v.host()->presented_world() == ed::edit_mirror(e.s).world());
    const j::Value status = e.s.run("game.status").value;
    JAGE_CHECK(status.find("mode")->as_string() == "edit" && status.find("frame_camera")->as_int() != 0 && status.find("documents")->as_int() == 1);
    std::vector<std::uint8_t> rgba;
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(capture(v, rgba, w, h) && w > 0 && h > 0);
    if (rgba.empty()) return;
    JAGE_CHECK(magenta(at(rgba, w, w / 8, h / 8)) && !magenta(at(rgba, w, w * 3 / 4, h * 3 / 4)));
    // idle frames draw nothing once the features' histories converged; an edit draws again
    for (int i = 0; i < 60 && v.stale(); ++i) JAGE_CHECK(e.frames(1));
    const std::uint64_t settled = v.stats().renders;
    JAGE_CHECK(e.frames(10) && !v.stale());
    std::printf("    idle: %llu frames drawn over ten\n", static_cast<unsigned long long>(v.stats().renders - settled));
    JAGE_CHECK(v.stats().renders == settled);
    // a camera cut draws a still view again, and that one frame is the cut
    const std::uint32_t cuts = v.host()->renderer()->stats().camera_cuts;
    JAGE_CHECK(e.s.run("game.cut_camera").ok && e.frames(3) && v.stats().renders > settled);
    JAGE_CHECK(v.host()->renderer()->stats().camera_cuts == cuts + 1);
    for (int i = 0; i < 60 && v.stale(); ++i) JAGE_CHECK(e.frames(1));
    JAGE_CHECK(e.s.run("property.set", obj({{"id", j::Value(pr.hud)}, {"type", j::Value("UiDocument")}, {"field", j::Value("sort_order")}, {"value", j::Value(3)}})).ok);
    JAGE_CHECK(v.stale() && e.frames(1) && v.stats().renders > settled);
    const auto line = [&] { return e.app->main_window().doc->root().find("game-occlusion"); };
    JAGE_CHECK(line() == nullptr);
    for (const char* name : {"occlusion_tested", "occlusion_culled", "occlusion_tested_triangles", "occlusion_culled_triangles"})
        JAGE_CHECK(status.find(name) != nullptr && status.find(name)->is_number() && status.find(name)->as_int() == 0);
    JAGE_CHECK(e.s.run("game.configure", obj({{"statistics", j::Value(true)}})).ok && e.frames(3));
    JAGE_CHECK(line() != nullptr && line()->text() == "Occlusion: 0 entries tested, 0 hidden, 0 triangles tested, 0 hidden");
    JAGE_CHECK(e.s.run("game.configure", obj({{"statistics", j::Value(false)}})).ok && e.frames(3) && line() == nullptr);
    // a hidden Game tab draws nothing
    JAGE_CHECK(e.s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && e.frames(2) && !v.visible());
    JAGE_CHECK(e.s.run("game.configure", obj({{"show_on_play", j::Value(false)}})).ok);
    const std::uint64_t hidden = v.stats().renders;
    JAGE_CHECK(e.s.run("property.set", obj({{"id", j::Value(pr.hud)}, {"type", j::Value("UiDocument")}, {"field", j::Value("sort_order")}, {"value", j::Value(4)}})).ok);
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(10) && v.stats().renders == hidden);
    JAGE_CHECK(e.s.run("play.stop").ok && e.s.run("game.configure", obj({{"show_on_play", j::Value(true)}})).ok);
}

namespace {
namespace a = jage::assets;

a::MeshPrimitive quad() {
    a::MeshPrimitive q;
    q.name = "Panel";
    q.positions = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
    q.normals = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
    q.uv0 = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    q.indices = {0, 1, 2, 0, 2, 3};
    q.material = 0;
    q.bounds_min = {-1, -1, 0};
    q.bounds_max = {1, 1, 0};
    a::generate_tangents(q);
    return q;
}

// A project whose scene main has a camera and an entity drawing a model's mesh with the model's material; `mesh` its id.
bool mesh_project(const std::string& root, std::string& mesh, std::string& error, bool collider = false, bool mask = false) {
    if (!jage::scene::Project::create(root, "gameview", error)) return false;
    a::Model model;
    model.meshes = {a::MeshData{"Panel", {quad()}}};
    a::MaterialData red;
    red.name = "Red";
    red.base_color = {0.9f, 0.15f, 0.1f, 1};
    model.materials = {red};
    if (!p::create_directories(p::join(root, "assets/models")) || !p::write_file(p::join(root, "assets/models/panel.glb"), a::save_glb(model))) { error = "cannot write panel.glb"; return false; }
    ed::Session s;
    s.autosave_enabled = false;
    if (!s.open_project(root, error) || s.open_scene("main", error) == nullptr) return false;
    s.assets()->scan();
    std::string material;
    for (const a::AssetRecord& r : s.assets()->records())
        for (const a::SubAsset& sub : r.subassets) { if (sub.name == "mesh:Panel") mesh = sub.id.str(); else if (sub.name == "material:Red") material = sub.id.str(); }
    if (mesh.empty() || material.empty()) { error = "panel.glb did not import its mesh and material"; return false; }
    const ed::CommandResult cam = s.run("entity.create", obj({{"name", j::Value("Camera")}}));
    const ed::CommandResult panel = s.run("entity.create", obj({{"name", j::Value("Panel")}}));
    if (!cam.ok || !panel.ok || !s.run("component.add", obj({{"id", *cam.value.find("created")}, {"type", j::Value("Camera")}})).ok) { error = "no camera"; return false; }
    const j::Value id = *panel.value.find("created");
    if (!s.run("component.add", obj({{"id", id}, {"type", j::Value("Transform")}})).ok || !s.run("component.add", obj({{"id", id}, {"type", j::Value("MeshRenderer")}})).ok ||
        !s.run("property.set", obj({{"id", id}, {"type", j::Value("MeshRenderer")}, {"field", j::Value("mesh")}, {"value", j::Value(mesh)}})).ok ||
        !s.run("property.set", obj({{"id", id}, {"type", j::Value("MeshRenderer")}, {"field", j::Value("material")}, {"value", j::Value(material)}})).ok) {
        error = "the MeshRenderer did not take the mesh and material";
        return false;
    }
    if (collider && (!s.run("component.add", obj({{"id", id}, {"type", j::Value("Collider")}})).ok ||
                     !s.run("property.set", obj({{"id", id}, {"type", j::Value("Collider")}, {"field", j::Value("shape")}, {"value", j::Value("Mesh")}})).ok ||
                     !s.run("property.set", obj({{"id", id}, {"type", j::Value("Collider")}, {"field", j::Value("mesh")}, {"value", j::Value(mesh)}})).ok)) {
        error = "the Collider did not take the mesh";
        return false;
    }
    if (!s.run("scene.save").ok) { error = "scene.save failed"; return false; }
    // a sprite mask in another scene: only the project's scan finds it, the open document does not hold it
    if (mask) {
        if (!s.run("scene.new", obj({{"name", j::Value("masks")}, {"camera_and_light", j::Value(false)}})).ok) { error = "no scene masks"; return false; }
        const ed::CommandResult m = s.run("entity.create", obj({{"name", j::Value("Mask")}}));
        if (!m.ok || !s.run("component.add", obj({{"id", *m.value.find("created")}, {"type", j::Value("SpriteMask")}})).ok || !s.run("scene.save").ok) { error = "no sprite mask"; return false; }
        if (s.open_scene("main", error) == nullptr || !s.run("scene.save").ok) return false;
    }
    s.close_project();
    s.shutdown();
    return true;
}

// mesh_project's panel in an unlit graph's colour: the global _TestTint, or the global texture _TestMap.
bool tint_project(const std::string& root, bool map, std::string& error) {
    namespace sg = jage::shadergraph;
    std::string mesh, property, node, sample, block, id;
    if (!mesh_project(root, mesh, error)) return false;
    sg::Graph g = sg::new_graph("tint", sg::TargetMaterial::Unlit);
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") block = b;
    if (!sg::set_target(g, "render_face", j::Value("both"), error) || !sg::add_property(g, map ? "texture2d" : "vector4", "Tint", map ? "_TestMap" : "_TestTint", property, error) ||
        !sg::set_property(g, property, "declaration", j::Value("global"), error) || !sg::add_node(g, "Property", 0, 0, obj({{"property", j::Value(property)}}), node, error)) return false;
    if (map && (!sg::add_node(g, "SampleTexture2D", 0, 0, obj({}), sample, error) || !sg::connect(g, node, 0, sample, 1, error))) return false;
    if (!sg::connect(g, map ? sample : node, 0, block, 0, error) || !sg::save_graph(p::join(root, "assets/tint.shadergraph.json"), g, error)) return false;
    if (!p::write_text(p::join(root, "assets/tint.material.json"), R"({"format": "jage-material", "version": 1, "name": "tint", "shader": "ShaderGraph", "graph": "tint.shadergraph.json"})")) { error = "no material"; return false; }
    a::Database db(root);
    if (!db.open()) { error = "no database"; return false; }
    db.scan();
    for (const a::AssetRecord& r : db.records()) if (r.path == "tint.material.json") id = r.id.str();
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    if (id.empty() || !db.save() || !doc.load(p::join(root, "scenes/main"), issues)) { error = "the material did not import"; return false; }
    const jage::scene::Entity* panel = doc.find_name("Panel");
    doc.find(panel->id)->components.at("MeshRenderer").set("material", j::Value(id));
    j::Value back{j::Object{}};
    back.set("position", j::Value(j::Array{j::Value(0), j::Value(0), j::Value(2)}));
    doc.find(doc.find_name("Camera")->id)->components["Transform"] = back;  // the panel fills the middle
    if (!doc.save(p::join(root, "scenes/main"), issues)) { error = "no scene"; return false; }
    return true;
}

// The channel the Game view's middle shows alone; -1 without one.
int middle_colour(ed::GameView& v) {
    std::vector<std::uint8_t> rgba;
    std::uint32_t w = 0, h = 0;
    if (!capture(v, rgba, w, h) || rgba.empty()) return -2;
    const std::uint8_t* c = at(rgba, w, w / 2, h / 2);
    for (int i = 0; i < 3; ++i) if (c[i] > c[(i + 1) % 3] + 80 && c[i] > c[(i + 2) % 3] + 80) return i;
    std::printf("    middle %u %u %u\n", c[0], c[1], c[2]);
    return -1;
}

// While it lives, every streamer's reader parks the assets it takes before reading their files.
struct HeldReads {
    HeldReads() { jage::renderer::StreamedAssets::hold_reads(true); }
    ~HeldReads() { jage::renderer::StreamedAssets::hold_reads(false); }
    HeldReads(const HeldReads&) = delete;
    HeldReads& operator=(const HeldReads&) = delete;
};
}  // namespace

JAGE_TEST(gameview, a_load_warns_once_per_source_until_it_ends) {
    ed::ViewLoadWatch watch;
    constexpr std::int64_t second = 1'000'000'000;
    ed::ViewLoads loads{.pending = 2};
    JAGE_CHECK(watch.slow(loads, 0).empty());
    loads.index = true;
    JAGE_CHECK(watch.slow(loads, 10 * second).empty());
    loads.pending = 1;
    JAGE_CHECK(watch.slow(loads, 11 * second) == "await_counts.pending");
    JAGE_CHECK(watch.slow(loads, 21 * second) == "index_under_way");
    JAGE_CHECK(watch.slow(loads, 32 * second).empty());
    JAGE_CHECK(watch.slow({}, 33 * second).empty());
    JAGE_CHECK(watch.slow(loads, 34 * second).empty());
    JAGE_CHECK(watch.slow(loads, 45 * second) == "await_counts.pending, index_under_way");
}

JAGE_TEST(gameview, a_picture_without_a_frame_loop_names_the_assets_it_still_lacks) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-picture-lacks", false);
    std::string mesh, error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(mesh_project(dir.path(), mesh, error) && s.open_project(dir.path(), error) && s.open_scene("main", error) != nullptr);
    ed::GameView& v = ed::game_view(s);
    {
        const HeldReads held;
        JAGE_CHECK(v.render_now(error, nullptr, nullptr, nullptr, false) && v.assets_loading() != 0);
        j::Object answer;
        ed::say_lacks(s, "game", answer);
        JAGE_CHECK(answer.size() == 1 && answer.front().first == "lacks" && answer.front().second.as_string().find(mesh) != std::string::npos);
    }
    JAGE_CHECK(v.render_now(error) && v.assets_loading() == 0);
    j::Object complete;
    ed::say_lacks(s, "game", complete);
    JAGE_CHECK(complete.empty());
    s.shutdown();
}

JAGE_TEST(gameview, the_first_picture_opens_the_published_index_once) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-first-index", false);
    std::string mesh, error;
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(mesh_project(dir.path(), mesh, error) && s.open_project(dir.path(), error) && s.open_scene("main", error) != nullptr);
    using Stream = jage::renderer::StreamedAssets;
    const auto before = Stream::index_opens_held();
    Stream::hold_index_opens(50'000'000, false, true);
    ed::GameView& v = ed::game_view(s);
    std::vector<std::uint8_t> pixels;
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(capture(v, pixels, w, h));
    Stream::hold_index_opens(0);
    const auto opened = Stream::index_opens_held() - before;
    std::printf("    first picture opened the index %llu times, %zu assets pending\n", static_cast<unsigned long long>(opened), v.assets_loading());
    JAGE_CHECK(opened == 1 && v.assets_loading() == 0);
    JAGE_CHECK(v.host() != nullptr && v.host()->renderer() != nullptr && v.host()->renderer()->mesh_parts_bound(std::strtoull(mesh.c_str(), nullptr, 16)));
    s.shutdown();
}

JAGE_TEST(gameview, an_idle_view_settles_after_the_first_upscaled_frame) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-upscaler", false);
    std::string mesh, error;
    JAGE_CHECK(mesh_project(dir.path(), mesh, error));
    jage::scene::Project project;
    JAGE_CHECK(project.open(dir.path(), error));
    project.settings().set("renderer", obj({{"upscaler", j::Value("fsr")}, {"upscaler_mode", j::Value("performance")}}));
    JAGE_CHECK(project.save(error));
    Editor e(dir.path(), true);
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    ed::GameView& v = e.view();
    JAGE_CHECK(e.frames(12));
    if (!v.host() || !v.host()->renderer()) { JAGE_CHECK(false); return; }
    auto& renderer = *v.host()->renderer();
    const auto& status = renderer.upscaler_status();
    if (!jage::renderer::upscaler_refusal(v.device()->capabilities(), jage::renderer::UpscalerBackend::Fsr).empty()) return;
    // the kernels are made on one thread of low priority: until then the view draws at the scaled size and stays stale
    const jage::test::HangDeadline wait(300);
    while (status.preparing && wait.open()) {
        JAGE_CHECK(v.stale() && e.frames(1));
        p::sleep_ns(5'000'000);
    }
    std::printf("    upscaler pipelines made after %llu draws\n", static_cast<unsigned long long>(v.stats().renders));
    while (v.stale() && wait.open()) JAGE_CHECK(e.frames(1));
    std::printf("    Game view settled after %llu draws, phase %u of %u, %s\n", static_cast<unsigned long long>(v.stats().renders),
                renderer.stats().jitter_phase, status.jitter_phases, status.reason.c_str());
    JAGE_CHECK(!v.stale() && status.active == jage::renderer::UpscalerBackend::Fsr && status.jitter_phases >= 30);
    JAGE_CHECK(renderer.stats().history_valid && v.stats().renders >= status.jitter_phases);
    const auto settled = v.stats().renders;
    JAGE_CHECK(e.frames(3) && v.stats().renders == settled);
}

// The Game View's first frame and Play's entry draw while the mesh and material files are unread; they bind as they arrive.
JAGE_TEST(gameview, the_first_frame_and_the_play_entry_wait_for_no_mesh_or_material_file) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-await", false);
    std::string mesh, error;
    JAGE_CHECK(mesh_project(dir.path(), mesh, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    std::optional<HeldReads> held(std::in_place);
    Editor e(dir.path());
    JAGE_CHECK(e.ok && e.frames(2));
    ed::GameView& v = e.view();
    if (!e.ok || v.host() == nullptr || v.host()->renderer() == nullptr) { JAGE_CHECK(false); return; }
    jage::renderer::Renderer& r = *v.host()->renderer();
    const std::uint64_t mid = std::strtoull(mesh.c_str(), nullptr, 16);
    const std::uint64_t renders = v.stats().renders;
    std::printf("    first frames: %llu drawn, mesh bound %d, %zu assets loading\n", static_cast<unsigned long long>(renders), r.mesh_parts_bound(mid) ? 1 : 0, v.assets_loading());
    JAGE_CHECK(renders > 0 && !r.mesh_parts_bound(mid) && v.assets_loading() > 0 && v.stale());
    JAGE_CHECK(e.s.run("game.status").value.find("assets_loading")->as_int() > 0);
    JAGE_CHECK(e.s.run("play.start", obj({{"compile", j::Value(false)}})).ok && e.frames(2));
    JAGE_CHECK(v.host() != nullptr && v.host()->presented_world() == e.s.world() && !r.mesh_parts_bound(mid) && v.assets_loading() > 0);
    held.reset();
    const std::int64_t until = p::monotonic_ns() + 30'000'000'000;
    while (v.assets_loading() > 0 && p::monotonic_ns() < until) JAGE_CHECK(e.frames(1));
    std::printf("    reads released: mesh bound %d, %zu assets loading\n", r.mesh_parts_bound(mid) ? 1 : 0, v.assets_loading());
    JAGE_CHECK(v.assets_loading() == 0 && r.mesh_parts_bound(mid) && r.await_counts().awaited >= 2);
    JAGE_CHECK(e.s.run("play.stop").ok && e.frames(1));
}

// The Scene view's first frames draw while the mesh and material files are unread; they bind as they arrive.
JAGE_TEST(gameview, the_scene_views_first_frame_waits_for_no_mesh_or_material_file) {
    if (!jage::test::require_native_backend("the Scene View")) return;
    const jage::test::TempDir dir("sceneview-await", false);
    std::string mesh, error;
    JAGE_CHECK(mesh_project(dir.path(), mesh, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(dir.path());
    std::optional<HeldReads> held(std::in_place);
    JAGE_CHECK(e.ok && e.s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && e.painted(3));
    ed::SceneView& v = ed::scene_view(e.s);
    if (!e.ok || v.renderer() == nullptr) { std::printf("    the Scene view drew nothing: wanted %d\n", v.wanted() ? 1 : 0); JAGE_CHECK(false); return; }
    jage::renderer::Renderer& r = *v.renderer();
    const std::uint64_t mid = std::strtoull(mesh.c_str(), nullptr, 16);
    std::printf("    first frames: %llu drawn, mesh bound %d, %zu assets loading\n", static_cast<unsigned long long>(v.stats().renders), r.mesh_parts_bound(mid) ? 1 : 0, v.assets_loading());
    JAGE_CHECK(v.stats().renders > 0 && !r.mesh_parts_bound(mid) && v.assets_loading() > 0 && v.stale());
    held.reset();
    const std::int64_t until = p::monotonic_ns() + 30'000'000'000;
    while (v.assets_loading() > 0 && p::monotonic_ns() < until) JAGE_CHECK(e.painted(1));
    std::printf("    reads released: mesh bound %d, %zu assets loading\n", r.mesh_parts_bound(mid) ? 1 : 0, v.assets_loading());
    JAGE_CHECK(v.assets_loading() == 0 && r.mesh_parts_bound(mid));
}

// Bug: `jage editor --headless --screenshot` showed a scene whose files were still being read without them, while viewport.render drew it whole.
JAGE_TEST(gameview, a_headless_picture_waits_for_the_scenes_files_and_shows_what_viewport_render_draws) {
    if (!jage::test::require_native_backend("the Scene View")) return;
    const jage::test::TempDir dir("sceneview-picture", false);
    std::string mesh, error;
    JAGE_CHECK(mesh_project(dir.path(), mesh, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(dir.path());
    std::optional<HeldReads> held(std::in_place);
    JAGE_CHECK(e.ok && e.s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok);
    JAGE_CHECK(e.s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"z", j::Value(2.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(60.0)}})).ok && e.frames(1));
    ed::SceneView& v = ed::scene_view(e.s);
    // the panel's size, which the picture of the window gives the view: the early frame has it too
    if (const jage::ui::Element* panel = e.app->main_window().doc->root().find("viewport-canvas"); panel != nullptr) v.want(panel->box().world.width, panel->box().world.height);
    JAGE_CHECK(e.painted(3));
    if (!e.ok || v.renderer() == nullptr) { std::printf("    the Scene view drew nothing: wanted %d\n", v.wanted() ? 1 : 0); JAGE_CHECK(false); return; }
    const std::uint64_t mid = std::strtoull(mesh.c_str(), nullptr, 16);
    std::vector<std::uint8_t> early, window, shown, rendered;
    JAGE_CHECK(v.read_display(early, error, false) && v.assets_loading() > 0 && !v.renderer()->mesh_parts_bound(mid));
    held.reset();
    // the command line's picture: no frame between the last one and it
    JAGE_CHECK(e.app->screenshot(window, error) && v.read_display(shown, error, false));
    JAGE_CHECK(v.assets_loading() == 0 && v.renderer()->mesh_parts_bound(mid));
    const std::uint32_t w = v.width(), h = v.height();
    JAGE_CHECK(e.s.run("viewport.render", obj({{"width", j::Value(static_cast<double>(w))}, {"height", j::Value(static_cast<double>(h))}})).ok && v.read_display(rendered, error, false));
    const auto off = [](const std::uint8_t* x, const std::uint8_t* y) { return std::max({std::abs(x[0] - y[0]), std::abs(x[1] - y[1]), std::abs(x[2] - y[2])}); };
    std::size_t differing = 0;
    for (std::size_t i = 0; shown.size() == rendered.size() && i + 3 < shown.size(); i += 4) differing += off(&shown[i], &rendered[i]) > 8 ? 1 : 0;
    // a place on the panel beside its middle, where the window draws the icon of the scene's camera
    const std::uint32_t px = w / 2 + 60, py = h / 2 + 60;
    const int arrived = early.size() == shown.size() ? off(at(early, w, px, py), at(shown, w, px, py)) : -1;
    const jage::ui::Element* canvas = e.app->main_window().doc->root().find("viewport-canvas");
    JAGE_CHECK(canvas != nullptr && !shown.empty() && shown.size() == rendered.size());
    if (canvas == nullptr || shown.empty()) return;
    const jage::ui::Rect box = canvas->box().world;
    const float dpi = e.app->main_window().dpi;
    const std::uint32_t x = static_cast<std::uint32_t>(box.x * dpi) + px, y = static_cast<std::uint32_t>(box.y * dpi) + py;
    const int in_window = off(at(window, e.app->main_window().width, x, y), at(shown, w, px, py));
    std::printf("    %ux%u: the panel %d off the early frame, the window %d off the view, %zu pixels off viewport.render\n", w, h, arrived, in_window, differing);
    JAGE_CHECK(arrived > 24 && in_window <= 8 && differing < shown.size() / 4 / 200);
}

// The project's stencil scan runs on a job: the views draw before it answers, and a project with a mask switches to stencil then.
JAGE_TEST(gameview, the_stencil_scan_runs_off_the_frame_and_turns_stencil_on_when_it_answers) {
    if (!jage::test::require_native_backend("the Scene View")) return;
    const jage::test::TempDir dir("sceneview-stencil", false);
    std::string mesh, error;
    JAGE_CHECK(mesh_project(dir.path(), mesh, error, false, true));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    struct HeldScans { HeldScans() { jage::renderer::hold_stencil_jobs(true); } ~HeldScans() { jage::renderer::hold_stencil_jobs(false); } };
    std::optional<HeldScans> held(std::in_place);
    Editor e(dir.path());
    JAGE_CHECK(e.ok && e.s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && e.painted(3));
    ed::SceneView& v = ed::scene_view(e.s);
    if (!e.ok || v.renderer() == nullptr || e.s.active() == nullptr || e.s.active()->name != "main") { std::printf("    the Scene view drew nothing of main: wanted %d\n", v.wanted() ? 1 : 0); held.reset(); JAGE_CHECK(false); return; }
    std::printf("    scan held: %llu drawn, stencil %d\n", static_cast<unsigned long long>(v.stats().renders), v.renderer()->stencil_active() ? 1 : 0);
    JAGE_CHECK(v.stats().renders > 0 && !v.renderer()->stencil_active() && v.stale());
    held.reset();
    const std::int64_t until = p::monotonic_ns() + 30'000'000'000;
    while (!v.renderer()->stencil_active() && p::monotonic_ns() < until) JAGE_CHECK(e.painted(1));
    std::printf("    scan released: stencil %d\n", v.renderer()->stencil_active() ? 1 : 0);
    JAGE_CHECK(v.renderer()->stencil_active());
}

// Bug: a quit right after the first frame waited until the scan had read every scene file of the project (13.8 s on a large world)
JAGE_TEST(gameview, a_quit_after_the_first_frame_stops_the_stencil_scan_between_two_files) {
    if (!jage::test::require_native_backend("the Scene View")) return;
    const jage::test::TempDir dir("sceneview-scan-quit", false);
    std::string mesh, error;
    JAGE_CHECK(mesh_project(dir.path(), mesh, error, false, true));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    struct HeldScans { HeldScans() { jage::renderer::hold_stencil_jobs(true); } ~HeldScans() { jage::renderer::hold_stencil_jobs(false); } };
    std::optional<HeldScans> held(std::in_place);
    auto e = std::make_unique<Editor>(dir.path());
    JAGE_CHECK(e->ok && e->s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && e->painted(1));
    JAGE_CHECK(ed::scene_view(e->s).renderer() != nullptr && !ed::scene_view(e->s).renderer()->stencil_active());
    // the scan stands before a file until it is stopped; a quit that waits for it is let go after 10 s
    std::atomic<bool> gone{false}, waited{false};
    std::thread late([&] {
        for (int i = 0; i < 1000 && !gone.load(); ++i) p::sleep_ns(10'000'000);
        if (!gone.load()) { waited.store(true); jage::renderer::hold_stencil_jobs(false); }
    });
    e.reset();
    gone.store(true);
    late.join();
    JAGE_CHECK(!waited.load());
    held.reset();
    // the stopped scan left no answer behind: the project opened again turns stencil on
    Editor again(dir.path());
    JAGE_CHECK(again.ok && again.s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && again.painted(1));
    ed::SceneView& v = ed::scene_view(again.s);
    const std::int64_t until = p::monotonic_ns() + 30'000'000'000;
    while (v.renderer() != nullptr && !v.renderer()->stencil_active() && p::monotonic_ns() < until) JAGE_CHECK(again.painted(1));
    JAGE_CHECK(v.renderer() != nullptr && v.renderer()->stencil_active());
}

// Play's collider meshes are read on a background job: the editor's frames go on, play's first step waits for them.
JAGE_TEST(gameview, play_reads_its_collider_meshes_off_the_frame_and_steps_once_they_bound) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-colliders", false);
    std::string mesh, error;
    JAGE_CHECK(mesh_project(dir.path(), mesh, error, true));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(dir.path());
    JAGE_CHECK(e.ok && e.frames(2));
    if (!e.ok) return;
    const std::uint64_t mid = std::strtoull(mesh.c_str(), nullptr, 16);
    struct HeldColliders { HeldColliders() { jage::physics::hold_collider_reads(true); } ~HeldColliders() { jage::physics::hold_collider_reads(false); } };
    std::optional<HeldColliders> held(std::in_place);
    JAGE_CHECK(e.s.run("play.start", obj({{"compile", j::Value(false)}})).ok && e.frames(3));
    const std::uint64_t renders = e.view().stats().renders;
    std::printf("    reads held: collider bound %d, loading %d, frames drawn %llu\n", jage::physics::mesh_bound(mid) ? 1 : 0, e.s.colliders_loading() ? 1 : 0, static_cast<unsigned long long>(renders));
    JAGE_CHECK(!jage::physics::mesh_bound(mid) && e.s.colliders_loading() && renders > 0);
    held.reset();
    const std::int64_t until = p::monotonic_ns() + 30'000'000'000;
    while (e.s.colliders_loading() && p::monotonic_ns() < until) JAGE_CHECK(e.frames(1));
    JAGE_CHECK(e.frames(1));
    std::printf("    reads released: collider bound %d, loading %d\n", jage::physics::mesh_bound(mid) ? 1 : 0, e.s.colliders_loading() ? 1 : 0);
    JAGE_CHECK(jage::physics::mesh_bound(mid) && !e.s.colliders_loading());
    JAGE_CHECK(e.s.run("play.stop").ok && e.frames(1));
}

// Bug: Play read its collider meshes through the index file, which a window writes beside the frames, and right after an import found the old mesh.
JAGE_TEST(gameview, a_play_right_after_an_import_collides_with_the_new_mesh) {
    if (!jage::test::require_native_backend("the Game View")) return;
    for (const bool pressed : {true, false}) {  // false: the import comes after the press, so play() finds the index behind
        const jage::test::TempDir dir("gameview-colliders-new", false);
        std::string mesh, error;
        JAGE_CHECK(mesh_project(dir.path(), mesh, error, true));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        Editor e(dir.path());
        JAGE_CHECK(e.ok && e.frames(2));
        if (!e.ok) return;
        e.s.open_world_in_background = true;
        const jage::test::HangDeadline wait(120);
        std::uint64_t seen = ~std::uint64_t{0};
        while (e.s.assets_written() != e.s.assets_revision() && wait.open()) { (void)e.s.publish_assets(seen); JAGE_CHECK(e.frames(1)); p::sleep_ns(1'000'000); }
        a::Model model;
        a::MeshPrimitive wide = quad();
        for (auto& v : wide.positions) { v.x *= 4; v.y *= 4; }
        wide.bounds_min = {-4, -4, 0};
        wide.bounds_max = {4, 4, 0};
        model.meshes = {a::MeshData{"Panel", {wide}}, a::MeshData{"Second", {quad()}}};
        a::MaterialData red;
        red.name = "Red";
        model.materials = {red};
        JAGE_CHECK(p::write_file(p::join(dir.path(), "assets/models/panel.glb"), a::save_glb(model)));
        a::detail::set_save_index_pause([](void*) { p::sleep_ns(300'000'000); }, nullptr);
        { const auto lock = e.s.asset_lock(); e.s.assets()->scan(); }
        e.s.touch("assets");
        JAGE_CHECK(e.s.assets_written() != e.s.assets_revision());
        JAGE_CHECK(pressed ? e.s.run("play.start", obj({{"compile", j::Value(false)}})).ok : e.s.play(error));
        while ((!e.s.playing() || e.s.colliders_loading()) && wait.open()) { JAGE_CHECK(e.frames(1)); p::sleep_ns(1'000'000); }
        // the first step waits for the first picture, whose renderer starts beside the window
        while (e.s.playing() && e.s.simulation()->step() == 0 && wait.open()) { JAGE_CHECK(e.frames(1)); p::sleep_ns(1'000'000); }
        JAGE_CHECK(e.s.playing() && e.s.simulation()->step() > 0);
        a::detail::set_save_index_pause(nullptr, nullptr);
        const auto hit = [&](float x) {
            jage::physics::Hit h;
            return jage::physics::raycast(*e.s.world(), {x, 0, -5}, {0, 0, 1}, 10, h) || jage::physics::raycast(*e.s.world(), {x, 0, 5}, {0, 0, -1}, 10, h);
        };
        if (e.s.playing()) JAGE_CHECK(hit(0) && hit(3));
        JAGE_CHECK(e.s.run("play.stop").ok && e.frames(1));
    }
}

namespace {
// The engine's crate fixture placed in scene main with a sun and a camera that frames it.
bool crate_project(const std::string& root, std::string& error) {
    if (!jage::scene::Project::create(root, "crate", error) || !p::create_directories(p::join(root, "assets/models"))) return false;
    for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png"}) {
        std::vector<std::uint8_t> bytes;
        if (!p::read_file(std::string(JAGE_REPO_ROOT) + "/engine/assets/tests/fixtures/model/" + f, bytes) || !p::write_file(p::join(root, std::string("assets/models/") + f), bytes)) { error = std::string("cannot copy ") + f; return false; }
    }
    ed::Session s;
    s.autosave_enabled = false;
    if (!s.open_project(root, error) || s.open_scene("main", error) == nullptr) return false;
    s.assets()->scan();
    const auto make = [&](const char* name, const char* type, const char* value, const char* transform) {
        const ed::CommandResult c = s.run("entity.create", obj({{"name", j::Value(name)}}));
        if (!c.ok) return false;
        j::Value v, t;
        j::ParseError perr;
        return j::parse(value, v, perr) && j::parse(transform, t, perr) && s.run("component.add", obj({{"id", *c.value.find("created")}, {"type", j::Value(type)}, {"value", v}})).ok &&
               s.run("component.add", obj({{"id", *c.value.find("created")}, {"type", j::Value("Transform")}, {"value", t}})).ok;
    };
    if (!s.run("model.place", obj({{"path", j::Value("models/scene.gltf")}})).ok || !make("Sun", "Light", R"({"$v": 1, "kind": "Directional", "intensity": 1.2})", R"({"position": [-2.0, 3.0, 1.0], "rotation": [-0.3, 0.5, 0.19, 0.79], "scale": [1.0, 1.0, 1.0]})") ||
        !make("View", "Camera", "{}", R"({"position": [0.0, 1.0, 6.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})") || !s.run("scene.save").ok) {
        error = "the crate scene was not made";
        return false;
    }
    s.close_project();
    s.shutdown();
    return true;
}

// While it lives, counts the warnings that a streamer asked for an asset the index on disk lacks, and passes every diagnostic on.
struct MissingEntries {
    jage::core::DiagnosticSink next = nullptr;
    void* next_user = nullptr;
    std::atomic<int> count{0};
    MissingEntries() {
        next = jage::core::diagnostic_sink(&next_user);
        jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
            auto& self = *static_cast<MissingEntries*>(user);
            if (d.message.find("no entry in") != std::string_view::npos && d.message.find("streaming") != std::string_view::npos) self.count.fetch_add(1);
            if (self.next != nullptr) self.next(d, self.next_user);
        }, this);
    }
    ~MissingEntries() { jage::core::replace_diagnostic_sink(next, next_user); }
    MissingEntries(const MissingEntries&) = delete;
    MissingEntries& operator=(const MissingEntries&) = delete;
};

// The Scene view's frames the window's way until nothing is left to draw, then its picture.
bool scene_settled(Editor& e, std::vector<std::uint8_t>& out) {
    ed::SceneView& v = ed::scene_view(e.s);
    std::string error;
    for (const jage::test::HangDeadline deadline(30); deadline.open() && (v.renderer() == nullptr || v.stale());)
        if (!e.app->frame(0.016f) || !v.render_now(error, false)) { std::printf("    %s\n", error.c_str()); return false; }
    return v.read_display(out, error);
}
}  // namespace

// A model imported while the editor is open and placed then: both views' streamers read the index the import wrote.
JAGE_TEST(gameview, a_model_imported_with_the_editor_open_draws_in_the_scene_view_and_the_game_view) {
    if (!jage::test::require_native_backend("the Scene and Game Views")) return;
    const jage::test::TempDir dir("gameview-import-open", false);
    std::string error;
    JAGE_CHECK(crate_project(dir.path(), error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(dir.path());
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(e.ok && e.s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && scene_settled(e, pixels));
    if (!e.ok || ed::scene_view(e.s).renderer() == nullptr || e.view().host() == nullptr) { JAGE_CHECK(false); return; }
    const MissingEntries missing;
    std::vector<std::uint8_t> glb;
    JAGE_CHECK(p::read_file(std::string(JAGE_REPO_ROOT) + "/engine/assets/tests/fixtures/model/scene.glb", glb) && p::write_file(p::join(dir.path(), "assets/models/later.glb"), glb));
    for (const jage::test::HangDeadline deadline(60); deadline.open() && (e.s.assets()->find_path("models/later.glb") == nullptr || !e.s.assets()->find_path("models/later.glb")->imported);) { JAGE_CHECK(e.frames(1)); p::sleep_ns(10'000'000); }
    const auto record = e.s.assets()->find_path("models/later.glb");
    JAGE_CHECK(record != nullptr && e.s.run("model.place", obj({{"path", j::Value("models/later.glb")}})).ok);
    if (record == nullptr) return;
    std::vector<std::uint64_t> meshes;
    for (const jage::assets::SubAsset& sub : record->subassets) if (sub.name.starts_with("mesh:")) meshes.push_back(sub.id.value);
    JAGE_CHECK(!meshes.empty() && scene_settled(e, pixels) && e.view().render_now(error));
    const auto bound = [&](const jage::renderer::Renderer* r) { return r != nullptr && std::all_of(meshes.begin(), meshes.end(), [&](std::uint64_t m) { return r->mesh_parts_bound(m); }); };
    const bool scene = bound(ed::scene_view(e.s).renderer()), game = bound(e.view().host()->renderer());
    std::printf("    later.glb's %zu meshes: Scene view %s, Game view %s; %d streamer reads found no entry in the index on disk\n", meshes.size(), scene ? "bound" : "missing", game ? "bound" : "missing", missing.count.load());
    JAGE_CHECK(scene && game && missing.count.load() == 0);
}

namespace {
// What a game asks of its graphics settings as its code loads, and what the running game draws with.
bool ask(std::string_view key, std::string_view value) {
    return sc::api().quality_set(key.data(), static_cast<std::uint32_t>(key.size()), value.data(), static_cast<std::uint32_t>(value.size()), 0) != 0;
}
std::string drawn_with(std::string_view key) {
    char text[256];
    for (std::uint32_t i = 0; i < sc::api().quality_count(); ++i) {
        if (const std::uint32_t n = sc::api().quality_feature(i, 0, text, sizeof text); n > sizeof text || std::string_view(text, n) != key) continue;
        const std::uint32_t n = sc::api().quality_feature(i, 6, text, sizeof text);
        return n > sizeof text ? std::string() : std::string(text, n);
    }
    return {};
}
struct AsksAtItsStart {
    ed::Session& s;
    bool asks = true, taken = true;
    std::uint64_t hook;
    explicit AsksAtItsStart(ed::Session& session) : s(session) {
        hook = s.add_view_hook([this](ed::Session::ViewEvent at) {
            if (at == ed::Session::ViewEvent::PlayStarted && asks) taken = ask("aa.msaa", "1") && ask("shadows.distance", "37");
        });
    }
    ~AsksAtItsStart() { s.remove_view_hook(hook); }
    [[nodiscard]] static bool drawn() { return drawn_with("aa.msaa") == "1" && std::strtod(drawn_with("shadows.distance").c_str(), nullptr) == 37.0; }
};
// Lit edges aslant before the camera, whichever way it looks: one sample and four draw them differently.
bool lit_cubes(ed::Session& s) {
    const auto cube = [&](double z) { return s.run("object.create", obj({{"kind", j::Value("cube")}, {"position", j::Value(j::Array{j::Value(1.3), j::Value(-0.9), j::Value(z)})}})).ok; };
    return s.run("object.create", obj({{"kind", j::Value("directional-light")}})).ok && cube(-5.0) && cube(5.0);
}
std::size_t apart(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    if (a.size() != b.size()) return std::max(a.size(), b.size());
    std::size_t n = 0;
    for (std::size_t i = 0; i < a.size(); ++i) n += std::abs(a[i] - b[i]) > 2 ? 1u : 0u;
    return n;
}
}  // namespace

// Bugs: a session's first play drew without the graphics settings its code asked, since no host of the Game view was there yet to take them;
// and a view that stays drew on with them after Stop.
JAGE_TEST(gameview, a_play_draws_with_the_graphics_settings_its_code_asks_and_a_view_that_stays_goes_back_at_stop) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-quality");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    const auto settled = [&] {
        for (const jage::test::HangDeadline deadline(60.0); sc::api().quality_change_pending() != 0 && deadline.open();) JAGE_CHECK(e.frames(1));
        return sc::api().quality_change_pending() == 0;
    };
    JAGE_CHECK(lit_cubes(e.s));
    const auto picture = [&] {
        std::vector<std::uint8_t> rgba;
        std::uint32_t w = 0, h = 0;
        for (const jage::test::HangDeadline deadline(60.0); e.view().host() != nullptr && e.view().host()->renderer()->await_counts().pending != 0 && deadline.open();) JAGE_CHECK(e.frames(1));
        JAGE_CHECK(e.frames(30) && capture(e.view(), rgba, w, h) && !rgba.empty());
        return rgba;
    };
    const std::vector<std::uint8_t> edited = picture();
    const std::string msaa = drawn_with("aa.msaa"), distance = drawn_with("shadows.distance");
    JAGE_CHECK(msaa != "1" && std::strtod(distance.c_str(), nullptr) != 37.0);
    std::vector<std::uint8_t> first, again;
    ed::release_game_view(e.s);  // a session whose Game tab was not seen yet
    AsksAtItsStart code(e.s);
    for (int play = 1; play <= 3; ++play) {
        JAGE_CHECK(e.s.run("play.start").ok && e.frames(1));
        JAGE_CHECK(code.taken && e.view().host() != nullptr);
        if (e.view().host() == nullptr) return;
        if (play == 3) JAGE_CHECK(settled());  // this play's view stood before it
        const jage::player::Host* host = e.view().host();
        JAGE_CHECK(code.drawn());
        const std::size_t changes = host->report().quality_changes.size();
        JAGE_CHECK(e.frames(4) && (play == 3 || changes == 0) && host->report().quality_changes.size() == changes && sc::api().quality_change_pending() == 0);
        std::printf("    play %d: msaa %s, shadow distance %s, %zu changes of its host\n", play, drawn_with("aa.msaa").c_str(), drawn_with("shadows.distance").c_str(), changes);
        if (play < 3) (play == 1 ? first : again) = picture();
        if (play == 2) {  // the tab closes and opens in the running play: its next host takes over what the game asked
            ed::release_game_view(e.s);
            JAGE_CHECK(e.frames(2) && e.view().host() != nullptr && code.drawn());
        }
        JAGE_CHECK(e.s.run("play.stop").ok && e.frames(2));
        if (play == 1) ed::release_game_view(e.s);
        if (play != 2) continue;
        // the view stays: nothing but the change of its settings makes it draw
        for (const jage::test::HangDeadline deadline(60.0); e.view().stale() && deadline.open();) JAGE_CHECK(e.frames(1));
        JAGE_CHECK(!e.view().stale() && drawn_with("aa.msaa") == msaa && drawn_with("shadows.distance") == distance);
        const std::size_t from_before = apart(edited, picture()), from_play = apart(edited, again);
        std::printf("    after Stop: msaa %s, shadow distance %s; %zu values differ from the picture before any play, %zu did in the play\n", drawn_with("aa.msaa").c_str(), drawn_with("shadows.distance").c_str(), from_before, from_play);
        JAGE_CHECK(from_play > 200 && from_before * 20 < from_play);
    }
    // a play whose code asks nothing draws the project's values
    code.asks = false;
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2) && settled());
    JAGE_CHECK(drawn_with("aa.msaa") == msaa && drawn_with("shadows.distance") == distance);
    const std::size_t plays_apart = apart(first, again), plain_apart = apart(first, picture());
    std::printf("    the first two plays' pictures differ in %zu values, a play that asks nothing in %zu\n", plays_apart, plain_apart);
    JAGE_CHECK(plain_apart > 200 && plays_apart * 20 < plain_apart);
    JAGE_CHECK(e.s.run("play.stop").ok);
    ed::release_game_view(e.s);
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2) && drawn_with("aa.msaa") == msaa && drawn_with("shadows.distance") == distance);
    JAGE_CHECK(e.s.run("play.stop").ok);
}

// Bug: a play no Game view drew said nothing about the graphics settings its code asked for.
JAGE_TEST(gameview, a_play_no_view_draws_names_the_graphics_settings_it_asked_once) {
    Project pr("gameview-quality-unseen");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(pr.dir.path(), error) && s.open_scene("main", error) != nullptr);
    const auto named = [&] {
        std::size_t lines = 0;
        for (const ed::ConsoleEntry& l : s.console())
            if (l.subsystem == "quality" && l.message.find("no Game view drew this play") != std::string::npos && l.message.find("aa.msaa, shadows.distance") != std::string::npos) lines += l.count;
        return lines;
    };
    AsksAtItsStart code(s);
    for (std::size_t play = 1; play <= 2; ++play) {
        JAGE_CHECK(s.run("play.start").ok);
        JAGE_CHECK(code.taken && named() == play - 1);
        for (int i = 0; i < 3; ++i) s.tick(1.0f / 60.0f);
        JAGE_CHECK(s.run("play.stop").ok && named() == play);
        JAGE_CHECK(s.game_quality().asked().empty());
    }
    code.asks = false;
    JAGE_CHECK(s.run("play.start").ok);
    s.tick(1.0f / 60.0f);
    JAGE_CHECK(s.run("play.stop").ok && named() == 2);
    s.close_project();
    s.shutdown();
}

// A play without a window: the picture taken in it later is drawn with what the game asked at its start.
JAGE_TEST(gameview, a_play_seen_later_draws_with_what_its_code_asked_before) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-quality-later");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(pr.dir.path(), error) && s.open_scene("main", error) != nullptr && lit_cubes(s));
    std::vector<std::uint8_t> asked, plain;
    std::uint32_t w = 0, h = 0;
    const auto picture = [&](std::vector<std::uint8_t>& rgba) {  // once the cubes' assets are there
        int settled = 0;
        for (const jage::test::HangDeadline deadline(60.0); settled < 30 && deadline.open(); settled = ed::game_view(s).host()->renderer()->await_counts().pending == 0 ? settled + 1 : 0) {
            s.tick(1.0f / 60.0f);
            if (!capture(ed::game_view(s), rgba, w, h)) return false;
        }
        return settled == 30;
    };
    {
        const AsksAtItsStart code(s);
        JAGE_CHECK(s.run("play.start").ok);
        JAGE_CHECK(code.taken);
        s.tick(1.0f / 60.0f);
        JAGE_CHECK(capture(ed::game_view(s), asked, w, h) && code.drawn());
        JAGE_CHECK(picture(asked) && s.run("play.stop").ok);
    }
    ed::release_game_view(s);
    JAGE_CHECK(s.run("play.start").ok && picture(plain) && s.run("play.stop").ok);
    std::printf("    the picture differs from one of a play that asks nothing in %zu values\n", apart(asked, plain));
    JAGE_CHECK(apart(asked, plain) > 200);
    s.close_project();
    JAGE_CHECK(!sc::bindings::quality_bound());
    s.shutdown();
}

// The Scene view's light, effects and brightness are its own: the Game tab's picture is the same to the byte whatever they are, and the scene has nothing to save.
JAGE_TEST(gameview, the_scene_views_look_never_reaches_the_games_picture) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-look");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    for (const char* kind : {"directional-light", "cube"}) JAGE_CHECK(e.s.run("object.create", obj({{"kind", j::Value(kind)}})).ok);
    JAGE_CHECK(e.s.run("scene.save").ok);
    ed::GameView& g = e.view();
    ed::SceneView& v = ed::scene_view(e.s);
    v.use_device(e.app->device());
    v.set_size(640, 360);
    const auto pictures = [&](std::vector<std::uint8_t>& game, std::vector<std::uint8_t>& scene) {
        std::uint32_t w = 0, h = 0;
        for (int i = 0; i < 400 && v.stale(); ++i) JAGE_CHECK(v.render_now(error));
        JAGE_CHECK(v.read_display(scene, error) && capture(g, game, w, h) && !game.empty());
    };
    std::vector<std::uint8_t> game, scene, game_now, scene_now;
    pictures(game, scene);
    const std::vector<std::pair<const char*, j::Value>> choices = {
        {"view.effects", obj({{"on", j::Value(false)}})}, {"view.light", obj({{"light", j::Value("neutral")}})}, {"view.effects", obj({{"effect", j::Value("sky")}, {"on", j::Value(true)}})},
        {"view.brightness", obj({{"mode", j::Value("fixed")}})}};
    for (const auto& [command, params] : choices) {
        JAGE_CHECK(e.s.run(command, params).ok && e.frames(1));
        pictures(game_now, scene_now);
        JAGE_CHECK(game_now == game);
    }
    JAGE_CHECK(scene_now != scene && !e.s.has_unsaved_changes());
}

// An event of the played game's window and the frame after it; the offscreen Game view has no window of its own.
void to_the_game(Editor& e, p::EventType type, float x, float y, p::Key key = p::Key::Unknown, bool control = false) {
    jage::player::Host* host = e.view().host();
    JAGE_CHECK(host != nullptr);
    if (host == nullptr) return;
    host->set_window(7);
    p::Event ev{};
    ev.type = type;
    ev.key = key;
    ev.mods.control = control;
    ev.window = 7;
    ev.x = x;
    ev.y = y;
    host->handle_event(ev);
    JAGE_CHECK(e.frames(1));
}
// A play, and its annotation overlay once its first pictures stand.
void annotate_a_play(Editor& e) {
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(3));
    for (const jage::test::HangDeadline wait(20); wait.open() && (!e.s.playing() || e.s.play_starting());) JAGE_CHECK(e.frames(1));
    std::string error;
    JAGE_CHECK(e.frames(3) && e.view().render_now(error));  // Finish the greybox before F9 freezes the picture.
    to_the_game(e, p::EventType::KeyDown, 0, 0, p::Key::F9);
    JAGE_CHECK(e.view().host() != nullptr && e.view().host()->annotate_overlay_open());
}
void pin_in_the_game(Editor& e, float x, float y) { for (const p::EventType t : {p::EventType::MouseMove, p::EventType::MouseDown, p::EventType::MouseUp}) to_the_game(e, t, x, y); }

// The marks of a play stay over its end, never reach another project, and wait on the disk of their own.
JAGE_TEST(gameview, an_annotation_draft_of_a_play_stays_in_its_project) {
    if (!jage::test::require_native_backend("the Game View") || !jage::player::annotate_overlay_built()) return;
    Project one("gameview-draft-a"), two("gameview-draft-b");
    std::string error;
    JAGE_CHECK(make_project(one, true, error) && make_project(two, true, error));
    const auto pins_of_a_play = [&](Editor& e, bool draws, bool waits) -> std::size_t {
        annotate_a_play(e);
        jage::player::Host* host = e.view().host();
        if (host == nullptr) return 0;
        if (draws) pin_in_the_game(e, 200.0f, 200.0f);
        for (const jage::test::HangDeadline wait(20); waits && wait.open() && host->annotate_draft_pins().empty();) JAGE_CHECK(e.frames(1));
        JAGE_CHECK(e.frames(10));
        const std::size_t pins = host->annotate_draft_pins().size();
        to_the_game(e, p::EventType::KeyDown, 0, 0, p::Key::F9);
        JAGE_CHECK(e.s.run("play.stop").ok && e.frames(2));
        return pins;
    };
    {
        Editor e(one.dir.path());
        JAGE_CHECK(e.ok);
        if (!e.ok) return;
        const std::size_t made = pins_of_a_play(e, true, true), kept = pins_of_a_play(e, false, true);
        JAGE_CHECK(e.app->open_project(two.dir.path(), error) && e.frames(2));
        const std::size_t other = pins_of_a_play(e, false, false);
        JAGE_CHECK(e.app->open_project(one.dir.path(), error) && e.frames(2));
        const std::size_t back = pins_of_a_play(e, false, true);
        std::printf("    %zu pin made, %zu in the next play, %zu in another project, %zu back in its own\n", made, kept, other, back);
        JAGE_CHECK(made == 1 && kept == 1 && other == 0 && back == 1);
    }
    Editor e(one.dir.path());
    JAGE_CHECK(e.ok && pins_of_a_play(e, false, true) == 1);
}

// Over a Play that has stopped its overlay takes no key any more, so the editor's own command has to reach the draft.
JAGE_TEST(gameview, a_play_draft_the_disk_refuses_holds_its_project_until_it_is_discarded) {
    if (!jage::test::require_native_backend("the Game View") || !jage::player::annotate_overlay_built()) return;
    for (const bool stopped : {true, false}) {
        Project pr(stopped ? "gameview-refused-over" : "gameview-refused-on");
        std::string error, file;
        JAGE_CHECK(make_project(pr, true, error));
        Editor e(pr.dir.path());
        JAGE_CHECK(e.ok);
        if (!e.ok) return;
        const std::string root = p::join(p::resolved_path(pr.dir.path()), "cache/recovery/annotation-game");
        annotate_a_play(e);
        pin_in_the_game(e, 200.0f, 200.0f);
        std::vector<p::FileInfo> own;
        for (const jage::test::HangDeadline wait(20); wait.open() && (file.empty() || !p::exists(file));) {
            JAGE_CHECK(e.frames(1));
            if (p::list_directory(root, own) && own.size() == 1) file = p::join(p::join(root, own.front().name), "draft.json");
        }
        // a folder at the draft's name refuses every write of it
        JAGE_CHECK(!file.empty() && p::replace_file(file, pr.dir.child("aside.json")) && p::create_directories(file) && p::write_text(p::join(file, "taken"), "x"));
        pin_in_the_game(e, 300.0f, 300.0f);
        to_the_game(e, p::EventType::KeyDown, 0, 0, p::Key::F9);
        if (stopped) JAGE_CHECK(e.s.run("play.stop").ok && e.frames(2));
        const ed::CommandResult refused = e.s.run("project.close");
        JAGE_CHECK(!refused.ok && refused.error.find(file) != std::string::npos && refused.error.find("Game view") != std::string::npos && e.s.has_project());
        JAGE_CHECK(!e.s.run("annotate.discard", obj({{"view", j::Value("scene")}})).ok);
        // with a mark in the Scene view too, the command names the view, and its answer counts that one's marks
        jage::player::annotate::Marks& scene = ed::viewport_annotate_state(e.s).desk.draft.marks;
        if (!stopped) {
            (void)scene.press(0.5f, 0.5f, 640.0f, 360.0f, {});
            (void)scene.release(0.5f, 0.5f, 640.0f, 360.0f, {});
            JAGE_CHECK(scene.pins().size() == 1);
        }
        const ed::CommandResult discarded = e.s.run("annotate.discard", stopped ? obj({}) : obj({{"view", j::Value("game")}}));
        const j::Value *const pins = discarded.value.find("pins"), *const view = discarded.value.find("view");
        JAGE_CHECK(pins != nullptr && pins->as_int() == 0 && view != nullptr && view->as_string() == "game");
        if (!stopped) JAGE_CHECK(e.s.run("annotate.discard").ok && scene.empty());
        const ed::CommandResult closed = e.s.run("project.close");
        std::printf("    with the Play %s: %s\n      annotate.discard: %s, project.close: %s\n", stopped ? "over" : "still on", refused.error.c_str(), discarded.ok ? "discarded" : discarded.error.c_str(),
                    closed.ok ? "closed" : closed.error.c_str());
        JAGE_CHECK(discarded.ok && closed.ok && !e.s.has_project());
    }
}

// The drive was off when the overlay opened, so its draft got no copy, and the tab closed: the marks are in the view's hands alone.
JAGE_TEST(gameview, a_play_draft_without_a_copy_holds_its_project_after_its_host_ended) {
    if (!jage::test::require_native_backend("the Game View") || !jage::player::annotate_overlay_built()) return;
    Project pr("gameview-no-copy");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    const std::string folder(e.s.project()->folder()), root = pr.dir.child("cache/recovery/annotation-game");
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(3));
    for (const jage::test::HangDeadline wait(20); wait.open() && (!e.s.playing() || e.s.play_starting());) JAGE_CHECK(e.frames(1));
    JAGE_CHECK(e.frames(3));
    p::detail::set_volume(folder, "another disk");
    to_the_game(e, p::EventType::KeyDown, 0, 0, p::Key::F9);
    pin_in_the_game(e, 200.0f, 200.0f);
    JAGE_CHECK(e.view().host() != nullptr && e.view().host()->annotate_draft_pins().size() == 1 && e.s.run("play.stop").ok);
    e.view().release();
    const ed::CommandResult refused = e.s.run("project.close");
    p::detail::set_volume({}, {});
    std::printf("    without its drive: %s\n", refused.ok ? "closed" : refused.error.c_str());
    JAGE_CHECK(!refused.ok && refused.error.find("another drive") != std::string::npos && e.s.has_project());
    // the drive is back: the draft gets its copy now, and the next editor finds it
    JAGE_CHECK(e.s.run("project.close").ok && !e.s.has_project());
    std::vector<p::FileInfo> own;
    JAGE_CHECK(p::list_directory(root, own) && own.size() == 1 && p::exists(p::join(p::join(root, own.front().name), "draft.json")));
}

JAGE_TEST(gameview, a_pin_over_the_play_of_another_scene_takes_no_object_of_it) {
    if (!jage::test::require_native_backend("the Game View") || !jage::player::annotate_overlay_built()) return;
    Project pr("gameview-draft-scene");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    const auto cube = [&] { return e.s.run("object.create", obj({{"kind", j::Value("cube")}, {"position", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(-4.0)})}})).ok && e.s.run("scene.save").ok; };
    JAGE_CHECK(cube());
    annotate_a_play(e);
    pin_in_the_game(e, 640.0f, 360.0f);
    to_the_game(e, p::EventType::KeyDown, 0, 0, p::Key::F9);
    JAGE_CHECK(e.s.run("play.stop").ok && e.frames(2));
    JAGE_CHECK(e.s.run("scene.new", obj({{"name", j::Value("other")}})).ok);
    const ed::CommandResult cam = e.s.run("entity.create", obj({{"name", j::Value("Camera")}}));
    JAGE_CHECK(cam.ok && e.s.run("component.add", obj({{"id", *cam.value.find("created")}, {"type", j::Value("Camera")}})).ok && cube());
    annotate_a_play(e);
    pin_in_the_game(e, 660.0f, 400.0f);
    to_the_game(e, p::EventType::KeyDown, 0, 0, p::Key::Enter, true);
    JAGE_CHECK(e.view().host() != nullptr && !e.view().host()->annotate_overlay_open());
    to_the_game(e, p::EventType::KeyDown, 0, 0, p::Key::F9);
    JAGE_CHECK(e.view().host() != nullptr && e.view().host()->annotate_overlay_open());
    pin_in_the_game(e, 660.0f, 400.0f);
    JAGE_CHECK(e.view().host() != nullptr && e.view().host()->annotate_draft_pins().size() == 1);
    to_the_game(e, p::EventType::KeyDown, 0, 0, p::Key::Enter, true);
    JAGE_CHECK(e.s.run("play.stop").ok);
    std::size_t main_pins = 0, other_pins = 0;
    for (const jage::player::annotate::InboxEntry& i : jage::player::annotate::list_inbox(e.s.project_folder(), "project")) {
        const jage::player::annotate::Annotation& a = i.annotation;
        std::string objects;
        for (const jage::player::annotate::Pin& pin : a.pins) objects += pin.pick_3d.has_value() && pin.pick_3d->hit ? 'x' : '-';
        std::printf("    the picture of %s: pins with an object %s\n", a.world.scene.c_str(), objects.c_str());
        if (a.world.scene == "main") { main_pins = a.pins.size(); JAGE_CHECK(objects == "x-"); }
        if (a.world.scene == "other") { other_pins = a.pins.size(); JAGE_CHECK(objects == "x"); }
    }
    JAGE_CHECK(main_pins == 2 && other_pins == 1);
}

JAGE_TEST(gameview, a_hidden_view_gives_its_targets_back_and_draws_the_same_picture_when_shown) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-rest");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    for (const char* kind : {"directional-light", "cube"}) JAGE_CHECK(e.s.run("object.create", obj({{"kind", j::Value(kind)}})).ok);
    ed::GameView& g = e.view();
    ed::SceneView& v = ed::scene_view(e.s);
    v.use_device(e.app->device());
    v.set_size(1280, 720);
    const auto held = [&](std::initializer_list<std::string_view> names) {
        std::uint64_t bytes = 0;
        for (const jage::rhi::MemoryUse& u : e.app->device()->memory_by_name())
            if (!u.deferred && std::find(names.begin(), names.end(), u.name) != names.end()) bytes += u.bytes;
        return bytes;
    };
    const auto show = [&](const char* panel) { return e.s.run("window.show", obj({{"panel", j::Value(panel)}})).ok && e.frames(1); };
    const auto rest = [&](const auto& view) {
        for (const jage::test::HangDeadline deadline(20.0); !view.asleep() && deadline.open();) { JAGE_CHECK(e.frames(1)); p::sleep_ns(20'000'000); }
        // the app's own frames after it let the device destroy what a frame in flight may still read
        for (int i = 0; i < 4; ++i) { JAGE_CHECK(e.frames(1)); e.app->device()->wait_idle(); }
        bool waiting = false;
        for (const jage::rhi::MemoryUse& u : e.app->device()->memory_by_name()) waiting = waiting || (u.deferred && u.bytes > 1'000'000);
        return view.asleep() && !waiting;
    };
    std::vector<std::uint8_t> game, game_again, scene, scene_again;
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(show("viewport") && e.painted(3));
    for (int i = 0; i < 32 && v.stale(); ++i) JAGE_CHECK(v.render_now(error));
    JAGE_CHECK(v.read_display(scene, error));
    JAGE_CHECK(show("game") && capture(g, game, w, h));
    const auto scene_targets = [&] { return held({"editor-viewport", "editor-viewport-ids", "editor-viewport-depth"}); };
    const auto game_targets = [&] { return held({"player-embedded", "player-composite"}); };
    const std::uint64_t both = e.app->device()->allocated_bytes(), atlases = held({"shadow-atlas"});
    JAGE_CHECK(scene_targets() != 0 && game_targets() != 0 && atlases != 0);
    JAGE_CHECK(rest(v) && scene_targets() == 0 && game_targets() != 0 && held({"shadow-atlas"}) * 2 == atlases);
    const std::uint64_t scene_rests = e.app->device()->allocated_bytes();
    JAGE_CHECK(show("viewport"));
    const std::int64_t back = p::monotonic_ns();
    JAGE_CHECK(v.render_now(error, false));
    const double back_ms = static_cast<double>(p::monotonic_ns() - back) / 1e6;
    for (int i = 0; i < 32 && v.stale(); ++i) JAGE_CHECK(v.render_now(error));
    JAGE_CHECK(!v.asleep() && v.read_display(scene_again, error) && scene_again == scene);
    JAGE_CHECK(rest(g) && game_targets() == 0 && !g.target().valid() && scene_targets() != 0);
    const std::uint64_t game_rests = e.app->device()->allocated_bytes();
    JAGE_CHECK(show("game") && capture(g, game_again, w, h) && !g.asleep() && game_again == game);
    std::printf("    both views %.1f MB, the scene at rest %.1f, the game at rest %.1f; the scene's first frame back %.1f ms\n", static_cast<double>(both) / 1e6, static_cast<double>(scene_rests) / 1e6, static_cast<double>(game_rests) / 1e6, back_ms);
}

// Both views draw one world on the app's device: what depends on the world alone is there once (manual 14, "Views at rest").
JAGE_TEST(gameview, the_second_view_adds_no_mesh_and_no_texture_of_the_scene) {
    if (!jage::test::require_native_backend("the Scene and Game Views")) return;
    const jage::test::TempDir dir("gameview-content-once", false);
    std::string error;
    JAGE_CHECK(crate_project(dir.path(), error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    // a texture large enough to be shared in place of the crate's 8 x 8 one
    jage::assets::Image image;
    image.width = image.height = 512;
    image.pixels.resize(512 * 512 * 4, 255);
    for (std::size_t i = 0; i < image.pixels.size(); ++i) if (i % 4 != 3) image.pixels[i] = static_cast<std::uint8_t>((i / 4 % 512) / 2 + i % 4 * 40);
    JAGE_CHECK(p::write_file(p::join(dir.path(), "assets/models/crate_albedo.png"), jage::assets::encode_png(image)));
    Editor e(dir.path(), false, false, "viewport");
    ed::SceneView& v = ed::scene_view(e.s);
    if (e.ok) v.use_device(e.app->device());
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(e.ok && scene_settled(e, pixels) && e.view().host() == nullptr);
    if (!e.ok || v.renderer() == nullptr) { JAGE_CHECK(false); return; }
    const auto held = [&] {
        std::map<std::string, std::uint64_t> bytes;
        for (const jage::rhi::MemoryUse& u : e.app->device()->memory_by_name())
            if (!u.deferred && (u.name == "geometry-pool" || u.name == "mesh-uv23" || u.name == "renderer-texture-derived" || u.name == "renderer-texture-mips" || u.name == "renderer-encoded-array")) bytes[u.name] += u.bytes;
        return bytes;
    };
    const auto one = held();
    JAGE_CHECK(e.s.run("window.show", obj({{"panel", j::Value("game")}})).ok && e.frames(3) && e.view().render_now(error));
    const auto two = held();
    for (const auto& [name, bytes] : one) std::printf("    %s: %.2f MB with the Scene view, %.2f with the Game view beside it\n", name.c_str(), static_cast<double>(bytes) / 1e6, two.contains(name) ? static_cast<double>(two.at(name)) / 1e6 : 0.0);
    JAGE_CHECK(one.size() >= 2 && two == one && e.view().host() != nullptr && &e.view().host()->renderer()->device() == &v.renderer()->device());
}

JAGE_TEST(gameview, a_scene_without_a_camera_is_black_with_its_documents) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-nocamera");
    std::string error;
    JAGE_CHECK(make_project(pr, false, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok && e.frames(2));
    if (!e.ok) return;
    std::vector<std::uint8_t> rgba;
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(capture(e.view(), rgba, w, h));
    if (rgba.empty()) return;
    JAGE_CHECK(magenta(at(rgba, w, w / 8, h / 8)) && black(at(rgba, w, w * 3 / 4, h * 3 / 4)));
    // the tab says so and offers a camera
    jage::ui::Element* line = e.app->main_window().doc->root().find("game-no-camera");
    JAGE_CHECK(line != nullptr && e.app->main_window().doc->root().find("game-add-camera") != nullptr);
    JAGE_CHECK(e.app->main_window().doc->root().find("game-empty") == nullptr);  // its document shows
}

// Bug: Play in a scene without a camera was a black tab without a word
JAGE_TEST(gameview, play_without_a_camera_says_so_and_leads_to_a_camera_that_stays) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-play-nocamera");
    std::string error;
    JAGE_CHECK(make_project(pr, false, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok && e.frames(2));
    if (!e.ok) return;
    const auto find = [&](std::string_view name) { return e.app->main_window().doc->root().find(name); };
    const auto objects = [&] { return e.s.active()->doc->all().size(); };
    const std::size_t before = objects();
    JAGE_CHECK(e.s.run("play.start", obj({{"compile", j::Value(false)}})).ok);
    // frames without a step, as behind a main menu that pauses: the game's Start may still make a camera
    const jage::test::HangDeadline wait(60);
    while (!e.s.playing() && wait.open()) JAGE_CHECK(e.app->frame(0.001f));
    for (int i = 0; i < 3; ++i) JAGE_CHECK(e.app->frame(0.001f));
    JAGE_CHECK(e.s.playing() && e.s.simulation()->step() == 0 && find("game-no-camera") == nullptr);
    if (!e.s.playing()) { std::printf("    the wait is over and no play runs: %s\n", e.s.play_refusal().c_str()); return; }
    JAGE_CHECK(e.frames(4) && e.s.simulation()->step() > 0 && find("game-no-camera") != nullptr);
    // the game makes a camera: the line goes, and comes back without it
    const jage::ecs::Entity own = e.s.world()->create<jage::scene::Transform, jage::renderer::Camera>();
    JAGE_CHECK(e.frames(2) && find("game-no-camera") == nullptr);
    e.s.world()->destroy(own);
    JAGE_CHECK(e.frames(2));
    jage::ui::Element* add = find("game-add-camera");
    JAGE_CHECK(add != nullptr && add->text() == "Stop and Add Camera");
    if (add == nullptr) return;
    add->on_click(*add);
    JAGE_CHECK(!e.s.playing() && e.frames(2) && objects() == before + 1 && find("game-no-camera") == nullptr);
    JAGE_CHECK(e.s.run("edit.undo").ok && e.frames(2) && objects() == before && find("game-no-camera") != nullptr);
}

// Bug: the button made a camera without a Transform, so nobody could move it and it stood inside the first cube
JAGE_TEST(gameview, the_buttons_camera_has_a_place_and_sees_the_first_cube) {
    if (!jage::test::require_native_backend("the Game View")) return;
    for (const bool from_play : {false, true}) {
        Project pr("gameview-add-camera");
        std::string error;
        JAGE_CHECK(make_project(pr, false, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        Editor e(pr.dir.path());
        JAGE_CHECK(e.ok && e.frames(2));
        if (!e.ok) return;
        if (from_play) JAGE_CHECK(e.s.run("play.start", obj({{"compile", j::Value(false)}})).ok && e.frames(4));
        jage::ui::Element* add = e.app->main_window().doc->root().find("game-add-camera");
        JAGE_CHECK(add != nullptr && add->text() == (from_play ? "Stop and Add Camera" : "Add Camera"));
        if (add == nullptr) return;
        add->on_click(*add);
        JAGE_CHECK(!e.s.playing() && e.frames(2));
        const auto place = [&](const char* name, float out[3]) {
            const jage::scene::Entity* made = e.s.active()->doc->find_name(name);
            if (made == nullptr || !made->components.contains("Transform")) return false;
            const j::Value* const at = made->components.find("Transform")->second.find("position");
            if (at == nullptr) return false;
            for (std::size_t i = 0; i < 3; ++i) out[i] = static_cast<float>(at->as_array()[i].as_double());
            return true;
        };
        float camera[3] = {}, cube[3] = {}, right[3], up[3], forward[3];
        JAGE_CHECK(place("Camera", camera) && std::fabs(camera[0] - e.s.camera.x) < 0.01f && std::fabs(camera[1] - e.s.camera.y) < 0.01f && std::fabs(camera[2] - e.s.camera.z) < 0.01f);
        std::vector<std::uint8_t> without, with;
        std::uint32_t w = 0, h = 0;
        const auto played = [&](std::vector<std::uint8_t>& rgba) {
            return e.s.run("play.start", obj({{"compile", j::Value(false)}})).ok && e.frames(4) && capture(e.view(), rgba, w, h) && e.s.run("play.stop").ok && e.frames(2);
        };
        JAGE_CHECK(e.s.run("object.create", obj({{"kind", j::Value("directional-light")}})).ok && played(without));
        JAGE_CHECK(e.s.run("object.create", obj({{"kind", j::Value("cube")}})).ok && place("Cube", cube));
        ed::camera_axes(e.s.camera, right, up, forward);
        JAGE_CHECK((cube[0] - camera[0]) * forward[0] + (cube[1] - camera[1]) * forward[1] + (cube[2] - camera[2]) * forward[2] > 2);
        // Play shows it in the middle of the picture, beside the document in the upper left quarter
        JAGE_CHECK(played(with));
        if (without.empty() || with.size() != without.size()) { JAGE_CHECK(false); return; }
        const std::size_t pixel = (static_cast<std::size_t>(h / 2 - h / 40) * w + w / 2 + h / 40) * 4;
        int apart = 0;
        for (std::size_t i = 0; i < 3; ++i) apart += std::abs(int{with[pixel + i]} - int{without[pixel + i]});
        std::printf("    middle of the picture: %u %u %u without the cube, %u %u %u with it\n", without[pixel], without[pixel + 1], without[pixel + 2], with[pixel], with[pixel + 1], with[pixel + 2]);
        JAGE_CHECK(apart > 30);
    }
}

// Bug: every shape made with Create left a yellow line about a missing material, with a number for a name
JAGE_TEST(gameview, a_made_shape_is_no_warning_and_one_that_lost_its_material_is_named) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-made-shape");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    e.s.install_console_sink();
    std::size_t read = 0;
    const auto said = [&] {
        std::vector<std::string> lines;
        for (; read < e.s.console().size(); ++read) if (const std::string& m = e.s.console()[read].message; m.find("has no material") != std::string::npos) lines.push_back(m);
        for (const std::string& l : lines) std::printf("    %s\n", l.c_str());
        return lines;
    };
    const auto drawn = [&] { return e.frames(2) && ed::scene_view(e.s).render_now(error) && e.view().render_now(error); };
    const auto named = [](const std::vector<std::string>& lines) { return !lines.empty() && std::ranges::all_of(lines, [](const std::string& l) { return l.starts_with("Cube (entity "); }); };
    const ed::CommandResult made = e.s.run("object.create", obj({{"kind", j::Value("cube")}}));
    JAGE_CHECK(made.ok && drawn() && said().empty());
    const j::Value* id = made.value.find("created");
    JAGE_CHECK(id != nullptr);
    if (id == nullptr) return;
    const ed::CommandResult lost = e.s.run("property.set", obj({{"id", *id}, {"type", j::Value("CsgCombine")}, {"field", j::Value("materials")}, {"value", j::Value(j::Array{j::Value("")})}}));
    if (!lost.ok) std::printf("    %s\n", lost.error.c_str());
    JAGE_CHECK(lost.ok && drawn() && named(said()));
    JAGE_CHECK(e.s.run("play.start", obj({{"compile", j::Value(false)}})).ok && drawn() && named(said()));
    JAGE_CHECK(e.s.run("play.stop").ok);
}

JAGE_TEST(gameview, a_scene_whose_code_builds_the_screen_asks_for_play) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-empty", false);
    std::string error;
    JAGE_CHECK(ed::new_project(dir.path(), "Starter", p::join(JAGE_REPO_ROOT, "engine/player/tests/fixtures/portrait"), error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(dir.path());
    JAGE_CHECK(e.ok && e.frames(4));
    if (!e.ok) return;
    const auto note = [&] { return e.app->main_window().doc->root().find("game-empty"); };
    JAGE_CHECK(note() != nullptr && note()->text() == "Press Play to see the app");
    JAGE_CHECK(e.s.run("play.start", obj({{"compile", j::Value(false)}})).ok && e.frames(3) && note() == nullptr);
    JAGE_CHECK(e.s.run("play.stop").ok && e.frames(4) && note() != nullptr);
}

JAGE_TEST(gameview, a_preset_sets_the_target_size_the_scale_and_the_safe_area) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-preset");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    const ed::CommandResult phone = e.s.run("game.configure", obj({{"preset", j::Value("Phone")}}));
    JAGE_CHECK(phone.ok && phone.value.find("width")->as_int() == 1080 && phone.value.find("height")->as_int() == 2400 && std::fabs(phone.value.find("scale")->as_double() - 2.625) < 1e-6);
    JAGE_CHECK(e.frames(2));
    const JageApi& api = sc::api();
    std::printf("    services: %lldx%lld, safe top %lld\n", static_cast<long long>(api.app_get(JAGE_APP_SCREEN_WIDTH)), static_cast<long long>(api.app_get(JAGE_APP_SCREEN_HEIGHT)),
                static_cast<long long>(api.app_get(JAGE_APP_SAFE_AREA_TOP)));
    JAGE_CHECK(api.app_get(JAGE_APP_SCREEN_WIDTH) == 1080 && api.app_get(JAGE_APP_SCREEN_HEIGHT) == 2400);
    JAGE_CHECK(api.app_get(JAGE_APP_SAFE_AREA_TOP) == static_cast<std::int64_t>(std::lround(24 * 2.625)) && api.app_get(JAGE_APP_SCREEN_ORIENTATION) == 1);
    std::vector<std::uint8_t> rgba;
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(capture(e.view(), rgba, w, h) && w == 1080 && h == 2400);
    // a preset of the user persists in the project's preferences; an aspect preset fits the project's size
    JAGE_CHECK(e.s.run("game.preset.add", obj({{"name", j::Value("Square")}, {"kind", j::Value("aspect")}, {"width", j::Value(1)}, {"height", j::Value(1)}})).ok);
    const ed::CommandResult square = e.s.run("game.configure", obj({{"preset", j::Value("Square")}}));
    JAGE_CHECK(square.ok && square.value.find("width")->as_int() == 720 && square.value.find("height")->as_int() == 720 && e.s.run("game.status").value.find("preset")->find("name")->as_string() == "Square");
    JAGE_CHECK(!e.s.run("game.preset.add", obj({{"name", j::Value("Phone")}, {"kind", j::Value("free")}})).ok);
    std::string prefs;
    JAGE_CHECK(p::read_text(e.s.preferences_file(), prefs) && prefs.find("\"Square\"") != std::string::npos);
    JAGE_CHECK(e.s.run("game.preset.remove", obj({{"name", j::Value("Square")}})).ok && e.view().preset().name == "Free");
}

JAGE_TEST(gameview, input_reaches_the_game_only_with_play_focus_in_target_points) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-input");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    ed::GameView& v = e.view();
    // the tab's image: 1280 x 720 target points fitted into 320 x 180 window points at (100, 50)
    JAGE_CHECK(e.s.run("game.configure", obj({{"preset", j::Value("1280x720")}, {"focus_on_play", j::Value(false)}})).ok);
    v.set_area(100, 50, 320, 180);
    JAGE_CHECK(!e.s.run("game.focus", obj({{"on", j::Value(true)}})).ok);  // Edit Mode takes no focus
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2));
    const JageApi& api = sc::api();
    const auto pointer = [&] { JagePointerState st{}; api.input_pointer(&st); return st; };
    // without play focus the game reads nothing of the window (a press into the image would start the focus: the pointer only moves)
    JAGE_CHECK(e.s.run("game.pointer", obj({{"x", j::Value(640)}, {"y", j::Value(360)}})).ok && e.frames(1));
    const JagePointerState closed = pointer();
    std::printf("    unfocused: closed %d, pointer at %.2f %.2f\n", sc::bindings::input_closed(), static_cast<double>(closed.x), static_cast<double>(closed.y));
    JAGE_CHECK(sc::bindings::input_closed() && !v.focused() && closed.x == 0 && closed.y == 0);
    // a click into the image gives the game play focus; from then a target point comes back as that point
    JAGE_CHECK(e.s.run("game.pointer", obj({{"x", j::Value(640)}, {"y", j::Value(360)}, {"state", j::Value("down")}})).ok && e.frames(1));
    JAGE_CHECK(e.s.run("game.pointer", obj({{"x", j::Value(640)}, {"y", j::Value(360)}, {"state", j::Value("up")}})).ok && e.frames(1));
    JAGE_CHECK(v.focused() && !sc::bindings::input_closed());
    JAGE_CHECK(e.s.run("game.pointer", obj({{"x", j::Value(640)}, {"y", j::Value(360)}, {"state", j::Value("down")}})).ok && e.frames(1));
    const JagePointerState open = pointer();
    std::printf("    focused: pointer at %.2f %.2f, buttons %u\n", static_cast<double>(open.x), static_cast<double>(open.y), open.down);
    JAGE_CHECK(std::fabs(open.x - 640) < 0.5f && std::fabs(open.y - 360) < 0.5f && (open.down & 1u) != 0);
    JAGE_CHECK(e.s.run("game.pointer", obj({{"x", j::Value(640)}, {"y", j::Value(360)}, {"state", j::Value("up")}})).ok && e.frames(1));
    // Shift+Escape ends the focus and the editor gets its keys back
    jage::platform::Event esc;
    esc.type = jage::platform::EventType::KeyDown;
    esc.key = jage::platform::Key::Escape;
    esc.mods.shift = true;
    esc.window = v.window();
    JAGE_CHECK(v.take_event(esc) && !v.focused() && sc::bindings::input_closed());
    JAGE_CHECK(e.s.run("game.focus", obj({{"on", j::Value(true)}})).ok && e.s.run("play.stop").ok && !v.focused());
}

// Focus Game view on Play: the game reads a key at once, the editor's single-key shortcut does not fire, Play's own chords still do.
JAGE_TEST(gameview, play_gives_the_game_its_keys_at_once_and_editor_shortcuts_wait) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-focus-on-play");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    ed::GameView& v = e.view();
    const JageApi& api = sc::api();
    const std::uint32_t t = api.input_key_named("T", 1);
    const std::string tool = e.s.tool;
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2));
    JAGE_CHECK(e.s.run("game.key", obj({{"key", j::Value("T")}, {"down", j::Value(true)}})).ok && e.frames(1));
    const std::int32_t down = api.input_key(t, JAGE_INPUT_DOWN);
    std::printf("    after Play: focused %d, gate closed %d, T down %d, tool %s (was %s)\n", v.focused(), sc::bindings::input_closed(), down, e.s.tool.c_str(), tool.c_str());
    JAGE_CHECK(v.focused() && !sc::bindings::input_closed() && down == 1 && e.s.tool == tool);
    JAGE_CHECK(e.s.run("game.key", obj({{"key", j::Value("T")}, {"down", j::Value(false)}})).ok && e.frames(1));
    // the preference is kept per project and answered by game.status
    const ed::CommandResult status = e.s.run("game.status");
    JAGE_CHECK(status.ok && status.value.find("focus_on_play") != nullptr && status.value.find("focus_on_play")->as_bool());
    // Play's key toggles: with the game focused Cmd+P (Ctrl+P) stops Play
    p::Event chord;
    chord.type = p::EventType::KeyDown;
    chord.key = p::Key::P;
    chord.mods.super = true;
    chord.window = v.window();
    e.app->handle_event(chord);
    JAGE_CHECK(!e.s.playing() && e.frames(1) && !v.focused());
    // with the preference off Play leaves the keys to the editor until a click
    JAGE_CHECK(e.s.run("game.configure", obj({{"focus_on_play", j::Value(false)}})).ok && e.s.run("play.start").ok && e.frames(2));
    JAGE_CHECK(!v.focused() && sc::bindings::input_closed());
    JAGE_CHECK(e.s.run("play.stop").ok);
}

// A screenshot shortcut in Play leaves the game of the docked Game view no key held that the keyboard let go.
JAGE_TEST(gameview, a_screenshot_shortcut_in_play_leaves_the_game_no_key_held) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-screenshot-shortcut");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    ed::GameView& v = e.view();
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2) && v.focused());
    JAGE_CHECK(screenshot_shortcut_leaves_the_game_nothing_held(v.window(), [&](int n) { return e.frames(n); }));
    JAGE_CHECK(e.s.run("play.stop").ok);
}

// A click on a button of the game's UI in Play fires it, also the first click into an unfocused view, which gives the focus as well.
JAGE_TEST(gameview, a_click_on_a_game_ui_button_in_play_fires_it) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-ui-click");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error, R"(<UI><Button name="go" text="Go" style="position: absolute; left: 0; top: 0; width: 50%; height: 50%"/></UI>)"));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    ed::GameView& v = e.view();
    JAGE_CHECK(e.s.run("game.configure", obj({{"preset", j::Value("1280x720")}})).ok);
    int clicks = 0;
    jage::ui::Element* button = nullptr;
    const auto watch = [&] {
        bool found = false;
        const auto lock = sc::bindings::lock_services();
        for (const sc::bindings::UiDocumentInfo& d : sc::bindings::ui_documents()) {
            jage::ui::Document* doc = d.world == e.s.world()->id() ? sc::bindings::ui_document(d.document) : nullptr;
            if (doc == nullptr) continue;
            doc->on_event = [&clicks](jage::ui::Element& el, std::string_view what) { if (what == "click" && el.name() == "go") ++clicks; };
            button = doc->root().find("go");
            found = true;
        }
        return found;
    };
    const auto click = [&] {
        return e.s.run("game.pointer", obj({{"x", j::Value(320)}, {"y", j::Value(180)}})).ok && e.frames(1) &&
               e.s.run("game.pointer", obj({{"x", j::Value(320)}, {"y", j::Value(180)}, {"state", j::Value("down")}})).ok && e.frames(1) &&
               e.s.run("game.pointer", obj({{"x", j::Value(320)}, {"y", j::Value(180)}, {"state", j::Value("up")}})).ok && e.frames(2);
    };
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(3) && watch());
    // the image where the tab's canvas lies, as its paint places it in a window
    const jage::ui::Element* canvas = e.app->main_window().doc->root().find("game-canvas");
    JAGE_CHECK(canvas != nullptr);
    if (canvas == nullptr) return;
    const jage::ui::Rect r = canvas->box().world;
    v.set_area(r.x, r.y, r.width, r.height);
    // the pointer over the button hovers it before any click
    JAGE_CHECK(e.s.run("game.pointer", obj({{"x", j::Value(320)}, {"y", j::Value(180)}})).ok && e.frames(2));
    const bool hovered = button != nullptr && button->has_pseudo(jage::ui::Pseudo::Hover);
    JAGE_CHECK(click());
    std::printf("    focused at Play: hovered before a click %d, clicks %d\n", hovered, clicks);
    JAGE_CHECK(hovered);
    JAGE_CHECK(v.focused() && clicks == 1);
    // Shift+Escape gives the keys back; the next click into the image focuses and still reaches the button
    p::Event esc;
    esc.type = p::EventType::KeyDown;
    esc.key = p::Key::Escape;
    esc.mods.shift = true;
    esc.window = v.window();
    JAGE_CHECK(v.take_event(esc) && !v.focused() && e.frames(1));
    JAGE_CHECK(click());
    std::printf("    first click into the unfocused view: focused %d, clicks %d\n", v.focused(), clicks);
    JAGE_CHECK(v.focused() && clicks == 2);
    JAGE_CHECK(e.s.run("play.stop").ok);
}

JAGE_TEST(gameview, typing_in_the_editor_without_play_focus_reaches_no_script) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-typing");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    JAGE_CHECK(e.s.run("game.configure", obj({{"focus_on_play", j::Value(false)}})).ok && e.s.run("play.start").ok && e.frames(2));
    const JageApi& api = sc::api();
    const std::uint32_t space = api.input_key_named("Space", 5);
    char typed[32] = {};
    // keys and text the editor's window gets while the Inspector has the focus
    JAGE_CHECK(e.s.run("game.key", obj({{"key", j::Value("Space")}, {"down", j::Value(true)}})).ok && e.s.run("game.text", obj({{"text", j::Value("abc")}})).ok && e.frames(1));
    const std::int32_t down = api.input_key(space, JAGE_INPUT_DOWN);
    const std::uint32_t text = api.input_text(typed, sizeof typed);
    std::printf("    without focus: Space %d, text %u bytes\n", down, text);
    JAGE_CHECK(down == 0 && text == 0);
    JAGE_CHECK(e.s.run("game.key", obj({{"key", j::Value("Space")}, {"down", j::Value(false)}})).ok && e.frames(1));
    // the same with play focus reaches the game
    JAGE_CHECK(e.s.run("game.focus", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(e.s.run("game.key", obj({{"key", j::Value("Space")}, {"down", j::Value(true)}})).ok && e.s.run("game.text", obj({{"text", j::Value("abc")}})).ok && e.frames(1));
    JAGE_CHECK(api.input_key(space, JAGE_INPUT_DOWN) == 1 && api.input_text(typed, sizeof typed) == 3);
    JAGE_CHECK(e.s.run("game.key", obj({{"key", j::Value("Space")}, {"down", j::Value(false)}})).ok && e.frames(1) && e.s.run("play.stop").ok);
}

// Bug: under --no-code game.key and game.pointer reached the editor's own shortcuts and buttons, which start plays, builds and reloads.
JAGE_TEST(gameview, input_of_a_caller_without_project_code_reaches_the_game_and_never_the_editor) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-no-code");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    ed::McpAllowance no_code;
    no_code.no_code = true;
    ed::McpServer closed(e.s, ed::ToolSurface::Full, no_code), open(e.s);
    const auto call = [](ed::McpServer& server, const char* tool, j::Value args) {
        const j::Value params = obj({{"name", j::Value(tool)}, {"arguments", std::move(args)}});
        return server.handle(j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1)}, {"method", j::Value("tools/call")}, {"params", params}})));
    };
    const auto served = [](const std::string& answer) { return answer.find("\"isError\":false") != std::string::npos; };
    const auto key = [&](ed::McpServer& server, const char* name, bool down) { return call(server, "game.key", obj({{"key", j::Value(name)}, {"down", j::Value(down)}})); };
    const auto play_chord = [&](ed::McpServer& server) {
        bool all = true;
        for (const auto& [name, down] : {std::pair{"LeftControl", true}, {"P", true}, {"P", false}, {"LeftControl", false}}) all = served(key(server, name, down)) && all;
        return all;
    };
    // without play focus the input is refused and Play's chord starts nothing
    JAGE_CHECK(key(closed, "P", true).find("game.key needs play focus") != std::string::npos && e.frames(1) && !e.s.playing());
    JAGE_CHECK(!served(call(closed, "game.text", obj({{"text", j::Value("a")}}))) && !served(call(closed, "game.pointer", obj({{"x", j::Value(1)}, {"y", j::Value(1)}, {"state", j::Value("down")}}))));
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2) && e.view().focused());
    // with it the game reads the key, and a chord the Game view leaves to the editor ends there
    const std::uint32_t t = sc::api().input_key_named("T", 1);
    JAGE_CHECK(served(key(closed, "T", true)) && e.frames(1) && sc::api().input_key(t, JAGE_INPUT_DOWN) == 1);
    JAGE_CHECK(served(key(closed, "T", false)) && play_chord(closed) && e.frames(1) && e.s.playing());
    // Shift+Escape ends the focus between two inputs of one frame: what follows it reaches nobody
    JAGE_CHECK(served(key(closed, "LeftShift", true)) && served(key(closed, "Escape", true)) && served(key(closed, "Escape", false)) && served(key(closed, "LeftShift", false)));
    JAGE_CHECK(play_chord(closed) && e.frames(1) && e.s.playing() && !e.view().focused());
    // the same chord of a server without the option stops the play, as the person's does
    JAGE_CHECK(play_chord(open) && e.frames(1) && !e.s.playing());
    p::reset_injected_input();
}

JAGE_TEST(gameview, a_play_start_keeps_the_renderer_and_its_bound_assets) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-keep");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok && e.frames(3));
    ed::GameView& v = e.view();
    if (v.host() == nullptr || v.host()->renderer() == nullptr) { JAGE_CHECK(false); return; }
    jage::renderer::Renderer* before = v.host()->renderer();
    const jage::renderer::Renderer::AssetCounts a = before->asset_counts();
    // Setup reads the Game View's size: the window binds before the game's code loads
    const JageApi& api = sc::api();
    std::uint32_t tw = 0, th = 0;
    float scale = 1;
    v.target_size(tw, th, scale);
    JAGE_CHECK(e.s.run("play.start").ok);
    JAGE_CHECK(api.app_get(JAGE_APP_SCREEN_WIDTH) == static_cast<std::int64_t>(tw) && api.app_get(JAGE_APP_SCREEN_HEIGHT) == static_cast<std::int64_t>(th));
    JAGE_CHECK(e.frames(3) && v.host() != nullptr && v.host()->renderer() == before && v.host()->presented_world() == e.s.world());
    const jage::renderer::Renderer::AssetCounts b = before->asset_counts();
    std::printf("    meshes %zu->%zu, materials %zu->%zu, textures %zu->%zu, freed %llu/%llu/%llu->%llu/%llu/%llu, rebound %llu->%llu\n", a.meshes, b.meshes, a.materials, b.materials, a.textures, b.textures,
                static_cast<unsigned long long>(a.freed_meshes), static_cast<unsigned long long>(a.freed_materials), static_cast<unsigned long long>(a.freed_textures),
                static_cast<unsigned long long>(b.freed_meshes), static_cast<unsigned long long>(b.freed_materials), static_cast<unsigned long long>(b.freed_textures),
                static_cast<unsigned long long>(a.rebound), static_cast<unsigned long long>(b.rebound));
    JAGE_CHECK(a.meshes == b.meshes && a.materials == b.materials && a.textures == b.textures);
    JAGE_CHECK(a.freed_meshes == b.freed_meshes && a.freed_materials == b.freed_materials && a.freed_textures == b.freed_textures && a.rebound == b.rebound);
    const float tint[] = {1, 2, 3, 4};
    JAGE_CHECK(api.render_set_global("_RunTint", 8, tint) != 0 && e.frames(1));
    const auto live = before->materials().global_words("_RunTint");
    JAGE_CHECK(!live.empty() && live[0] != 0);
    const auto plays = e.s.plays();
    JAGE_CHECK(e.s.run("play.stop").ok);
    JAGE_CHECK(v.host() != nullptr && v.host()->presented_world() == nullptr);
    JAGE_CHECK(e.s.run("play.start").ok && e.s.plays() > plays);
    JAGE_CHECK(v.host() != nullptr && v.host()->presented_world() == e.s.world() && v.host()->renderer() == before);
    const auto cleared = before->materials().global_words("_RunTint");
    JAGE_CHECK(std::all_of(cleared.begin(), cleared.end(), [](std::uint32_t word) { return word == 0; }));
    JAGE_CHECK(e.s.run("play.stop").ok);
}

JAGE_TEST(gameview, rendering_edits_and_undo_follow_both_views_and_show_the_running_override) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-rendering");
    std::string error;
    if (!make_project(pr, true, error)) { JAGE_CHECK(false); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok && e.frames(2) && e.painted(1));
    if (!e.ok) return;
    const auto both = [&](float value) {
        return e.frames(2) && e.painted(1) && e.s.game_quality().active().settings.aa_sharpness == value && ed::scene_view(e.s).aa_sharpness() == value;
    };
    const float original = ed::scene_view(e.s).aa_sharpness();
    const auto set = [&](double value) { return e.s.run("rendering.set", obj({{"key", "aa.sharpness"}, {"value", value}})).ok; };
    JAGE_CHECK(set(0.625) && both(0.625f));
    JAGE_CHECK(e.s.run("edit.undo").ok && both(original));
    JAGE_CHECK(e.s.run("edit.redo").ok && both(0.625f));
    JAGE_CHECK(e.s.run("play.start").ok && set(0.5) && both(0.5f));
    JAGE_CHECK(e.s.game_quality().set("aa.sharpness", "0.4") && e.frames(2));
    const auto result = e.s.run("rendering.list");
    JAGE_CHECK(result.ok);
    if (!result.ok) return;
    bool found = false;
    for (const auto& row : result.value.find("rows")->as_array()) if (row.find("key")->as_string() == "aa.sharpness")
        found = row.find("value")->as_string() == "0.5" && row.find("running") != nullptr && row.find("running")->as_string().starts_with("0.4");
    JAGE_CHECK(found && e.s.run("play.stop").ok);
}

JAGE_TEST(gameview, rendering_shows_the_upscaler_that_drew_and_its_fallback_reason) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-rendering-status");
    std::string error;
    if (!make_project(pr, true, error)) { JAGE_CHECK(false); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok && e.s.run("rendering.set", obj({{"key", "render.upscaler"}, {"value", "xess"}})).ok && e.frames(4));
    auto* host = e.view().host();
    if (host == nullptr || host->renderer() == nullptr) { JAGE_CHECK(false); return; }
    const auto& status = host->renderer()->upscaler_status();
    const auto result = e.s.run("rendering.list");
    const auto* actual = result.value.find("upscaler");
    JAGE_CHECK(result.ok && actual != nullptr && actual->type() == j::Type::Object);
    if (actual == nullptr || actual->type() != j::Type::Object) return;
    JAGE_CHECK(actual->find("active")->as_string() == jage::renderer::upscaler_name(status.active));
    const auto& why = actual->find("reason")->as_string();
    JAGE_CHECK(why.find(status.reason) != std::string::npos);
    if (status.active != jage::renderer::UpscalerBackend::Xess && !status.preparing) JAGE_CHECK(!why.empty());
}

// Bug: a feature added in the editor reached the Scene view alone and stayed there after its undo; the Game View and Play drew without it until the editor started again.
JAGE_TEST(gameview, a_renderer_feature_added_or_undone_reaches_both_views_and_the_next_play) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-features");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok && e.frames(2) && e.painted(1));
    ed::GameView& v = e.view();
    const auto draws = [](jage::renderer::Renderer* r, std::string_view name) { return r != nullptr && std::ranges::any_of(r->features(), [&](const auto& f) { return f->name() == name; }); };
    const auto game = [&](std::string_view name) { return v.host() != nullptr && draws(v.host()->renderer(), name); };
    const auto scene = [&](std::string_view name) { return draws(ed::scene_view(e.s).renderer(), name); };
    const auto add = [&](const char* type) { return e.s.run("renderer_features.add", obj({{"type", j::Value(type)}})).ok; };
    JAGE_CHECK(!game("Ambient Occlusion") && !scene("Ambient Occlusion"));
    JAGE_CHECK(add("AmbientOcclusion") && e.frames(2) && e.painted(1) && game("Ambient Occlusion") && scene("Ambient Occlusion"));
    JAGE_CHECK(e.s.run("edit.undo").ok && e.frames(2) && e.painted(1) && !game("Ambient Occlusion") && !scene("Ambient Occlusion"));
    // no frame between the edit and Play: the new host stands before the game's first step
    JAGE_CHECK(e.s.run("edit.redo").ok && e.s.run("play.start").ok && game("Ambient Occlusion") && v.host()->presented_world() == e.s.world());
    JAGE_CHECK(e.frames(3) && game("Ambient Occlusion") && v.host()->presented_world() == e.s.world());
    // a running game keeps its renderer; the next frame after Stop has the change
    const jage::renderer::Renderer* running = v.host() != nullptr ? v.host()->renderer() : nullptr;
    JAGE_CHECK(add("Decal") && e.frames(2) && v.host() != nullptr && v.host()->renderer() == running && !game("Decal"));
    JAGE_CHECK(e.s.run("play.stop").ok && e.frames(2) && game("Decal"));
    // project.json written by somebody else without the features: the command reads the file before it says what is listed
    jage::scene::Project disk;
    JAGE_CHECK(disk.open(pr.dir.path(), error));
    disk.settings().find("renderer")->set("features", j::Value(j::Array{}));
    JAGE_CHECK(disk.save(error) && add("Decal"));
    JAGE_CHECK(e.frames(2) && e.painted(1) && game("Decal") && scene("Decal") && !game("Ambient Occlusion") && !scene("Ambient Occlusion"));
}

JAGE_TEST(gameview, a_refused_play_and_a_stop_leave_the_view_on_the_mirror_with_its_documents) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-stop");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok && e.frames(2));
    ed::GameView& v = e.view();
    if (v.host() == nullptr) { JAGE_CHECK(false); return; }
    // a Play refused (another is running) never moves the view
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2));
    const std::uint64_t retargets = v.stats().retargets;
    JAGE_CHECK(!e.s.run("play.start").ok && e.frames(1) && v.stats().retargets == retargets && v.host()->presented_world() == e.s.world());
    // stop: back on the mirror, its document shown again in the next frame
    JAGE_CHECK(e.s.run("play.stop").ok && e.frames(2));
    JAGE_CHECK(v.host()->presented_world() == ed::edit_mirror(e.s).world() && e.s.run("game.status").value.find("documents")->as_int() == 1);
    std::vector<std::uint8_t> rgba;
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(capture(v, rgba, w, h) && !rgba.empty() && magenta(at(rgba, w, w / 8, h / 8)));
    // closing the tab releases the host; showing it again makes a new one
    JAGE_CHECK(e.s.run("window.close", obj({{"panel", j::Value("game")}})).ok && e.frames(2) && v.host() == nullptr);
    JAGE_CHECK(e.s.run("window.show", obj({{"panel", j::Value("game")}})).ok && e.frames(2) && v.host() != nullptr);
}

namespace {
// A project of the starter template `game`: camera, sun, the greybox cube and ground (CsgCombine), the HUD document.
bool template_project(const jage::test::TempDir& dir, std::string& error) { return ed::new_project(dir.path(), "Starter", "game", error); }
// Material and shadow tests wait for their own changes. The still-light test covers the full clipmap build.
bool template_without_clipmap(const jage::test::TempDir& dir, std::string& error) {
    jage::scene::Project project;
    if (!template_project(dir, error) || !project.open(dir.path(), error)) return false;
    j::Value* renderer = project.settings().find("renderer");
    if (renderer == nullptr || renderer->type() != j::Type::Object) { error = "the template has no renderer settings"; return false; }
    renderer->set("scene_clipmap", j::Value("off"));
    return project.save(error);
}
int distance(const std::uint8_t* a, const std::uint8_t* b) { return std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]) + std::abs(a[2] - b[2]); }
}  // namespace

JAGE_TEST(gameview, recording_a_template_play_includes_scripts_retarget_and_worker_messages) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-profiler", false);
    std::string error;
    if (!template_project(dir,error)) { JAGE_CHECK(false); return; }
    Editor e(dir.path());
    JAGE_CHECK(e.ok && e.frames(3));
    if (!e.ok) return;
    e.s.jage_program = JAGE_CLI_BINARY;
    JAGE_CHECK(e.s.run("game.render").ok && e.view().host() != nullptr);
    auto& recorder = p::play_recorder();
    if (recorder.busy()) recorder.finish();
    for (const jage::test::HangDeadline drain; recorder.busy() && drain.open();) p::sleep_ns(1'000'000);
    const auto started = e.s.run("play.start");
    JAGE_CHECK(started.ok);
    if (!started.ok) { std::printf("    %s\n",started.error.c_str()); return; }
    JAGE_CHECK(recorder.recording_play());
    std::thread worker([&] { e.s.log(jage::core::Severity::Info,"worker","Recorded before tick"); });
    worker.join();
    jage::core::profile_point(jage::core::TraceKind::Log,"Before first tick","main");
    for (const jage::test::HangDeadline wait(180); wait.open() && (!e.s.play_frames() || e.s.awaiting_profile_picture()) && e.s.play_refusal().empty();) {
        if (!e.frames(1)) break;
        p::sleep_ns(8'000'000);
    }
    JAGE_CHECK(e.s.play_frames() > 0);
    recorder.finish();
    for (const jage::test::HangDeadline drain; recorder.busy() && drain.open();) p::sleep_ns(1'000'000);
    p::Recording capture;
    JAGE_CHECK(!recorder.busy() && p::read_recording(recorder.path(),capture,error));
    JAGE_CHECK(capture.first_picture > 0 && capture.result == p::RecordingEnd::Complete);
    JAGE_CHECK(std::any_of(capture.rows.begin(),capture.rows.end(),[&](const auto& r) {
        return r.kind == jage::core::TraceKind::Zone && std::string_view(r.name) == "editor.gameview.render" && r.end <= capture.first_picture;
    }));
    using Kind = jage::core::TraceKind;
    for (const auto* name : {"Make the play world","Start audio output","Start .NET","Load the game code","Game view and textures","First picture"}) {
        const auto found = std::any_of(capture.rows.begin(),capture.rows.end(),[&](const auto& row) {
            return row.kind == Kind::Step && std::string_view(row.name) == name && row.start <= capture.first_picture;
        });
        if (!found) std::printf("    missing Play step %s\n",name);
        JAGE_CHECK(found);
    }
    int messages = 0;
    bool marker = false;
    for (const auto& row : capture.rows) if (row.kind == Kind::Log) {
        if (std::string_view(row.name) == "Before first tick") marker = true;
        if (std::string_view(row.name) == "Recorded before tick") { JAGE_CHECK(!marker); ++messages; }
    }
    JAGE_CHECK(marker && messages == 1);
    e.s.stop();
}

JAGE_TEST(gameview, edit_mode_shows_the_templates_greybox_as_play_does) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-template", false);
    std::string error;
    JAGE_CHECK(template_project(dir, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(dir.path());
    JAGE_CHECK(e.ok && e.frames(3));
    if (!e.ok) return;
    std::vector<std::uint8_t> edit, play;
    std::uint32_t w = 0, h = 0, pw = 0, ph = 0;
    JAGE_CHECK(capture(e.view(), edit, w, h));
    // play builds the combines on a job of its clock: the frames until it shows them
    JAGE_CHECK(e.s.run("play.start", obj({{"compile", j::Value(false)}})).ok && e.frames(30));
    JAGE_CHECK(capture(e.view(), play, pw, ph) && pw == w && ph == h);
    JAGE_CHECK(e.s.run("play.stop").ok);
    if (edit.empty() || play.empty()) return;
    // the cube stands in the frame's centre, the sky above it
    const std::uint8_t* centre = at(edit, w, w / 2, h / 2);
    const std::uint8_t* sky = at(edit, w, w / 2, h / 20);
    std::printf("    centre edit %u %u %u, play %u %u %u, sky %u %u %u\n", centre[0], centre[1], centre[2], at(play, w, w / 2, h / 2)[0], at(play, w, w / 2, h / 2)[1], at(play, w, w / 2, h / 2)[2], sky[0], sky[1], sky[2]);
    const auto* played = at(play, w, w / 2, h / 2);
    JAGE_CHECK(centre[0] > centre[2] && played[0] > played[2]);
    JAGE_CHECK(distance(centre, sky) > 60 && distance(centre, played) < 24);
}

// The Scene view through the game's camera shows the greybox as the Game View does, and both draw one set of render children.
JAGE_TEST(gameview, the_scene_view_shows_the_greybox_as_the_game_view_does) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-greybox", false);
    std::string error;
    JAGE_CHECK(template_project(dir, error));
    // the HUD stands in the Game View only and would cover samples
    JAGE_CHECK(jage::platform::write_text(dir.child("assets/ui/hud.xml"), "<UI><VisualElement name=\"root\"/></UI>\n"));
    Editor e(dir.path());
    JAGE_CHECK(e.ok && e.frames(3));
    if (!e.ok) return;
    std::vector<std::uint8_t> game, scene;
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(capture(e.view(), game, w, h));
    ed::SceneView& v = ed::scene_view(e.s);
    v.use_device(e.app->device());
    v.set_size(w, h);
    e.s.overlays = false;
    e.s.select({}, {});
    JAGE_CHECK(e.s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(2.2)}, {"z", j::Value(5.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(2 * std::asin(-0.11320321261882782))}, {"fov", j::Value(50.0)}})).ok);
    for (int i = 0; i < 32 && (i == 0 || v.stale()); ++i) JAGE_CHECK(v.render_now(error));
    JAGE_CHECK(v.read_display(scene, error) && scene.size() == game.size());
    if (scene.size() != game.size()) return;
    std::size_t greybox = 0, off = 0;
    int worst = 0;
    for (std::uint32_t y = 4; y < h; y += 24)
        for (std::uint32_t x = 4; x < w; x += 24) {
            std::vector<jage::scene::LocalId> hits;
            JAGE_CHECK(v.pick(x, y, 1, 1, hits, error));
            if (hits.size() != 1 || !e.s.active()->doc->find(hits[0])->components.contains("CsgCombine")) continue;
            ++greybox;
            const int d = distance(at(scene, w, x, y), at(game, w, x, y));
            worst = std::max(worst, d);
            off += d > 9 ? 1u : 0u;
        }
    const std::uint8_t *sc = at(scene, w, w / 2, h / 2), *gc = at(game, w, w / 2, h / 2);
    std::printf("    %zu greybox samples, %zu off, worst %d; centre scene %u %u %u, game %u %u %u\n", greybox, off, worst, sc[0], sc[1], sc[2], gc[0], gc[1], gc[2]);
    JAGE_CHECK(greybox > 100 && off * 50 <= greybox);
    // one render child per submesh however many renderers draw the world
    jage::ecs::World& world = *ed::edit_mirror(e.s).world();
    for (const auto& [entity, mesh] : jage::csg::render_meshes(world)) {
        std::size_t drawn = 0;
        for (const jage::schema::EntityRef c : jage::ecs::children_of(world, entity)) drawn += world.has<jage::renderer::MeshRenderer>(jage::ecs::Entity::from_id(c.id)) ? 1u : 0u;
        JAGE_CHECK(drawn == mesh.mesh->submeshes.size());
    }
}

// What a script set ends with its run: Edit Mode and the first frame of the next Play show the file's value.
JAGE_TEST(gameview, a_shader_global_a_script_set_ends_with_its_run) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-globals", false);
    std::string error;
    JAGE_CHECK(tint_project(dir.path(), false, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    JAGE_CHECK(p::write_text(p::join(dir.path(), "shader-globals.json"), R"({"format": "jage-shader-globals", "version": 1, "globals": {"_TestTint": {"vector": [0, 0, 1, 1]}}})"));
    Editor e(dir.path());
    JAGE_CHECK(e.ok && e.frames(3) && middle_colour(e.view()) == 2);
    if (!e.ok) return;
    const std::string name = "_TestTint", other = "_TestOther";
    const float red[4] = {1, 0, 0, 1};
    const auto set = [&](const std::string& global) { return sc::api().render_set_global(global.c_str(), static_cast<std::uint32_t>(global.size()), red) != 0; };
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2) && middle_colour(e.view()) == 2 && set(name) && set(other) && e.frames(2) && middle_colour(e.view()) == 0);
    // the same value again is no change
    const std::uint64_t revision = sc::bindings::globals_revision();
    JAGE_CHECK(set(name) && sc::bindings::globals_revision() == revision);
    JAGE_CHECK(e.s.run("play.stop").ok && sc::bindings::globals_revision() != revision && e.frames(2) && middle_colour(e.view()) == 2);
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(1) && middle_colour(e.view()) == 2 && e.s.run("play.stop").ok && e.frames(1));

    // a value of the project draws a resting Edit Mode view again
    int until_rest = 0;
    for (std::string_view told; until_rest < 60 && e.view().stale(); ++until_rest) {
        if (const std::string_view why = e.view().awake(); why != told) { std::printf("    frame %d: %.*s\n", until_rest, static_cast<int>(why.size()), why.data()); told = why; }
        JAGE_CHECK(e.frames(1));
    }
    std::printf("    at rest after %d frames\n", until_rest);
    JAGE_CHECK(!e.view().stale());
    j::Value green;
    j::ParseError where;
    JAGE_CHECK(j::parse(R"({"vector": [0, 1, 0, 1]})", green, where) && e.s.run("shader_globals.set", obj({{"name", j::Value(name)}, {"value", green}})).ok);
    JAGE_CHECK(e.view().stale() && middle_colour(e.view()) == 1);
}

// A texture the file names before its import: one line for each view, and both draw with it once it is there.
JAGE_TEST(gameview, a_shader_globals_texture_that_arrives_later_is_drawn_in_both_views) {
    if (!jage::test::require_native_backend("the Scene and Game Views")) return;
    const jage::test::TempDir dir("gameview-globals-late", false);
    std::string error, id;
    JAGE_CHECK(tint_project(dir.path(), true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    a::Image image;
    image.width = image.height = 4;
    image.format = a::PixelFormat::RGBA8;
    image.srgb = true;
    for (int i = 0; i < 16; ++i) image.pixels.insert(image.pixels.end(), {255, 0, 0, 255});
    const std::vector<std::uint8_t> png = a::encode_png(image);
    const std::string file = p::join(dir.path(), "assets/map.png");
    JAGE_CHECK(p::write_file(file, png));
    {
        a::Database db(dir.path());
        JAGE_CHECK(db.open());
        db.scan();
        const auto record = db.find_path("map.png");
        JAGE_CHECK(record != nullptr && db.save());
        if (record != nullptr) id = record->id.str();
    }
    JAGE_CHECK(p::remove_file(file));  // the manifest keeps its id
    JAGE_CHECK(p::write_text(p::join(dir.path(), "shader-globals.json"), R"({"format": "jage-shader-globals", "version": 1, "globals": {"_TestMap": {"texture": ")" + id + R"("}}})"));
    Editor e(dir.path());
    e.s.install_console_sink();
    JAGE_CHECK(e.ok && e.painted(4) && middle_colour(e.view()) == -1);
    if (!e.ok) return;
    const auto told = [&] {
        std::size_t n = 0;
        for (const ed::ConsoleEntry& l : e.s.console()) n += l.message.find("shader global _TestMap") != std::string::npos ? 1 : 0;
        return n;
    };
    const std::size_t before = told();
    JAGE_CHECK(p::write_file(file, png));
    const auto there = [&] { const auto r = e.s.assets()->find_path("map.png"); return r != nullptr && r->imported; };
    for (const jage::test::HangDeadline deadline(60); deadline.open() && !there();) { JAGE_CHECK(e.frames(1)); p::sleep_ns(10'000'000); }
    p::sleep_ns(600'000'000);
    JAGE_CHECK(there() && e.painted(4) && middle_colour(e.view()) == 0);
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(ed::scene_view(e.s).read_display(pixels, error));
    std::size_t red = 0;
    for (std::size_t i = 0; i + 3 < pixels.size(); i += 4) red += pixels[i] > pixels[i + 1] + 80 && pixels[i] > pixels[i + 2] + 80 ? 1 : 0;
    std::printf("    %zu lines about the texture, %zu red pixels in the Scene view\n", told(), red);
    JAGE_CHECK(before == 1 && told() == before && red > 50);
}

// Bug: the light of a sky that came after the Game view's first frame was spread over frames, and the view read back or stood before it was in.
JAGE_TEST(gameview, a_sky_that_comes_late_lights_the_game_view_as_the_scene_view) {
    if (!jage::test::require_native_backend("the Game View")) return;
    for (const bool window : {false, true}) {
        const jage::test::TempDir dir("gameview-late-sky", false);
        std::string error;
        JAGE_CHECK(template_project(dir, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        std::optional<HeldReads> held(std::in_place);
        Editor e(dir.path(), false, window);
        ed::GameView& v = e.view();
        const jage::test::HangDeadline deadline(300.0);
        const auto draws = [&v] { return v.host() != nullptr && v.host()->renderer() != nullptr && v.stats().renders > 2; };
        while (e.ok && !draws() && deadline.open()) JAGE_CHECK(e.frames(1));
        // the view draws, and no light counts as the first one while the sky the scene names is still read
        JAGE_CHECK(e.ok && draws() && v.assets_loading() > 0 && v.host()->renderer()->environment_shown() == 0);
        if (!e.ok || !draws()) return;
        const auto light = [](const jage::renderer::Renderer& r) { std::array<float, 28> sh{}; std::ranges::copy(r.ambient_probe(), sh.begin()); return sh; };
        const auto apart = [](const std::array<float, 28>& a, const std::array<float, 28>& b) {
            float most = 0, off = 0;
            for (std::size_t i = 0; i < a.size(); ++i) { most = std::max({most, std::fabs(a[i]), std::fabs(b[i])}); off = std::max(off, std::fabs(a[i] - b[i])); }
            return most > 0 ? off / most : 0.0f;
        };
        const std::array<float, 28> before = light(*v.host()->renderer());
        held.reset();
        // headless the first picture read back is the settled one; the window's view draws on by itself until it stands
        std::vector<std::uint8_t> picture;
        std::uint32_t w = 0, h = 0;
        if (window) {
            do JAGE_CHECK(e.frames(1)); while (v.stale() && deadline.open());
        } else {
            JAGE_CHECK(capture(v, picture, w, h));
        }
        const std::array<float, 28> game = light(*v.host()->renderer());
        ed::SceneView& scene = ed::scene_view(e.s);
        scene.use_device(e.app->device());
        scene.set_size(320, 200);
        while ((scene.renderer() == nullptr || scene.stats().renders == 0 || scene.stale()) && deadline.open()) if (!e.painted(1)) { JAGE_CHECK(false); return; }
        JAGE_CHECK(deadline.open() && scene.renderer() != nullptr);
        if (scene.renderer() == nullptr) { std::printf("    the wait is over and the Scene view has no renderer: wanted %d\n", scene.wanted() ? 1 : 0); return; }
        const std::array<float, 28> shown = light(*scene.renderer());
        std::printf("    %s: the sky's light off the Scene view's by %.4f, without the sky by %.4f\n", window ? "window" : "headless", static_cast<double>(apart(game, shown)), static_cast<double>(apart(before, shown)));
        JAGE_CHECK(apart(game, shown) < 0.02f && apart(before, shown) > 0.1f);
    }
}

namespace {
enum class NamedBy { Material, Model, Global };

// mesh_project's panel under a camera before it, unlit in one picture: the one inside its model, or a file that a material or a shader global names.
struct PicturedPanel {
    jage::test::TempDir dir{"changed-picture", false};
    NamedBy by;
    std::string source, file, texture, error;
    bool ok;

    explicit PicturedPanel(NamedBy names) : by(names), source(names == NamedBy::Model ? "models/panel.glb" : "paint.png"), file(p::join(dir.path(), "assets/" + source)) {
        texture = by == NamedBy::Model ? a::model_texture_reference(source, a::ModelTextureRole::Color, "embedded:0") : source;
        ok = make();
        if (!ok) std::printf("    %s: %s\n", source.c_str(), error.c_str());
    }
    // one channel full, the others empty
    bool paint(std::uint32_t size, std::size_t channel) const {
        a::Image image;
        image.width = image.height = size;
        image.srgb = true;
        image.format = a::PixelFormat::RGBA8;
        image.pixels.resize(std::size_t{size} * size * 4);
        for (std::size_t i = 0; i < image.pixels.size(); i += 4) image.pixels[i + channel] = image.pixels[i + 3] = 255;
        if (by != NamedBy::Model) return p::write_file(file, a::encode_png(image));
        a::Model model;
        model.meshes = {a::MeshData{"Panel", {quad()}}};
        a::MaterialData material;
        material.name = "Red";
        material.unlit = material.double_sided = true;
        material.base_color_texture.image = "embedded:0";
        model.materials = {material};
        model.images = {"embedded:0"};
        model.embedded_images = {a::encode_png(image)};
        return p::write_file(file, a::save_glb(model));
    }

private:
    bool make() {
        std::string mesh;
        if (!(by == NamedBy::Global ? tint_project(dir.path(), true, error) : mesh_project(dir.path(), mesh, error)) || !paint(8, 0)) return false;
        if (by == NamedBy::Material && !p::write_text(p::join(dir.path(), "assets/paint.material.json"),
                                      R"({"format": "jage-material", "version": 2, "name": "paint", "shader": "Unlit", "properties": {"_Cull": "both"}, "textures": {"_BaseMap": "paint.png"}})")) return false;
        a::Database db(dir.path());
        if (!db.open()) return false;
        db.scan();
        if (by == NamedBy::Global) {
            const auto picture = db.find_path(source);
            return picture != nullptr && db.save() &&
                   p::write_text(p::join(dir.path(), "shader-globals.json"), R"({"format": "jage-shader-globals", "version": 1, "globals": {"_TestMap": {"texture": ")" + picture->id.str() + R"("}}})");
        }
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        if (!db.save() || !doc.load(p::join(dir.path(), "scenes/main"), issues)) return false;
        if (by == NamedBy::Material) {
            const auto material = db.find_path("paint.material.json");
            if (material == nullptr) return false;
            doc.find(doc.find_name("Panel")->id)->components.at("MeshRenderer").set("material", j::Value(material->id.str()));
        }
        doc.find(doc.find_name("Camera")->id)->components["Transform"] = obj({{"position", j::Value(j::Array{j::Value(0), j::Value(0), j::Value(2)})}});
        return doc.save(p::join(dir.path(), "scenes/main"), issues);
    }
};

// The panel open in one view of an editor whose session runs as a window's does: no frame waits for a read.
struct PaintedView {
    const PicturedPanel& panel;
    bool game;
    Editor e;
    ed::SceneView& scene;

    PaintedView(const PicturedPanel& shown, bool in_game) : panel(shown), game(in_game), e(shown.dir.path(), false, true, in_game ? "game" : "viewport"), scene(ed::scene_view(e.s)) {
        if (!e.ok) return;
        e.s.install_console_sink();
        scene.use_device(e.app->device());
        scene.set_size(320, 200);
        JAGE_CHECK(e.s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
        JAGE_CHECK(e.s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"z", j::Value(2.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(60.0)}})).ok);
    }
    jage::renderer::Renderer* renderer() { return !game ? scene.renderer() : e.view().host() != nullptr ? e.view().host()->renderer() : nullptr; }
    std::uint64_t binds() { return game ? e.view().stats().binds : scene.stats().scene_binds; }
    bool step() { return game ? e.frames(1) : e.painted(1); }
    bool until(const auto& test) {
        for (const jage::test::HangDeadline deadline; deadline.open(); p::sleep_ns(1'000'000)) {
            if (!step()) return false;
            if (test()) return true;
        }
        return false;
    }
    // the channel the view's middle shows alone; -1 without one
    int colour() {
        std::vector<std::uint8_t> pixels;
        std::string error;
        std::uint32_t width = scene.width(), height = scene.height();
        if (!(game ? e.view().render_now(error, &pixels, &width, &height, false) : scene.read_display(pixels, error, false)) || pixels.empty()) return -2;
        const std::uint8_t* c = at(pixels, width, width / 2, height / 2);
        for (int i = 0; i < 3; ++i) if (c[i] > c[(i + 1) % 3] + 80 && c[i] > c[(i + 2) % 3] + 80) return i;
        return -1;
    }
    bool shows(std::uint32_t size, int channel) { return renderer() != nullptr && renderer()->textures().size(panel.texture)[0] == size && colour() == channel; }
    // another content and another size in the file, until its import has ended
    bool change(std::uint32_t size, std::size_t channel) {
        const auto before = e.s.assets()->find_path(panel.source);
        return before != nullptr && panel.paint(size, channel) && until([&] {
            e.s.poll_assets();
            const auto now = e.s.assets()->find_path(panel.source);
            return now != nullptr && now->imported && !now->in_flight && now->intermediate_dir != before->intermediate_dir;
        });
    }
};

// A change of the picture reaches the view with everything else of it as it was; the old one draws until the new one is there.
void changes_in_place(PaintedView& v, std::uint32_t size, int from, int to) {
    const jage::scene::Entity* const panel = v.e.s.active() != nullptr ? v.e.s.active()->doc->find_name("Panel") : nullptr;
    JAGE_CHECK(panel != nullptr);
    if (panel == nullptr) return;
    v.e.s.select({panel->id}, panel->id);
    // a play draws every frame and binds its documents again when the last of them is in
    const bool plays = v.e.s.playing();
    JAGE_CHECK(plays || v.until([&] { return !(v.game ? v.e.view().stale() : v.scene.stale()); }));
    const jage::renderer::Renderer* const renderer = v.renderer();
    const std::uint64_t binds = v.binds();
    const ed::Camera camera = v.e.s.window_camera();
    const std::vector<jage::scene::LocalId> selection = v.e.s.selection();
    {
        const HeldReads held;
        JAGE_CHECK(v.change(size, static_cast<std::size_t>(to)) && v.step() && v.colour() == from);
        JAGE_CHECK(plays || (v.game ? v.e.view().asset_changes() : v.scene.asset_changes()));
    }
    const bool shown = v.until([&] { return v.shows(size, to); });
    JAGE_CHECK(shown);
    if (!shown && v.renderer() != nullptr) {
        const auto wait = v.game && v.e.view().host() != nullptr ? v.e.view().host()->replaced_assets() : jage::player::Host::ReplacedAssets{};
        std::printf("    the texture is %u wide, %llu replaced, %llu on their way, the view is %s\n", v.renderer()->textures().size(v.panel.texture)[0], static_cast<unsigned long long>(wait.replaced), static_cast<unsigned long long>(wait.replacing),
                    (v.game ? v.e.view().stale() : v.scene.stale()) ? "to be drawn" : "at rest");
    }
    std::printf("    %s, %s view: %u pixels wide in channel %d, renderer %s, %llu bindings more\n", v.panel.source.c_str(), v.game ? "Game" : "Scene", size, v.colour(),
                v.renderer() == renderer ? "kept" : "replaced", static_cast<unsigned long long>(v.binds() - binds));
    JAGE_CHECK(v.renderer() == renderer && (plays || v.binds() == binds));
    const ed::Camera& now = v.e.s.window_camera();
    JAGE_CHECK(camera.x == now.x && camera.y == now.y && camera.z == now.z && camera.yaw == now.yaw && camera.pitch == now.pitch && camera.fov == now.fov);
    JAGE_CHECK(!selection.empty() && selection == v.e.s.selection());
}

std::atomic<bool> other_imports{false}, other_waits{false};

// An import that runs until `other_waits` goes.
void register_slow_importer() {
    a::Importer slow;
    slow.name = "slow_import";
    slow.extensions = {".slow_import"};
    slow.fn = [](const a::ImportInput&, a::ImportOutput& out) {
        other_imports = true;
        for (const jage::test::HangDeadline deadline; other_waits && deadline.open();) p::sleep_ns(1'000'000);
        other_imports = false;
        out.kind = a::Kind::Other;
    };
    a::register_importer(std::move(slow));
}
}  // namespace

// Bug: a changed picture gave the Scene view a fresh renderer, and with it every pipeline and history of the scene again.
JAGE_TEST(world, a_changed_picture_shows_on_the_renderer_that_is_there) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    for (const NamedBy by : {NamedBy::Material, NamedBy::Model, NamedBy::Global}) {
        const PicturedPanel panel(by);
        JAGE_CHECK(panel.ok);
        if (!panel.ok) return;
        PaintedView v(panel, false);
        JAGE_CHECK(v.e.ok && v.until([&] { return v.shows(8, 0); }));
        if (!v.e.ok || v.renderer() == nullptr) return;
        changes_in_place(v, 16, 0, 1);
        if (by != NamedBy::Material) continue;
        // a file that does not import leaves the picture and says so
        const jage::renderer::Renderer* const renderer = v.renderer();
        JAGE_CHECK(p::write_text(panel.file, "no picture"));
        JAGE_CHECK(v.until([&] {
            v.e.s.poll_assets();
            return std::ranges::any_of(v.e.s.console(), [](const ed::ConsoleEntry& line) { return line.message.find("import failed: paint.png") != std::string::npos; });
        }));
        JAGE_CHECK(v.e.painted(4) && v.shows(16, 1) && v.renderer() == renderer);
    }
}

// A finished picture shows while another import still runs. Bug: once that one had ended, the view took a fresh renderer for the picture.
JAGE_TEST(world, a_finished_picture_shows_while_another_import_runs) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    const PicturedPanel panel(NamedBy::Material);
    JAGE_CHECK(panel.ok);
    if (!panel.ok) return;
    register_slow_importer();
    PaintedView v(panel, false);
    JAGE_CHECK(v.e.ok && v.until([&] { return v.shows(8, 0); }));
    if (!v.e.ok || v.renderer() == nullptr) return;
    const jage::renderer::Renderer* const renderer = v.renderer();
    struct Release { ~Release() { other_waits = false; } } release;
    other_waits = true;
    JAGE_CHECK(p::write_text(p::join(panel.dir.path(), "assets/busy.slow_import"), "busy"));
    JAGE_CHECK(v.until([&] { v.e.s.poll_assets(); return other_imports.load(); }));
    JAGE_CHECK(v.change(16, 1) && v.until([&] { return v.shows(16, 1); }));
    JAGE_CHECK(other_imports && v.e.s.assets()->in_flight() > 0 && v.renderer() == renderer);
    other_waits = false;
    JAGE_CHECK(v.until([&] { v.e.s.poll_assets(); return v.e.s.assets()->in_flight() == 0 && !v.scene.stale(); }));
    JAGE_CHECK(v.renderer() == renderer && v.shows(16, 1));
}

namespace {
// Two quads side by side, each with its own material that draws another picture of one texture set.
struct SetPanels {
    static constexpr std::array<const char*, 6> kMaps{"baseColor", "emissive", "normal_OpenGL", "metallic", "roughness", "ambientOcclusion"};
    jage::test::TempDir dir{"written-set", false};
    std::string error;
    bool ok = make();

    bool write(std::size_t map, std::uint32_t size, std::size_t channel) const {
        a::Image image;
        image.width = image.height = size;
        image.srgb = true;
        image.format = a::PixelFormat::RGBA8;
        image.pixels.resize(std::size_t{size} * size * 4);
        for (std::size_t i = 0; i < image.pixels.size(); i += 4) image.pixels[i + channel] = image.pixels[i + 3] = 255;
        return p::write_file(p::join(dir.path(), "assets/crate_" + std::string(kMaps[map]) + ".png"), a::encode_png(image));
    }

private:
    bool make() {
        std::string mesh;
        if (!mesh_project(dir.path(), mesh, error)) return false;
        std::vector<std::string> paths, folders, left;
        for (std::size_t i = 0; i < kMaps.size(); ++i) { if (!write(i, 8, 0)) return false; paths.push_back("crate_" + std::string(kMaps[i]) + ".png"); }
        const std::vector<a::TextureSet> sets = a::group_texture_files(paths, folders, left);
        if (sets.size() != 1 || sets[0].maps.size() != kMaps.size() || !p::write_text(p::join(dir.path(), "assets/crate.textureset.json"), a::texture_set_json(sets[0]))) return false;
        for (const auto& [name, map] : {std::pair{"left", 0u}, std::pair{"right", 1u}})
            if (!p::write_text(p::join(dir.path(), "assets/" + std::string(name) + ".material.json"), R"({"format": "jage-material", "version": 2, "name": ")" + std::string(name) +
                               R"(", "shader": "Unlit", "properties": {"_Cull": "both"}, "textures": {"_BaseMap": "crate_)" + kMaps[map] + R"(.png"}})")) return false;
        ed::Session s;
        s.autosave_enabled = false;
        if (!s.open_project(dir.path(), error) || s.open_scene("main", error) == nullptr) return false;
        s.assets()->scan();
        for (const auto& [name, x] : {std::pair{"left", -0.55}, std::pair{"right", 0.55}}) {
            const auto material = s.assets()->find_path(std::string(name) + ".material.json");
            const ed::CommandResult made = s.run("entity.create", obj({{"name", j::Value(name)}}));
            if (material == nullptr || !made.ok) return false;
            const j::Value id = *made.value.find("created");
            const auto set = [&](const char* type, const char* field, j::Value value) { return s.run("property.set", obj({{"id", id}, {"type", j::Value(type)}, {"field", j::Value(field)}, {"value", std::move(value)}})).ok; };
            for (const char* type : {"Transform", "MeshRenderer"}) if (!s.run("component.add", obj({{"id", id}, {"type", j::Value(type)}})).ok) return false;
            if (!set("Transform", "position", j::Value(j::Array{j::Value(x), j::Value(0), j::Value(0.2)})) || !set("Transform", "scale", j::Value(j::Array{j::Value(0.5), j::Value(0.5), j::Value(0.5)})) ||
                !set("MeshRenderer", "mesh", j::Value(mesh)) || !set("MeshRenderer", "material", j::Value(material->id.str()))) return false;
        }
        return s.assets()->save() && s.run("scene.save").ok;
    }
};
}  // namespace

// Bug: each file of a texture set changed the objects by itself, so a set written in three seconds showed half-finished states.
JAGE_TEST(world, a_texture_set_written_over_three_seconds_changes_its_objects_once) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    // in the background no key, click or call reaches the editor: its own watcher finds the files
    for (const bool background : {false, true}) {
        const SetPanels panels;
        JAGE_CHECK(panels.ok);
        if (!panels.ok) { std::printf("    %s\n", panels.error.c_str()); return; }
        Editor e(panels.dir.path(), false, true, "viewport");
        JAGE_CHECK(e.ok);
        if (!e.ok) return;
        e.s.watch_in_background = background;
        ed::SceneView& scene = ed::scene_view(e.s);
        scene.use_device(e.app->device());
        scene.set_size(320, 200);
        JAGE_CHECK(e.s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
        JAGE_CHECK(e.s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"z", j::Value(2.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(60.0)}})).ok);
        // the channel each quad shows alone; -1 without one
        const auto sides = [&] {
            std::array<int, 2> out{-1, -1};
            std::vector<std::uint8_t> pixels;
            std::string error;
            if (!background) e.s.poll_assets();
            if (!e.painted(1) || !scene.read_display(pixels, error, false) || pixels.empty()) return out;
            for (std::size_t side = 0; side < 2; ++side) {
                const std::uint8_t* c = at(pixels, scene.width(), side == 0 ? scene.width() / 3 : scene.width() * 2 / 3, scene.height() / 2);
                for (int i = 0; i < 3; ++i) if (c[i] > c[(i + 1) % 3] + 80 && c[i] > c[(i + 2) % 3] + 80) out[side] = i;
            }
            return out;
        };
        const std::array<int, 2> before{0, 0}, after{1, 1};
        bool shown = false;
        for (const jage::test::HangDeadline deadline; !shown && deadline.open();) shown = sides() == before;
        JAGE_CHECK(shown);
        if (!shown) return;
        std::vector<std::array<int, 2>> states{before};
        std::size_t written = 0;
        bool waited = false;
        const std::int64_t start = p::monotonic_ns();
        std::int64_t last = 0, changed = 0;
        for (const jage::test::HangDeadline deadline; deadline.open() && (changed == 0 || p::monotonic_ns() - changed < 1'000'000'000); p::sleep_ns(1'000'000)) {
            if (written < SetPanels::kMaps.size() && p::monotonic_ns() - start >= static_cast<std::int64_t>(written) * 600'000'000) {
                JAGE_CHECK(panels.write(written++, 16, 1));
                last = p::monotonic_ns();
            }
            if (const auto now = sides(); now != states.back()) { states.push_back(now); if (now == after) changed = p::monotonic_ns(); }
            waited = waited || (e.s.assets()->sets_written() && (!background || e.s.asset_pass_wait() <= 0.1));
        }
        std::printf("    %s: %zu files in %.1f s, %zu change, %.0f ms from the last byte to the picture\n", background ? "background" : "foreground", written,
                    static_cast<double>(last - start) / 1e9, states.size() - 1, static_cast<double>(changed - last) / 1e6);
        JAGE_CHECK(written == SetPanels::kMaps.size() && waited && states.size() == 2 && states.back() == after && changed > last);
    }
}

namespace {
// The panel a hundred times, each copy in a cell of its own of a square view: the channel a cell's pixels show alone, counted by cell.
struct HundredPanels {
    static constexpr std::uint32_t kSide = 1000, kCells = 10;
    PicturedPanel panel{NamedBy::Material};
    bool ok = panel.ok && repeat();
    std::unique_ptr<PaintedView> view = ok ? std::make_unique<PaintedView>(panel, false) : nullptr;

    bool open() {
        if (view == nullptr || !view->e.ok) return false;
        view->scene.set_size(kSide, kSide);
        return view->until([&] { return every(0, kCells * kCells, 2000); });
    }
    std::array<std::size_t, kCells * kCells> cells(std::size_t channel) {
        std::array<std::size_t, kCells * kCells> out{};
        std::vector<std::uint8_t> pixels;
        std::string error;
        if (!view->scene.read_display(pixels, error, false) || view->scene.width() != kSide || pixels.size() < std::size_t{kSide} * kSide * 4) return out;
        for (std::uint32_t y = 0; y < kSide; ++y)
            for (std::uint32_t x = 0; x < kSide; ++x) {
                const std::uint8_t* const c = pixels.data() + (std::size_t{y} * kSide + x) * 4;
                if (c[channel] > c[(channel + 1) % 3] + 80 && c[channel] > c[(channel + 2) % 3] + 80) ++out[std::size_t{y / (kSide / kCells)} * kCells + x / (kSide / kCells)];
            }
        return out;
    }
    // that many cells show the channel in at least so many pixels
    bool every(std::size_t channel, std::size_t wanted, std::size_t pixels) {
        const auto all = cells(channel);
        return static_cast<std::size_t>(std::ranges::count_if(all, [&](std::size_t n) { return n >= pixels; })) == wanted;
    }
    [[nodiscard]] jage::editor::ToolCanvas::Desc canvas(std::uint32_t side) const {
        jage::editor::ToolCanvas::Desc d;
        d.width = d.height = side;
        d.maps.resize(1);
        d.maps[0].place = jage::renderer::ToolTexturePlace::map(*view->e.s.assets()->manifest_snapshot(), panel.source);
        return d;
    }

private:
    bool repeat() const {
        jage::scene::Document doc;
        std::vector<jage::scene::Issue> issues;
        const std::string scene = p::join(panel.dir.path(), "scenes/main");
        if (!doc.load(scene, issues) || doc.find_name("Panel") == nullptr) return false;
        const jage::scene::LocalId first = doc.find_name("Panel")->id;
        const double cell = 2 * 2 * std::tan(3.14159265358979 / 6) / kCells;  // of what a camera 2 m before the panels sees at 60 degrees
        for (std::uint32_t i = 0; i < kCells * kCells; ++i) {
            const jage::scene::LocalId id = i == 0 ? first : doc.create("Panel " + std::to_string(i), {}).id;
            if (i != 0) doc.find(id)->components = doc.find(first)->components;
            const auto at = [&](std::uint32_t n) { return j::Value((n + 0.5 - kCells / 2.0) * cell); };
            doc.find(id)->components["Transform"] = obj({{"position", j::Value(j::Array{at(i % kCells), at(i / kCells), j::Value(0)})}, {"scale", j::Value(j::Array{j::Value(0.09), j::Value(0.09), j::Value(0.09)})}});
        }
        return doc.save(scene, issues);
    }
};
}  // namespace

// A tool draws one tile of a 4,096 map: every copy of the object has it in the next picture.
JAGE_TEST(world, a_stroke_into_one_tile_of_a_canvas_is_on_a_hundred_copies_in_the_next_picture) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    HundredPanels h;
    JAGE_CHECK(h.ok && h.open());
    if (!h.ok || h.view->renderer() == nullptr) return;
    JAGE_CHECK(h.every(0, 100, 2000));
    jage::rhi::Device& device = *h.view->scene.device();
    jage::test::CanvasPaint paint(device);
    std::string error;
    const auto canvas = jage::editor::ToolCanvas::create(device, h.canvas(4096), error);
    JAGE_CHECK(canvas != nullptr);
    if (canvas == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    JAGE_CHECK(h.every(0, 100, 2000));  // nothing is shown before the first draw
    JAGE_CHECK(canvas->draw(canvas->all_tiles(), jage::test::CanvasPaint::fill(*canvas, {0, 1, 0, 1}), error) && h.view->step());
    JAGE_CHECK(h.every(1, 100, 2000) && h.every(2, 0, 1));
    const jage::editor::ToolCanvas::Tile tile{9, 6};
    JAGE_CHECK(canvas->draw(std::span(&tile, 1), paint.stamp(*canvas, {0, 0, 255, 255}, 4), error) && h.view->scene.stale() && h.view->step());
    JAGE_CHECK(h.every(2, 100, 4) && h.every(1, 100, 2000) && device.gpu_errors() == 0);
}

// The tool is closed, or leaves on an error in the middle of its work: the next picture has the project's map again.
JAGE_TEST(world, the_projects_map_is_back_when_a_tool_closes_or_ends_with_an_error) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    HundredPanels h;
    JAGE_CHECK(h.ok && h.open());
    if (!h.ok || h.view->renderer() == nullptr) return;
    std::string error;
    const auto tool = [&](bool fails) {
        const auto canvas = jage::editor::ToolCanvas::create(*h.view->scene.device(), h.canvas(512), error);
        if (canvas == nullptr || !canvas->draw(canvas->all_tiles(), jage::test::CanvasPaint::fill(*canvas, {0, 0, 1, 1}), error)) return false;
        JAGE_CHECK(h.view->step() && h.every(2, 100, 2000));
        const jage::editor::ToolCanvas::Tile tile{fails ? 2u : 1u, 0};
        return canvas->draw(std::span(&tile, 1), jage::test::CanvasPaint::fill(*canvas, {0, 1, 0, 1}), error);
    };
    for (const bool fails : {false, true}) {
        JAGE_CHECK(tool(fails) == !fails);
        JAGE_CHECK(h.view->step() && h.every(0, 100, 2000) && h.every(2, 0, 1) && h.every(1, 0, 1));
    }
    JAGE_CHECK(error == "the canvas has no tile 2, 0");
}

// Bug: a reader that waited for the import of a changed file ended it itself, no pass counted it, and the views kept the old picture.
JAGE_TEST(gameview, the_import_a_reader_waited_for_changes_the_assets_of_the_session) {
    const PicturedPanel panel(NamedBy::Model);
    Editor e(panel.dir.path(), false, true, "game");
    JAGE_CHECK(panel.ok && e.ok && e.s.assets() != nullptr);
    if (!panel.ok || !e.ok || e.s.assets() == nullptr) return;
    JAGE_CHECK(panel.paint(1024, 1));
    for (const jage::test::HangDeadline deadline; deadline.open() && e.s.assets()->in_flight() == 0; p::sleep_ns(1'000'000)) e.s.poll_assets();
    const std::uint64_t before = e.s.assets_revision();
    a::AssetRecord read;
    JAGE_CHECK(e.s.assets()->ensure_imported_path(panel.source, read) && read.imported && e.s.assets()->in_flight() == 0);
    e.s.poll_assets();
    JAGE_CHECK(e.s.assets_revision() != before);
}

// Bug: in a scene without a streamed world a shader global kept its old picture in the Game view, and another name of a picture its old sampler.
JAGE_TEST(gameview, a_changed_picture_shows_on_the_renderer_that_is_there_in_edit_and_play) {
    if (!jage::test::require_native_backend("the Game View")) return;
    for (const NamedBy by : {NamedBy::Material, NamedBy::Model, NamedBy::Global}) {
        const PicturedPanel panel(by);
        JAGE_CHECK(panel.ok);
        if (!panel.ok) return;
        PaintedView v(panel, true);
        JAGE_CHECK(v.e.ok && v.until([&] { return v.shows(8, 0); }));
        if (!v.e.ok || v.renderer() == nullptr) return;
        changes_in_place(v, 16, 0, 1);
        if (by == NamedBy::Material) {
            // another sampler and another format, in every name the picture has
            const jage::renderer::Renderer* const renderer = v.renderer();
            const auto set = [&](const char* field, j::Value value) { return v.e.s.run("asset.settings.set", obj({{"path", j::Value(panel.source)}, {"field", j::Value(field)}, {"value", std::move(value)}})).ok; };
            const auto& textures = v.renderer()->textures();
            JAGE_CHECK(v.renderer()->textures().add_alias("paint-copy", panel.texture) && set("filter_mode", j::Value("point")));
            JAGE_CHECK(v.until([&] { return v.renderer() != renderer || textures.sampler_settings("paint-copy").filter == a::TextureFilter::Point; }) && v.renderer() == renderer);
            if (v.renderer() != renderer) return;
            const jage::rhi::Format before = textures.format(panel.texture);
            JAGE_CHECK(set("srgb", j::Value(false)) && v.until([&] { return v.renderer() != renderer || textures.format(panel.texture) != before; }) && v.renderer() == renderer);
            if (v.renderer() != renderer) return;
            JAGE_CHECK(!jage::rhi::format_is_srgb(textures.format(panel.texture)) && textures.find("paint-copy") == textures.find(panel.texture));
            JAGE_CHECK(set("srgb", j::Value(true)) && v.until([&] { return v.renderer() != renderer || textures.format(panel.texture) == before; }) && v.renderer() == renderer);
        }
        JAGE_CHECK(v.e.s.run("play.start", obj({{"compile", j::Value(false)}})).ok && v.until([&] { return v.e.s.playing() && v.shows(16, 1); }));
        changes_in_place(v, 32, 1, 2);
        JAGE_CHECK(v.e.s.run("play.stop").ok);
    }
}

JAGE_TEST(gameview, an_edit_mode_material_change_binds_into_the_view) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-material", false);
    std::string error;
    JAGE_CHECK(template_without_clipmap(dir, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(dir.path());
    JAGE_CHECK(e.ok && e.frames(3));
    if (!e.ok) return;
    ed::GameView& v = e.view();
    std::vector<std::uint8_t> before, after;
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(capture(v, before, w, h));
    const jage::scene::Entity* cube = e.s.active() != nullptr ? e.s.active()->doc->find_name("Cube") : nullptr;
    JAGE_CHECK(cube != nullptr);
    if (cube == nullptr || before.empty()) return;
    const std::uint64_t binds = v.stats().binds;
    // the ground's material on the cube: a material the view's renderer may hold already or not, bound with the edit
    JAGE_CHECK(e.s.run("property.set", obj({{"id", j::Value(cube->id.str())}, {"type", j::Value("CsgCombine")}, {"field", j::Value("materials")}, {"value", j::Value(j::Array{j::Value("5d2a8e0c71f4b936")})}})).ok);
    JAGE_CHECK(e.frames(2) && capture(v, after, w, h) && !after.empty());
    if (after.empty()) return;
    std::printf("    binds %llu -> %llu, centre %u %u %u -> %u %u %u\n", static_cast<unsigned long long>(binds), static_cast<unsigned long long>(v.stats().binds), at(before, w, w / 2, h / 2)[0], at(before, w, w / 2, h / 2)[1],
                at(before, w, w / 2, h / 2)[2], at(after, w, w / 2, h / 2)[0], at(after, w, w / 2, h / 2)[1], at(after, w, w / 2, h / 2)[2]);
    JAGE_CHECK(v.stats().binds > binds && distance(at(before, w, w / 2, h / 2), at(after, w, w / 2, h / 2)) > 12);

    ed::SceneView& scene = ed::scene_view(e.s);
    scene.use_device(e.app->device());
    scene.set_size(w, h);
    JAGE_CHECK(e.s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);  // Sample the material on its own.
    JAGE_CHECK(e.s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(2.2)}, {"z", j::Value(5.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(2 * std::asin(-0.11320321261882782))}, {"fov", j::Value(50.0)}})).ok);
    const auto scene_rests = [&](std::vector<std::uint8_t>& pixels) {
        for (const jage::test::HangDeadline deadline(60); deadline.open();) {
            if (!e.painted(1)) return false;
            if (!scene.stale() && scene.assets_loading() == 0) return scene.read_display(pixels, error) && pixels.size() == after.size();
            p::sleep_ns(1'000'000);
        }
        return false;
    };
    std::vector<std::uint8_t> scene_after, scene_red;
    JAGE_CHECK(scene_rests(scene_after));

    // the material's file changes: the frames bring the new one in by themselves and rest again
    const auto ground = e.s.assets()->find(jage::assets::AssetId::parse("5d2a8e0c71f4b936"));
    JAGE_CHECK(ground != nullptr);
    if (ground == nullptr) return;
    const std::string path = ground->path, known = ground->content_hash.hex();
    const auto taken = [&] { const auto r = e.s.assets()->find_path(path); return r != nullptr && r->content_hash.hex() != known && e.s.assets()->in_flight() == 0; };
    {
        const HeldReads held;
        JAGE_CHECK(e.s.run("material.set", obj({{"path", j::Value(path)}, {"field", j::Value("_BaseColor")}, {"value", j::Value(j::Array{j::Value(0.9), j::Value(0.05), j::Value(0.05), j::Value(1.0)})}})).ok);
        const auto waits = [&] { return taken() && v.awake() == "an asset changed" && scene.stale(); };
        for (const jage::test::HangDeadline deadline(60); deadline.open() && !waits();) { JAGE_CHECK(e.frames(1)); p::sleep_ns(1'000'000); }
        JAGE_CHECK(waits());  // both views stay awake for a file that is still being read
    }
    for (const jage::test::HangDeadline deadline(60); deadline.open() && (!taken() || !v.awake().empty());) { JAGE_CHECK(e.frames(1)); p::sleep_ns(1'000'000); }
    std::vector<std::uint8_t> red;
    JAGE_CHECK(taken() && v.awake().empty() && capture(v, red, w, h) && !red.empty());
    if (red.empty()) return;
    std::printf("    its file changed: centre %u %u %u\n", at(red, w, w / 2, h / 2)[0], at(red, w, w / 2, h / 2)[1], at(red, w, w / 2, h / 2)[2]);
    const auto is_red = [](const std::uint8_t* c) { return c[0] > c[1] + 60 && c[0] > c[2] + 60; };
    JAGE_CHECK(!is_red(at(after, w, w / 2, h / 2)) && is_red(at(red, w, w / 2, h / 2)));
    JAGE_CHECK(scene_rests(scene_red));
    if (scene_after.size() != after.size() || scene_red.size() != after.size()) return;
    const std::uint8_t *sa = at(scene_after, w, w / 2, h / 2), *sr = at(scene_red, w, w / 2, h / 2);
    std::printf("    in the Scene view: centre %u %u %u -> %u %u %u\n", sa[0], sa[1], sa[2], sr[0], sr[1], sr[2]);
    JAGE_CHECK(!is_red(sa) && is_red(sr));
}

JAGE_TEST(gameview, a_scene_that_left_the_view_releases_its_assets) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-release", false);
    std::string error;
    JAGE_CHECK(template_project(dir, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(dir.path());
    JAGE_CHECK(e.ok && e.frames(3));
    if (!e.ok) return;
    ed::GameView& v = e.view();
    const std::string main_scene = e.s.active() != nullptr ? e.s.active()->name : std::string();
    if (v.host() == nullptr || v.host()->renderer() == nullptr) { JAGE_CHECK(false); return; }
    const auto counts = [&] { return v.host()->renderer()->asset_counts(); };
    const auto converges_at_most = [&] { return !v.stale() || v.awake() == "the picture converges"; };  // the view's last reason: nothing loads any more
    const auto loaded = [&] {
        for (const jage::test::HangDeadline deadline; deadline.open() && !converges_at_most(); p::sleep_ns(1'000'000)) if (!e.frames(1)) return false;
        return converges_at_most() && v.assets_loading() == 0;
    };
    JAGE_CHECK(loaded());
    const jage::renderer::Renderer::AssetCounts a = counts();
    // another scene with a camera only: the main scene's materials are named by no entity of the world shown
    JAGE_CHECK(e.s.run("scene.new", obj({{"name", j::Value("Other")}})).ok);
    const ed::CommandResult cam = e.s.run("entity.create", obj({{"name", j::Value("Camera")}}));
    JAGE_CHECK(cam.ok && e.s.run("component.add", obj({{"id", *cam.value.find("created")}, {"type", j::Value("Camera")}})).ok);
    JAGE_CHECK(e.frames(4));
    const jage::renderer::Renderer::AssetCounts b = counts();
    std::vector<std::uint8_t> rgba;
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(capture(v, rgba, w, h) && !rgba.empty());
    // back to the main scene: what it names binds again
    {
        const HeldReads held;
        JAGE_CHECK(e.s.run("scene.activate", obj({{"name", j::Value(main_scene)}})).ok && e.frames(4) && v.assets_loading() != 0);
    }
    JAGE_CHECK(loaded());
    const jage::renderer::Renderer::AssetCounts c = counts();
    std::printf("    materials %zu -> %zu -> %zu, textures %zu -> %zu -> %zu, freed materials %llu, releases %llu\n", a.materials, b.materials, c.materials, a.textures, b.textures, c.textures,
                static_cast<unsigned long long>(b.freed_materials), static_cast<unsigned long long>(v.stats().releases));
    JAGE_CHECK(v.stats().releases >= 1 && b.freed_materials > a.freed_materials && b.materials < a.materials);
    JAGE_CHECK(c.materials >= a.materials);
}

// The idle Edit Mode view looks at its documents' files every 0.25 s without drawing, and draws once a saved file reloaded.
JAGE_TEST(gameview, a_saved_markup_shows_in_edit_mode_without_another_redraw) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-reload");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok && e.frames(3));
    if (!e.ok) return;
    ed::GameView& v = e.view();
    for (int i = 0; i < 60 && v.stale(); ++i) JAGE_CHECK(e.frames(1));
    JAGE_CHECK(v.stats().renders > 0 && !v.stale());
    const std::uint64_t idle = v.stats().renders;
    const std::uint64_t looks = sc::bindings::ui_look_stats().looks;
    const auto real_frames = [&](double seconds) {
        const std::int64_t end = p::monotonic_ns() + static_cast<std::int64_t>(seconds * 1e9);
        while (p::monotonic_ns() < end) { if (!e.frames(1)) return false; p::sleep_ns(20'000'000); }
        return true;
    };
    JAGE_CHECK(real_frames(0.6));
    std::printf("    idle over 0.6 s: draws %llu, looks %llu\n", static_cast<unsigned long long>(v.stats().renders - idle), static_cast<unsigned long long>(sc::bindings::ui_look_stats().looks - looks));
    JAGE_CHECK(v.stats().renders == idle && sc::bindings::ui_look_stats().looks > looks);
    // the markup saved in cyan: the next look reloads it and the view draws it
    const char* cyan = R"(<UI><VisualElement style="position: absolute; left: 0; top: 0; width: 50%; height: 50%; background-color: #00ffff"/></UI>)";
    JAGE_CHECK(p::write_text(p::join(pr.dir.path(), "assets/ui/hud.xml"), cyan));
    const std::int64_t saved = p::monotonic_ns();
    std::int64_t drawn_after = -1;
    for (int i = 0; i < 100 && drawn_after < 0; ++i) { JAGE_CHECK(e.frames(1)); if (v.stats().renders > idle) drawn_after = p::monotonic_ns() - saved; else p::sleep_ns(10'000'000); }
    std::printf("    the saved markup drew after %.0f ms\n", static_cast<double>(drawn_after) / 1e6);
    JAGE_CHECK(drawn_after >= 0);
    std::vector<std::uint8_t> rgba;
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(capture(v, rgba, w, h) && !rgba.empty());
    if (!rgba.empty()) { const std::uint8_t* px = at(rgba, w, w / 8, h / 8); JAGE_CHECK(px[0] < 64 && px[1] > 200 && px[2] > 200); }
}

JAGE_TEST(gameview, a_saved_stylesheet_and_terms_redraw_edit_mode_game_view_live) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-uss-terms");
    const std::string& root = pr.dir.path();
    std::string error;
    const auto write_terms = [&](std::string_view title) {
        jage::text::LocalizationSource src;
        src.base_language = "en";
        (void)src.add_language("en", "English");
        (void)src.define("hud/title");
        src.table("en")->entry("hud/title").value = std::string(title);
        std::string err;
        return src.save(p::join(root, "localization"), err);
    };
    const char* markup = R"(<UI><VisualElement name="box" class="box"/><Label name="title" class="title" loc="hud/title" text="FALLBACK"/></UI>)";
    const char* magenta_sheet = ".box { position: absolute; left: 0; top: 0; width: 50%; height: 50%; background-color: #ff00ff; }\n.title { position: absolute; left: 24px; top: 55%; color: #ffffff; font-size: 40px; }\n";
    const char* green_sheet = ".box { position: absolute; left: 0; top: 0; width: 50%; height: 50%; background-color: #00ff00; }\n.title { position: absolute; left: 24px; top: 55%; color: #ffffff; font-size: 40px; }\n";
    JAGE_CHECK(jage::scene::Project::create(root, "gameview-uss-terms", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets/ui")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/ui/hud.xml"), markup));
    JAGE_CHECK(p::write_text(p::join(root, "assets/ui/hud.uss"), magenta_sheet));
    JAGE_CHECK(write_terms("ALPHA"));
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
        s.assets()->scan();
        const auto xml = s.assets()->find_path("ui/hud.xml");
        const auto uss = s.assets()->find_path("ui/hud.uss");
        JAGE_CHECK(xml != nullptr && uss != nullptr);
        if (xml == nullptr || uss == nullptr) return;
        const ed::CommandResult hud = s.run("entity.create", obj({{"name", j::Value("Hud")}}));
        const ed::CommandResult cam = s.run("entity.create", obj({{"name", j::Value("Camera")}}));
        JAGE_CHECK(hud.ok && cam.ok);
        if (!hud.ok || !cam.ok) return;
        const std::string hud_id = hud.value.find("created")->as_string();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(hud_id)}, {"type", j::Value("UiDocument")}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(hud_id)}, {"type", j::Value("UiDocument")}, {"field", j::Value("markup")}, {"value", j::Value(xml->id.str())}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(hud_id)}, {"type", j::Value("UiDocument")}, {"field", j::Value("stylesheet")}, {"value", j::Value(uss->id.str())}})).ok);
        JAGE_CHECK(s.run("component.add", obj({{"id", *cam.value.find("created")}, {"type", j::Value("Camera")}})).ok);
        JAGE_CHECK(s.run("scene.save").ok);
        s.close_project();
        s.shutdown();
    }
    Editor e(root);
    JAGE_CHECK(e.ok && e.frames(3));
    if (!e.ok) return;
    ed::GameView& v = e.view();
    const auto settle = [&] {
        for (int i = 0; i < 60 && v.stale(); ++i) JAGE_CHECK(e.frames(1));
        return !v.stale();
    };
    JAGE_CHECK(settle() && v.stats().renders > 0);
    std::vector<std::uint8_t> rgba_initial;
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(capture(v, rgba_initial, w, h) && !rgba_initial.empty());
    if (!rgba_initial.empty()) {
        const std::uint8_t* px = at(rgba_initial, w, w / 8, h / 8);
        JAGE_CHECK(px[0] > 200 && px[1] < 64 && px[2] > 200);
    }
    JAGE_CHECK(sc::bindings::ui_dump().find("ALPHA") != std::string::npos);
    // localisation terms saved while idle: no file under assets/ changed, so the view must redraw from the document reload
    JAGE_CHECK(settle());
    const std::uint64_t idle_terms = v.stats().renders;
    JAGE_CHECK(write_terms("OMEGA"));
    const std::int64_t saved_terms = p::monotonic_ns();
    std::int64_t drawn_terms = -1;
    for (int i = 0; i < 120 && drawn_terms < 0; ++i) {
        JAGE_CHECK(e.frames(1));
        if (v.stats().renders > idle_terms) drawn_terms = p::monotonic_ns() - saved_terms;
        else p::sleep_ns(10'000'000);
    }
    std::printf("    the saved terms drew after %.0f ms\n", static_cast<double>(drawn_terms) / 1e6);
    JAGE_CHECK(drawn_terms >= 0);
    const std::string dump = sc::bindings::ui_dump();
    JAGE_CHECK(dump.find("OMEGA") != std::string::npos && dump.find("ALPHA") == std::string::npos);
    std::vector<std::uint8_t> rgba_terms;
    JAGE_CHECK(capture(v, rgba_terms, w, h) && rgba_terms.size() == rgba_initial.size() && rgba_terms != rgba_initial);
    // stylesheet saved in green without touching markup: the next look restyles in place and the view draws green
    JAGE_CHECK(settle());
    const auto reload_sum = [] {
        std::uint64_t total = 0;
        for (const sc::bindings::UiDocumentInfo& d : sc::bindings::ui_documents()) total += d.reloads;
        return total;
    };
    const std::uint64_t reloads_before = reload_sum();
    std::uint64_t idle_sheet = v.stats().renders;
    JAGE_CHECK(p::write_text(p::join(root, "assets/ui/hud.uss"), green_sheet));
    const std::int64_t saved_sheet = p::monotonic_ns();
    std::int64_t drawn_sheet = -1;
    for (int i = 0; i < 120 && drawn_sheet < 0; ++i) {
        JAGE_CHECK(e.frames(1));
        if (reload_sum() > reloads_before && v.stats().renders > idle_sheet) drawn_sheet = p::monotonic_ns() - saved_sheet;
        else {
            if (reload_sum() == reloads_before) idle_sheet = v.stats().renders;
            p::sleep_ns(10'000'000);
        }
    }
    std::printf("    the saved stylesheet drew after %.0f ms\n", static_cast<double>(drawn_sheet) / 1e6);
    JAGE_CHECK(drawn_sheet >= 0);
    std::vector<std::uint8_t> rgba_sheet;
    JAGE_CHECK(capture(v, rgba_sheet, w, h) && !rgba_sheet.empty());
    if (!rgba_sheet.empty()) {
        const std::uint8_t* px = at(rgba_sheet, w, w / 8, h / 8);
        JAGE_CHECK(px[0] < 64 && px[1] > 200 && px[2] < 64);
    }
}

JAGE_TEST(gameview, status_after_a_mirror_rebuild_with_the_tab_hidden_reads_the_new_world) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-rebuild");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok && e.frames(2) && e.view().host() != nullptr);
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2) && e.s.run("play.stop").ok && e.frames(1));
    // the Scene tab in front: the Game View keeps its host and draws nothing; a structural edit rebuilds the mirror's world
    JAGE_CHECK(e.s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && e.frames(2) && !e.view().visible());
    const jage::ecs::World* old_world = ed::edit_mirror(e.s).world();
    JAGE_CHECK(e.s.run("entity.create", obj({{"name", j::Value("Extra")}})).ok);
    JAGE_CHECK(ed::edit_mirror(e.s).sync(error) && ed::edit_mirror(e.s).world() != nullptr);
    std::printf("    the mirror's world %s\n", ed::edit_mirror(e.s).world() != old_world ? "rebuilt" : "kept");
    // the status reads the mirror's world of now: its camera (its documents come with the next services frame of a shown tab)
    const j::Value status = e.s.run("game.status").value;
    JAGE_CHECK(status.find("frame_camera")->as_int() != 0 && status.find("documents")->as_int() >= 0);
    JAGE_CHECK(e.s.run("game.configure", obj({{"source", j::Value("splash")}})).ok && e.s.run("game.configure", obj({{"source", j::Value("game")}})).ok);
}

JAGE_TEST(gameview, presets_and_the_choice_come_back_with_the_project) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-prefs");
    Project other("gameview-prefs-other");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error) && make_project(other, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    {
        Editor e(pr.dir.path());
        JAGE_CHECK(e.ok);
        JAGE_CHECK(e.s.run("game.preset.add", obj({{"name", j::Value("Square")}, {"kind", j::Value("aspect")}, {"width", j::Value(1)}, {"height", j::Value(1)}})).ok);
        JAGE_CHECK(e.s.run("game.configure", obj({{"preset", j::Value("Square")}, {"statistics", j::Value(true)}})).ok);
    }
    // a second start, the view made before the project opens as jage editor makes it
    {
        Editor e(pr.dir.path());
        JAGE_CHECK(e.ok);
        const j::Value status = e.s.run("game.status").value;
        std::printf("    after a second start: preset %s, statistics %d\n", status.find("preset")->find("name")->as_string().c_str(), status.find("statistics")->as_bool());
        JAGE_CHECK(status.find("preset")->find("name")->as_string() == "Square" && status.find("statistics")->as_bool());
        // an unrelated change keeps what is stored
        JAGE_CHECK(e.s.run("game.configure", obj({{"zoom", j::Value("fit")}})).ok);
        std::string prefs;
        JAGE_CHECK(p::read_text(e.s.preferences_file(), prefs) && prefs.find("\"Square\"") != std::string::npos);
        // another project in the same editor starts from the defaults
        std::string open_error;
        JAGE_CHECK(e.app->open_project(other.dir.path(), open_error) && e.frames(1));
        JAGE_CHECK(e.view().preset().name == "Free" && e.view().presets().size() == ed::builtin_game_presets().size() && !e.view().statistics());
    }
}

JAGE_TEST(gameview, without_a_shown_game_tab_editor_keys_never_reach_the_game) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-nohost");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    const JageApi& api = sc::api();
    const std::uint32_t space = api.input_key_named("Space", 5);
    // Show on Play off and the Game tab closed: no host
    JAGE_CHECK(e.s.run("game.configure", obj({{"show_on_play", j::Value(false)}})).ok && e.s.run("window.close", obj({{"panel", j::Value("game")}})).ok && e.frames(2));
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2) && e.view().host() == nullptr);
    JAGE_CHECK(e.s.run("game.key", obj({{"key", j::Value("Space")}, {"down", j::Value(true)}})).ok && e.frames(1));
    const std::int32_t no_tab = api.input_key(space, JAGE_INPUT_DOWN);
    JAGE_CHECK(e.s.run("game.key", obj({{"key", j::Value("Space")}, {"down", j::Value(false)}})).ok && e.frames(1));
    // the Game tab closed in play
    JAGE_CHECK(e.s.run("window.show", obj({{"panel", j::Value("game")}})).ok && e.frames(2) && e.view().host() != nullptr);
    JAGE_CHECK(e.s.run("window.close", obj({{"panel", j::Value("game")}})).ok && e.frames(2) && e.view().host() == nullptr);
    JAGE_CHECK(e.s.run("game.key", obj({{"key", j::Value("Space")}, {"down", j::Value(true)}})).ok && e.frames(1));
    const std::int32_t closed = api.input_key(space, JAGE_INPUT_DOWN);
    std::printf("    Space without a Game tab %d, after its close %d, gate closed %d\n", no_tab, closed, sc::bindings::input_closed());
    JAGE_CHECK(no_tab == 0 && closed == 0 && sc::bindings::input_closed());
    JAGE_CHECK(e.s.run("game.key", obj({{"key", j::Value("Space")}, {"down", j::Value(false)}})).ok && e.frames(1) && e.s.run("play.stop").ok);
    JAGE_CHECK(e.s.run("game.configure", obj({{"show_on_play", j::Value(true)}})).ok);
}

JAGE_TEST(gameview, window_events_reach_the_game_and_its_overlay_in_target_points) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-target-events");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    ed::GameView& v = e.view();
    // 1280 x 720 fitted into the 320 x 180 point image at 1 pixel per point, and Free at 2 pixels per point
    for (const auto& [dpi, preset] : {std::pair<int, const char*>{1, "1280x720"}, {2, "Free"}}) {
        e.app->set_dpi(static_cast<float>(dpi));
        JAGE_CHECK(e.s.run("game.configure", obj({{"preset", j::Value(preset)}})).ok && e.frames(1));
        v.set_area(100, 50, 320, 180);
        std::uint32_t tw = 0, th = 0;
        float scale = 1;
        v.target_size(tw, th, scale);
        p::Event click;
        click.type = p::EventType::MouseDown;
        click.x = 260;
        click.y = 140;
        const p::Event t = v.to_target(click);
        std::printf("    %s at %d pixels per point: window 260 140 is target point %.2f %.2f of %.0f x %.0f\n", preset, dpi, static_cast<double>(t.x), static_cast<double>(t.y),
                    static_cast<double>(static_cast<float>(tw) / scale), static_cast<double>(static_cast<float>(th) / scale));
        JAGE_CHECK(std::fabs(t.x / (static_cast<float>(tw) / scale) - 0.5f) < 0.005f && std::fabs(t.y / (static_cast<float>(th) / scale) - 0.5f) < 0.005f);
    }
}

JAGE_TEST(gameview, input_at_two_pixels_per_point_maps_to_target_pixels) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-input-2x");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    e.app->set_dpi(2);
    ed::GameView& v = e.view();
    v.set_area(100, 50, 320, 180);
    JAGE_CHECK(e.frames(2));
    std::uint32_t tw = 0, th = 0;
    float scale = 0;
    v.target_size(tw, th, scale);
    JAGE_CHECK(tw == 640 && th == 360 && scale == 2);
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2) && e.s.run("game.focus", obj({{"on", j::Value(true)}})).ok);
    // the target point 80, 45 (a quarter in) is target pixel 160, 90
    JAGE_CHECK(e.s.run("game.pointer", obj({{"x", j::Value(80)}, {"y", j::Value(45)}})).ok && e.frames(1));
    JagePointerState st{};
    sc::api().input_pointer(&st);
    std::printf("    target %ux%u at %.0fx: pointer at %.2f %.2f pixels\n", tw, th, static_cast<double>(scale), static_cast<double>(st.x), static_cast<double>(st.y));
    JAGE_CHECK(std::fabs(st.x - 160) < 0.5f && std::fabs(st.y - 90) < 0.5f);
    JAGE_CHECK(e.s.run("play.stop").ok);
}

namespace {
// Mouse.Current.Delta of the last frame, in target pixels.
bool game_moved(float x, float y) {
    JagePointerState st{};
    sc::api().input_pointer(&st);
    const bool ok = std::fabs(st.delta_x - x) < 0.01f && std::fabs(st.delta_y - y) < 0.01f;
    if (!ok) std::printf("    the game's mouse moved by %g %g, not by %g %g\n", static_cast<double>(st.delta_x), static_cast<double>(st.delta_y), static_cast<double>(x), static_cast<double>(y));
    return ok;
}
j::Value target_point(double x, double y) { return obj({{"x", j::Value(x)}, {"y", j::Value(y)}}); }
}  // namespace

// Bug: under a locked cursor each game.pointer turned the game's camera by the whole place it names.
JAGE_TEST(gameview, game_pointer_under_a_locked_cursor_moves_by_the_way_from_its_last_place) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-pointer-lock");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    JAGE_CHECK(e.s.run("game.configure", obj({{"preset", j::Value("1280x720")}})).ok);
    e.view().set_area(100, 50, 320, 180);
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2) && e.s.run("game.focus", obj({{"on", j::Value(true)}})).ok);
    const auto point = [&](double x, double y) { return e.s.run("game.pointer", target_point(x, y)).ok && e.frames(1); };
    JAGE_CHECK(point(200, 200) && game_moved(0, 0));
    sc::api().input_set_cursor(JAGE_CURSOR_LOCKED, 0);
    JAGE_CHECK(p::cursor_captured(e.view().window()));
    JAGE_CHECK(point(640, 360) && game_moved(0, 0));
    JAGE_CHECK(point(640, 360) && game_moved(0, 0));
    JAGE_CHECK(point(1240, 320) && game_moved(600, -40));  // a fast way passes whole
    sc::api().input_set_cursor(JAGE_CURSOR_NONE, 1);
    JAGE_CHECK(point(100, 100) && game_moved(0, 0));
    JAGE_CHECK(point(140, 100) && game_moved(40, 0));
    JAGE_CHECK(e.s.run("play.stop").ok);
}

// Bug: the first place of a new client was compared with where the client before it left the pointer.
JAGE_TEST(gameview, the_first_pointer_place_of_a_new_client_is_no_motion) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-pointer-client");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    JAGE_CHECK(e.s.run("game.configure", obj({{"preset", j::Value("1280x720")}})).ok);
    e.view().set_area(100, 50, 320, 180);
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2) && e.s.run("game.focus", obj({{"on", j::Value(true)}})).ok);
    const auto ask = [](ed::McpServer& client, const char* method, j::Value params) {
        return client.handle(j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1)}, {"method", j::Value(method)}, {"params", std::move(params)}})));
    };
    const auto opens = [&](ed::McpServer& client) { return ask(client, "initialize", obj({})).find("serverInfo") != std::string::npos; };
    const auto point = [&](ed::McpServer& client, double x, double y) {
        const std::string answer = ask(client, "tools/call", obj({{"name", j::Value("game.pointer")}, {"arguments", target_point(x, y)}}));
        return answer.find("\"isError\":false") != std::string::npos && e.frames(1);
    };
    ed::McpServer first(e.s), second(e.s);
    JAGE_CHECK(opens(first) && point(first, 640, 360) && game_moved(0, 0));
    JAGE_CHECK(point(first, 680, 360) && game_moved(40, 0));
    JAGE_CHECK(opens(second) && point(second, 100, 100) && game_moved(0, 0));
    JAGE_CHECK(point(second, 100, 140) && game_moved(0, 40));
    JAGE_CHECK(e.s.run("play.stop").ok);
}

// Bug: play focus taken back gave the game what the mouse had moved over the editor in that frame.
JAGE_TEST(gameview, play_focus_taken_back_brings_no_motion_from_the_editor) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-pointer-focus");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    JAGE_CHECK(e.s.run("game.configure", obj({{"preset", j::Value("1280x720")}})).ok);
    ed::GameView& v = e.view();
    v.set_area(100, 50, 320, 180);
    const auto mouse = [&](float x, float y) {
        p::Event m;
        m.type = p::EventType::MouseMove;
        m.window = v.window();
        m.x = x;
        m.y = y;
        p::backend::queue_event(m);
        return e.frames(1);
    };
    const auto focus = [&](bool on) { return e.s.run("game.focus", obj({{"on", j::Value(on)}})).ok && v.focused() == on; };
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2) && focus(true) && focus(false));
    JAGE_CHECK(mouse(700, 400) && mouse(200, 100) && focus(true) && game_moved(0, 0));
    JAGE_CHECK(mouse(300, 100) && game_moved(0, 0));
    JAGE_CHECK(mouse(310, 100) && game_moved(40, 0));  // 10 window points of an image at a quarter of its size
    JAGE_CHECK(e.s.run("play.stop").ok);
}

// The window system takes the key window as AppKit tells it: the focus loss at once, its WindowBlur at the next poll; a lock asked between them never holds.
JAGE_TEST(gameview, the_window_systems_blur_between_the_lock_and_stop_ends_play_focus_and_leaves_the_cursor_free) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-system-blur");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    ed::GameView& v = e.view();
    const JageApi& api = sc::api();
    const auto locked = [&] { return p::cursor_captured(v.window()); };
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(2) && e.s.run("game.focus", obj({{"on", j::Value(true)}})).ok);
    api.input_set_cursor(JAGE_CURSOR_LOCKED, 0);
    JAGE_CHECK(e.frames(1) && locked() && v.focused());
    p::backend::window_deactivated(v.window());
    p::Event blur;
    blur.type = p::EventType::WindowBlur;
    blur.window = v.window();
    p::backend::queue_event(blur);
    api.input_set_cursor(JAGE_CURSOR_LOCKED, 0);
    const bool between = locked();
    JAGE_CHECK(e.frames(1));
    std::printf("    locked between the focus loss and its blur %d; after the blur: play focus %d, locked %d, input closed %d\n", between, v.focused(), locked(), sc::bindings::input_closed());
    JAGE_CHECK(!between && !v.focused() && !locked() && sc::bindings::input_closed());
    p::Event back;
    back.type = p::EventType::WindowFocus;
    back.window = v.window();
    p::backend::queue_event(back);
    JAGE_CHECK(e.frames(1) && !v.focused() && !locked());
    JAGE_CHECK(e.s.run("play.stop").ok && e.frames(1) && !locked());
}

// ---- windowed (only where the run may open windows, the GUI job) --------------------------------------------------

namespace {
// A windowed editor on the project; false with a line when this run may not open windows.
bool windowed(ed::Session& s, std::unique_ptr<ed::EditorApp>& app, const std::string& root) {
    if (!jage::test::windows_allowed()) return false;
    if (!p::init() || !p::has_display()) { std::printf("    no display: the windowed cases need one\n"); return false; }
    s.autosave_enabled = false;
    app = std::make_unique<ed::EditorApp>(s, false);
    std::string error;
    if (!app->init(error) || !app->open_project(root, error)) { std::printf("    %s\n", error.c_str()); app.reset(); return false; }
    return s.run("window.show", obj({{"panel", j::Value("game")}})).ok && app->frame(0.016f);
}

// In a window Play starts in steps beside the frames: starts it and goes on until it runs.
bool plays(ed::Session& s, const auto& frames, j::Value options = obj({})) {
    if (!s.run("play.start", std::move(options)).ok) return false;
    const jage::test::HangDeadline wait(120.0);
    while ((s.play_starting() || !s.playing()) && wait.open()) if (!frames(1)) return false;
    return s.playing() && !s.play_starting();
}
}  // namespace

JAGE_TEST(gameview, scene_view_then_game_view_of_a_new_game_logs_no_asset_warnings) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-scene-then-game", false);
    std::string error;
    JAGE_CHECK(template_project(dir, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    struct Sink {
        void* prev_user = nullptr;
        jage::core::DiagnosticSink prev = jage::core::diagnostic_sink(&prev_user);
        std::atomic<int> asset_warnings{0};
        Sink() {
            jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) {
                auto* self = static_cast<Sink*>(u);
                if (d.severity >= jage::core::Severity::Warning && d.subsystem == "assets") self->asset_warnings.fetch_add(1, std::memory_order_relaxed);
                if (self->prev != nullptr) self->prev(d, self->prev_user);
            }, this);
        }
        ~Sink() { jage::core::set_diagnostic_sink(prev, prev_user); }
    } sink;
    Editor e(dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    // Scene view picks and renders first, creating CSG render children on the shared edit mirror; Game view draws next.
    JAGE_CHECK(e.s.run("viewport.pick", obj({{"x", j::Value(320)}, {"y", j::Value(180)}})).ok);
    JAGE_CHECK(e.s.run("viewport.render", obj({{"width", j::Value(320)}, {"height", j::Value(180)}, {"frames", j::Value(4)}})).ok);
    JAGE_CHECK(e.s.run("game.render", obj({})).ok);
    JAGE_CHECK(e.frames(4));
    std::printf("    asset warnings after Scene view then Game view: %d\n", sink.asset_warnings.load());
    JAGE_CHECK(sink.asset_warnings.load() == 0);
}

// Bug: a still view in Edit Mode rested between two levels of the scene clipmap, and the next frame drawn for another reason changed its light.
JAGE_TEST(gameview, a_still_edit_mode_view_draws_on_until_the_light_is_built) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-still-light", false);
    std::string error;
    JAGE_CHECK(template_project(dir, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    ed::GameView& v = e.view();
    JAGE_CHECK(e.frames(2) && !e.s.playing() && v.host() != nullptr);
    if (v.host() == nullptr) return;
    for (const jage::test::HangDeadline until(300); until.open() && (v.stats().renders == 0 || v.stale());) JAGE_CHECK(e.frames(1));
    jage::renderer::Renderer* r = v.host()->renderer();
    JAGE_CHECK(r != nullptr && !v.stale());
    if (r == nullptr) return;
    const jage::renderer::SceneClipmap* clipmap = r->scene_clipmap();
    const bool on = clipmap != nullptr && clipmap->tier() != jage::renderer::SceneClipmapTier::Off;
    if (e.app->device() != nullptr && e.app->device()->capabilities().backend == jage::rhi::Backend::Metal) JAGE_CHECK(on);
    const std::uint64_t rests = v.stats().renders;
    std::printf("    at rest after %llu frames, clipmap %s\n", static_cast<unsigned long long>(rests), on ? "on" : "off");
    JAGE_CHECK(r->sky_light_settled() && (!on || clipmap->stats().settled));
    JAGE_CHECK(e.frames(10) && v.stats().renders == rests);
}

JAGE_TEST(gameview, edit_mode_releases_idle_shadow_depth_transient_once_converged) {
    if (!jage::test::require_native_backend("the Game View")) return;
    const jage::test::TempDir dir("gameview-edit-shadow-trim", false);
    std::string error;
    JAGE_CHECK(template_without_clipmap(dir, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Editor e(dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    jage::rhi::Device* dev = e.app->device();
    JAGE_CHECK(dev != nullptr);
    if (dev == nullptr) return;
    struct MemTotals { std::uint64_t live = 0, shadow_live = 0, shadow_deferred = 0; };
    const auto measure = [&] {
        MemTotals m;
        for (const jage::rhi::MemoryUse& u : dev->memory_by_name()) {
            const bool shadow = u.name == "shadow-depth" || u.name == "local-shadow-depth";
            if (u.deferred) { if (shadow) m.shadow_deferred += u.bytes; continue; }
            m.live += u.bytes;
            if (shadow) m.shadow_live += u.bytes;
        }
        return m;
    };
    // Close Game tab and advance SceneView past kHeapIdleFrames (120) at 1280x720 for the settled closed baseline.
    JAGE_CHECK(e.s.run("window.close", obj({{"panel", j::Value("game")}})).ok && e.frames(2));
    ed::SceneView& sv = ed::scene_view(e.s);
    sv.set_size(1280, 720);
    // a view draws nothing until its shaders are made, however many frames pass
    for (const jage::test::HangDeadline until(300); until.open() && (sv.stats().renders == 0 || sv.stale());) JAGE_CHECK(e.painted(1));
    JAGE_CHECK(sv.stats().renders > 0 && !sv.stale());
    const ed::OpenDocument* doc = e.s.active();
    const std::vector<jage::scene::LocalId> ids = doc != nullptr && doc->doc != nullptr ? doc->doc->all() : std::vector<jage::scene::LocalId>{};
    JAGE_CHECK(!ids.empty());
    if (ids.empty()) return;
    const jage::scene::LocalId first_entity = ids.front();
    for (int i = 0; i < 122; ++i) {
        if ((i & 1) == 0) e.s.select({first_entity}, first_entity); else e.s.clear_selection();
        dev->begin_frame();
        JAGE_CHECK(sv.render_in_frame(error));
        dev->end_frame();
    }
    e.s.clear_selection();
    dev->wait_idle();
    dev->begin_frame();
    dev->end_frame();
    const MemTotals closed = measure();
    JAGE_CHECK(closed.shadow_live == 0 && closed.shadow_deferred == 0 && closed.live > 0);
    // Open Game tab in Edit Mode and let it converge.
    JAGE_CHECK(e.s.run("window.show", obj({{"panel", j::Value("game")}})).ok && e.frames(2));
    ed::GameView& v = e.view();
    JAGE_CHECK(!e.s.playing() && v.host() != nullptr);
    if (v.host() == nullptr) return;
    for (const jage::test::HangDeadline until(300); until.open() && (v.stats().renders == 0 || v.stale());) JAGE_CHECK(e.frames(1));
    const std::uint64_t settled = v.stats().renders;
    JAGE_CHECK(settled > 0 && !v.stale());
    // Ten idle frames draw nothing more; wait_idle + one idle frame lets reclaim_deferred free the deferred handle too.
    JAGE_CHECK(e.frames(10) && v.stats().renders == settled);
    dev->wait_idle();
    JAGE_CHECK(e.frames(1) && v.stats().renders == settled);
    const MemTotals open = measure();
    const jage::rhi::TextureDesc td = v.target().valid() ? dev->texture_desc(v.target()) : jage::rhi::TextureDesc{};
    const std::uint64_t target_bytes = static_cast<std::uint64_t>(td.width) * td.height * jage::rhi::format_bytes_per_block(td.format);
    const std::uint64_t bound = 2 * closed.live + target_bytes;
    std::printf("    edit mode settled after %llu renders: closed=%.2f MiB, open=%.2f MiB, bound=%.2f MiB, shadow_live=%.2f MiB, shadow_deferred=%.2f MiB\n",
                static_cast<unsigned long long>(settled),
                static_cast<double>(closed.live) / (1024.0 * 1024.0),
                static_cast<double>(open.live) / (1024.0 * 1024.0),
                static_cast<double>(bound) / (1024.0 * 1024.0),
                static_cast<double>(open.shadow_live) / (1024.0 * 1024.0),
                static_cast<double>(open.shadow_deferred) / (1024.0 * 1024.0));
    JAGE_CHECK(open.shadow_live == 0 && open.shadow_deferred == 0);
    JAGE_CHECK(open.live <= bound);
    // Play Mode still starts and renders cleanly after idle transients were released.
    JAGE_CHECK(e.s.run("play.start", obj({{"compile", j::Value(false)}})).ok && e.s.playing());
    const std::uint64_t play_before = v.stats().renders;
    JAGE_CHECK(e.frames(4) && v.stats().renders > play_before);
    JAGE_CHECK(e.s.run("play.stop").ok && e.frames(2));
}

JAGE_TEST(gameview_gui, the_cursor_locks_with_play_focus_and_every_way_out_releases_it) {
    Project pr("gameview-cursor");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    if (!windowed(s, app, pr.dir.path())) { std::printf("    runs without a window: nothing to lock\n"); return; }
    ed::GameView& v = ed::game_view(s);
    std::uint32_t system_blurs = 0;  // the window system's own blurs of the view's window
    bool system_focus = true;        // its last word on that window: no blur, or a focus after it
    const auto frames = [&](int n) {
        for (int i = 0; i < n; ++i) {
            if (!app->frame(0.016f)) return false;
            for (const p::Event& e : p::frame_events()) {
                if (e.window != v.window()) continue;
                if (e.type == p::EventType::WindowBlur) { ++system_blurs; system_focus = false; }
                if (e.type == p::EventType::WindowFocus) system_focus = true;
            }
        }
        return true;
    };
    const JageApi& api = sc::api();
    const auto locked = [&] { return p::cursor_captured(v.window()); };
    const auto focus_and_lock = [&] {
        if (!s.run("game.focus", obj({{"on", j::Value(true)}})).ok) return false;
        api.input_set_cursor(JAGE_CURSOR_LOCKED, 0);
        return frames(2) && locked();
    };
    const auto regain_key = [&] {
        if (system_focus) return true;
        std::string why;
        if (!p::raise_process_window(p::current_process_id(), why)) std::printf("    the editor did not come to the front: %s\n", why.c_str());
        p::focus_window(v.window());
        for (int i = 0; i < 120 && !system_focus; ++i) if (!frames(1)) return false;
        return system_focus;
    };
    // Another application taking the key window ends play focus as a blur does: that step runs again once the window has the key back.
    const auto way_out = [&](const char* name, const auto& step) {
        for (int attempt = 1; attempt <= 3; ++attempt) {
            const std::uint32_t before = system_blurs;
            if (step()) return true;
            if (system_blurs == before) { std::printf("    %s: failed with the key window held\n", name); return false; }
            std::printf("    %s: the window system took the key window, attempt %d\n", name, attempt);
            if (!regain_key()) { std::printf("    %s: the window did not get the key window back\n", name); return false; }
        }
        return false;
    };
    JAGE_CHECK(way_out("Focus on Play", [&] { return (!s.playing() || s.run("play.stop").ok) && plays(s, frames) && frames(3) && v.focused(); }));
    p::Event esc;
    esc.type = p::EventType::KeyDown;
    esc.key = p::Key::Escape;
    esc.mods.shift = true;
    esc.window = v.window();
    JAGE_CHECK(way_out("Shift+Escape", [&] { if (!focus_and_lock()) return false; app->handle_event(esc); return frames(1) && !v.focused() && !locked(); }));
    p::Event blur;
    blur.type = p::EventType::WindowBlur;
    blur.window = v.window();
    JAGE_CHECK(way_out("the window's blur", [&] { if (!focus_and_lock()) return false; app->handle_event(blur); return frames(1) && !v.focused() && !locked(); }));
    // a click outside the tab, the cursor free (a captured cursor's click never ends the focus)
    p::Event click;
    click.type = p::EventType::MouseDown;
    click.button = p::MouseButton::Left;
    click.x = 1;
    click.y = 1;
    click.window = v.window();
    JAGE_CHECK(way_out("a click outside, the cursor free", [&] {
        if (!focus_and_lock()) return false;
        api.input_set_cursor(JAGE_CURSOR_NONE, 1);
        if (!frames(1) || locked() || !v.focused()) return false;
        app->handle_event(click);
        return frames(1) && !v.focused() && !locked();
    }));
    JAGE_CHECK(way_out("a click outside, the cursor captured", [&] { if (!focus_and_lock()) return false; app->handle_event(click); return v.focused(); }));
    const auto show = [&] { return s.run("window.show", obj({{"panel", j::Value("game")}})).ok && frames(2); };
    JAGE_CHECK(way_out("the tab's close", [&] { return show() && focus_and_lock() && s.run("window.close", obj({{"panel", j::Value("game")}})).ok && frames(2) && !locked(); }));
    JAGE_CHECK(way_out("Stop", [&] { return show() && focus_and_lock() && s.run("play.stop").ok && frames(1) && !locked(); }));
    std::printf("    the window system's blurs of the window: %u\n", system_blurs);
    app.reset();
    s.shutdown();
}

JAGE_TEST(gameview_gui, without_a_game_tab_the_game_cannot_lock_the_cursor) {
    Project pr("gameview-cursor-nohost");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    if (!windowed(s, app, pr.dir.path())) { std::printf("    runs without a window: nothing to lock\n"); return; }
    const auto frames = [&](int n) { for (int i = 0; i < n; ++i) if (!app->frame(0.016f)) return false; return true; };
    JAGE_CHECK(s.run("game.configure", obj({{"show_on_play", j::Value(false)}})).ok && s.run("window.close", obj({{"panel", j::Value("game")}})).ok && frames(2));
    JAGE_CHECK(plays(s, frames) && frames(2) && ed::game_view(s).host() == nullptr);
    sc::api().input_set_cursor(JAGE_CURSOR_LOCKED, 0);
    JAGE_CHECK(frames(2));
    std::printf("    the main window's cursor captured: %d\n", p::cursor_captured(app->main_window().window));
    JAGE_CHECK(!p::cursor_captured(app->main_window().window));
    JAGE_CHECK(s.run("play.stop").ok && s.run("game.configure", obj({{"show_on_play", j::Value(true)}})).ok);
    app.reset();
    s.shutdown();
}

// F9 with play focus opens the host's overlay; a click at the image's centre in window points pins the frame's centre.
JAGE_TEST(gameview_gui, an_annotation_pin_lands_where_it_is_clicked) {
    Project pr("gameview-annotate");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    if (!windowed(s, app, pr.dir.path())) { std::printf("    runs without a window: no overlay\n"); return; }
    if (!jage::player::annotate_overlay_built()) { std::printf("    the annotation overlay is not built here\n"); app.reset(); s.shutdown(); return; }
    const auto frames = [&](int n) { for (int i = 0; i < n; ++i) if (!app->frame(0.016f)) return false; return true; };
    ed::GameView& v = ed::game_view(s);
    for (const char* preset : {"1280x720", "Free"}) {
        JAGE_CHECK(s.run("game.configure", obj({{"preset", j::Value(preset)}})).ok && plays(s, frames) && frames(4));
        JAGE_CHECK(s.run("game.focus", obj({{"on", j::Value(true)}})).ok);
        p::Event f9;
        f9.type = p::EventType::KeyDown;
        f9.key = p::Key::F9;
        f9.window = v.window();
        app->handle_event(f9);
        for (int i = 0; i < 10 && !v.annotate_overlay_open(); ++i) (void)frames(1);
        JAGE_CHECK(v.annotate_overlay_open());
        // the console session's window may lose the key focus between frames: the click comes with the focus held
        JAGE_CHECK(s.run("game.focus", obj({{"on", j::Value(true)}})).ok);
        const ed::GameView::Placement pl = v.placement();
        p::Event click;
        click.type = p::EventType::MouseDown;
        click.button = p::MouseButton::Left;
        click.x = pl.x + pl.width / 2;
        click.y = pl.y + pl.height / 2;
        click.window = v.window();
        const bool took = v.take_event(click);
        click.type = p::EventType::MouseUp;
        (void)v.take_event(click);
        std::printf("    the click at %.1f %.1f taken by the game %d, the overlay open %d\n", static_cast<double>(pl.x + pl.width / 2), static_cast<double>(pl.y + pl.height / 2), took, v.annotate_overlay_open());
        const std::vector<std::array<float, 2>> pins = v.host() != nullptr ? v.host()->annotate_draft_pins() : std::vector<std::array<float, 2>>{};
        std::printf("    %s at %.2f pixels per point: %zu pins, the last at %.3f %.3f\n", preset, static_cast<double>(app->main_window().dpi), pins.size(),
                    static_cast<double>(pins.empty() ? -1.0f : pins.back()[0]), static_cast<double>(pins.empty() ? -1.0f : pins.back()[1]));
        JAGE_CHECK(!pins.empty() && std::fabs(pins.back()[0] - 0.5f) < 0.01f && std::fabs(pins.back()[1] - 0.5f) < 0.01f);
        p::Event esc;
        esc.type = p::EventType::KeyDown;
        esc.key = p::Key::F9;
        esc.window = v.window();
        p::inject_key(v.window(), p::Key::W, true);
        JAGE_CHECK(frames(1) && v.annotate_overlay_open());
        JAGE_CHECK(s.run("game.focus", obj({{"on", j::Value(true)}})).ok);
        p::inject_key(v.window(), p::Key::F9, true);
        app->handle_event(esc);  // the hotkey again cancels the overlay
        JAGE_CHECK(frames(1) && !v.annotate_overlay_open());
        JAGE_CHECK(!p::key_down(p::Key::W) && !p::key_pressed(p::Key::F9) && !p::key_down(p::Key::F9));
        p::inject_key(v.window(), p::Key::W, false);
        p::inject_key(v.window(), p::Key::F9, false);
        JAGE_CHECK(frames(1) && !p::key_released(p::Key::W) && !p::key_released(p::Key::F9));
        JAGE_CHECK(frames(2) && s.run("play.stop").ok && frames(1));
    }
    app.reset();
    s.shutdown();
}

JAGE_TEST(gameview_gui, an_undocked_game_tab_draws_at_its_windows_scale) {
    if (!jage::test::require_native_backend("the undocked Game tab's render scale")) return;
    Project pr("gameview-undock");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    if (!windowed(s, app, pr.dir.path())) { std::printf("    runs without a window: nothing to undock\n"); return; }
    const auto frames = [&](int n) { for (int i = 0; i < n; ++i) if (!app->frame(0.016f)) return false; return true; };
    JAGE_CHECK(s.run("window.undock", obj({{"panel", j::Value("game")}})).ok && frames(4));
    const jage::ui::HostWindow* floating = nullptr;
    for (const auto& w : app->windows()) if (w->doc != nullptr && w->doc->root().find("panel-game") != nullptr) floating = w.get();
    JAGE_CHECK(floating != nullptr && floating != &app->main_window());
    if (floating == nullptr) return;
    ed::GameView& v = ed::game_view(s);
    std::uint32_t tw = 0, th = 0;
    float scale = 0;
    v.target_size(tw, th, scale);
    // in a window the Game view waits for the renderer's shader batch
    const std::int64_t give_up = p::monotonic_ns() + 120'000'000'000;
    while (v.stats().renders == 0 && p::monotonic_ns() < give_up) { JAGE_CHECK(frames(1)); p::sleep_ns(10'000'000); }
    std::printf("    floating window at %.2f pixels per point; target %ux%u at %.2f, %llu renders\n", static_cast<double>(floating->dpi), tw, th, static_cast<double>(scale), static_cast<unsigned long long>(v.stats().renders));
    JAGE_CHECK(v.window() == floating->window && scale == floating->dpi && v.stats().renders > 0);
    JAGE_CHECK(tw <= floating->width && th <= floating->height);
    // in Play the undocked view's game holds no key a screenshot shortcut took the ups of
    JAGE_CHECK(plays(s, frames) && frames(2) && s.run("game.focus", obj({{"on", j::Value(true)}})).ok && v.focused());
    JAGE_CHECK(screenshot_shortcut_leaves_the_game_nothing_held(floating->window, frames));
    JAGE_CHECK(s.run("play.stop").ok);
    app.reset();
    s.shutdown();
}

// A new letter is made beside the frames of a real window: its text waits for it, and the window at rest repaints once it is there.
JAGE_TEST(gameview_gui, a_new_letter_holds_no_frame_of_the_window) {
    if (!jage::test::windows_allowed()) { std::printf("    runs without a window: nothing is painted\n"); return; }
    if (!p::init() || !p::has_display()) { std::printf("    no display: the windowed case needs one\n"); return; }
    if (!jage::test::require_native_backend("the window")) return;
    const jage::jobs::ScopedStart pool;
    ui::WindowHostDesc desc;
    desc.subsystem = "test";
    desc.width = 320;
    desc.height = 160;
    ui::WindowHost host(desc);
    std::string error;
    if (!host.init(error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
    ui::HostWindow& w = host.main_window();
    const auto add = [&](const char* type, const char* text) -> ui::Element& {
        ui::Element& e = w.doc->root().add(ui::make_element(type));
        e.set_inline_property("align-self", "flex-start");
        e.set_text(text);
        return e;
    };
    ui::Element& label = add("Label", "plain");
    ui::Element& below = add("Label", "below");
    ui::Element& canvas = add("VisualElement", "");
    canvas.set_inline_property("width", "100px");
    canvas.set_inline_property("height", "30px");
    std::string by_hand = "plain";
    std::size_t drawn = 0;
    canvas.on_paint = [&](ui::Element&, ui::DrawList& out, const ui::Rect& r) {
        const std::size_t before = out.vertices().size();
        out.text(ui::layout_text(by_hand, {}, *out.paint_fonts()), *out.paint_fonts(), r.x, r.y, ui::Color::rgba(1, 1, 1, 1), ui::TextStyle{}.font_size);
        drawn = out.vertices().size() - before;
    };
    const auto frame = [&] {
        const jage::core::FrameThread frames("the test's frame");
        JAGE_CHECK(host.frame(0.016f));
    };
    const auto rests = [&] {
        const jage::test::HangDeadline deadline(20);
        for (int still = 0; still < 10 && deadline.open(); still = host.painted() || w.text_waits ? 0 : still + 1) {
            frame();
            p::wait_events(std::min(host.idle_wait(0.5), 0.02));
        }
        return deadline.open();
    };
    JAGE_CHECK(rests() && drawn == 20);

    // every worker is busy, so the letters are not made before the release
    std::atomic<bool> release{false};
    jage::jobs::Counter busy;
    for (unsigned i = 0; i < jage::jobs::worker_count(); ++i)
        jage::jobs::run({.name = "test-busy", .subsystem = "test", .fn = [&release] {
            const jage::test::HangDeadline deadline(3);
            while (!release.load(std::memory_order_acquire) && deadline.open()) p::sleep_ns(1'000'000);
        }, .signal = &busy, .background = true});
    jage::core::reset_frame_load_waits();
    const std::uint64_t before = host.repaints();
    label.set_text("pla\xD0\x96n");
    by_hand = "pla\xD0\xA9n";
    frame();
    const ui::Rect wide = label.box().world, under = below.box().world;
    const auto waits = jage::core::frame_load_waits();
    std::printf("    waits of the frame %llu, longest %.3f ms; text waits %d, drawn by hand %zu vertices\n", static_cast<unsigned long long>(waits.count),
                static_cast<double>(waits.longest_ns) * 1e-6, w.text_waits ? 1 : 0, drawn);
    JAGE_CHECK(waits.count == 0 && w.text_waits && host.painter().texts_waiting() == 1 && drawn == 0 && host.repaints() == before + 1);
    frame();
    frame();
    JAGE_CHECK(host.repaints() == before + 1 && !host.painted() && host.idle_wait(0.5) > 0 && host.idle_wait(0.5) <= 1.0 / 60);

    // no event comes: the loop's own wait ends for the letters
    release.store(true, std::memory_order_release);
    const jage::test::HangDeadline deadline(20);
    while (w.text_waits && deadline.open()) {
        p::wait_events(host.idle_wait(0.5));
        frame();
    }
    const ui::Rect wide_after = label.box().world, under_after = below.box().world;
    JAGE_CHECK(!w.text_waits && host.painter().texts_waiting() == 0 && drawn == 20 && host.repaints() > before + 1);
    JAGE_CHECK(wide.width == wide_after.width && wide.height == wide_after.height && under.y == under_after.y);
    JAGE_CHECK(rests() && jage::core::frame_load_waits().count == 0);
    jage::jobs::wait(busy);
}

JAGE_TEST(gameview_gui, undocked_game_tab_renders_scene_view_at_most_once_per_frame) {
    if (!jage::test::require_native_backend("the undocked Game tab's Scene view render count")) return;
    Project pr("gameview-undock-scene-once");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    if (!windowed(s, app, pr.dir.path())) { std::printf("    runs without a window: nothing to undock\n"); return; }
    // Add a shadow-casting directional sun and a greybox cube so temporal convergence keeps SceneView stale across frames.
    const ed::CommandResult sun = s.run("entity.create", obj({{"name", j::Value("Sun")}}));
    JAGE_CHECK(sun.ok);
    if (sun.ok) {
        const j::Value id = *sun.value.find("created");
        JAGE_CHECK(s.run("component.add", obj({{"id", id}, {"type", j::Value("Light")}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", id}, {"type", j::Value("Light")}, {"field", j::Value("shadows")}, {"value", j::Value(true)}})).ok);
    }
    const ed::CommandResult box = s.run("entity.create", obj({{"name", j::Value("Cube")}}));
    JAGE_CHECK(box.ok);
    if (box.ok) JAGE_CHECK(s.run("component.add", obj({{"id", *box.value.find("created")}, {"type", j::Value("CsgBrush")}})).ok);
    const auto frames = [&](int n) { for (int i = 0; i < n; ++i) if (!app->frame(0.016f)) return false; return true; };
    JAGE_CHECK(s.run("window.undock", obj({{"panel", j::Value("game")}})).ok && frames(4));
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && frames(2));
    JAGE_CHECK(app->windows().size() == 2);
    ed::GameView& v = ed::game_view(s);
    ed::SceneView& sv = ed::scene_view(s);
    const std::int64_t give_up = p::monotonic_ns() + 120'000'000'000;
    while ((v.stats().renders == 0 || sv.stats().renders == 0) && p::monotonic_ns() < give_up) {
        JAGE_CHECK(frames(1));
        p::sleep_ns(10'000'000);
    }
    JAGE_CHECK(v.stats().renders > 0 && sv.stats().renders > 0);
    // In Play Mode every window presents every frame and SceneView stays stale while converging.
    JAGE_CHECK(plays(s, frames, obj({{"compile", j::Value(false)}})) && frames(2));
    constexpr std::uint64_t kFrames = 20;
    const std::uint64_t sv0 = sv.stats().renders, gv0 = v.stats().renders, rp0 = app->repaints();
    JAGE_CHECK(frames(static_cast<int>(kFrames)));
    const std::uint64_t scene_renders = sv.stats().renders - sv0;
    const std::uint64_t game_renders = v.stats().renders - gv0;
    const std::uint64_t repaints = app->repaints() - rp0;
    std::printf("    undocked play (%zu windows, %llu frames): scene_renders=%llu game_renders=%llu repaints=%llu\n",
                app->windows().size(), static_cast<unsigned long long>(kFrames),
                static_cast<unsigned long long>(scene_renders), static_cast<unsigned long long>(game_renders),
                static_cast<unsigned long long>(repaints));
    JAGE_CHECK(repaints >= 2 * kFrames && game_renders == kFrames);
    JAGE_CHECK(scene_renders > 0 && scene_renders <= kFrames);
    JAGE_CHECK(s.run("play.stop").ok && frames(2));
    app.reset();
    s.shutdown();
}

namespace {
j::Value position(double x, double z) { return j::Value(j::Array{j::Value(x), j::Value(0.0), j::Value(z)}); }
bool set_position(ed::Session& s, jage::scene::LocalId id, double x, double z) {
    return s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", position(x, z)}})).ok;
}
bool click_game(Editor& e, std::string_view name) {
    jage::ui::Element* b = e.app->main_window().doc->root().find(name);
    if (!b || !b->on_click) return false;
    b->on_click(*b);
    return true;
}
}  // namespace

JAGE_TEST(gameview, a_pick_selects_the_running_entity_and_a_transform_edit_moves_it_until_stop) {
    if (!jage::test::require_native_backend("the offscreen Game View")) return;
    jage::test::TempDir dir("gameview-pick", false);
    std::string mesh, error;
    JAGE_CHECK(mesh_project(dir.path(), mesh, error));
    Editor e(dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    const auto id = e.s.active()->doc->find_name("Panel")->id;
    JAGE_CHECK(set_position(e.s, id, 0, -4));
    const auto hash = e.s.active()->doc->content_hash();
    JAGE_CHECK(e.s.run("game.configure", obj({{"preset", j::Value("1280x720")}})).ok);
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(3) && e.s.run("play.pause").ok);
    e.s.clear_selection();
    const auto pick = [&](const char* mode) { return e.s.run("game.pick", obj({{"x", j::Value(640)}, {"y", j::Value(360)}, {"mode", j::Value(mode)}})); };
    const auto hit = pick("replace");
    if (!hit.ok) std::printf("    offscreen game.pick: %s\n", hit.error.c_str());
    JAGE_CHECK(hit.ok && hit.value.find("editable") && hit.value.find("editable")->as_bool() && e.s.primary() == id);
    JAGE_CHECK(pick("toggle").ok && !e.s.primary().valid() && pick("add").ok && e.s.primary() == id);
    JAGE_CHECK(!pick("bogus").ok && !e.s.run("game.pick", obj({{"x", j::Value(1280)}, {"y", j::Value(0)}})).ok && e.s.primary() == id);
    const auto entity = e.s.play_entity(id);
    JAGE_CHECK(set_position(e.s, id, 20, -4));
    JAGE_CHECK(e.s.world()->get_read<jage::scene::Transform>(entity)->position.x == 20);
    const auto miss = pick("none");
    JAGE_CHECK(miss.ok && miss.value.find("hits")->as_array().empty() && e.s.primary() == id);
    JAGE_CHECK(pick("replace").ok && !e.s.primary().valid());
    JAGE_CHECK(e.s.run("play.stop").ok && e.s.active()->doc->content_hash() == hash);
    JAGE_CHECK(pick("replace").ok && e.s.primary() == id);
}

JAGE_TEST(gameview, select_hits_the_screen_document_in_target_pixels_without_focusing_the_game) {
    if (!jage::test::require_native_backend("the offscreen Game View")) return;
    Project pr("gameview-select");
    std::string error;
    JAGE_CHECK(make_project(pr, false, error, R"(<UI><Button name="go" style="position: absolute; left: 50%; top: 50%; width: 25%; height: 25%"/></UI>)"));
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    const j::Value at = obj({{"x", j::Value(400)}, {"y", j::Value(225)}});
    JAGE_CHECK(e.s.run("game.preset.add", obj({{"kind", j::Value("resolution")}, {"width", j::Value(640)}, {"height", j::Value(360)}, {"dpi_scale", j::Value(2.0)}, {"name", j::Value("Test2x")}})).ok);
    JAGE_CHECK(e.s.run("game.configure", obj({{"preset", j::Value("Test2x")}, {"interact", j::Value(true)}})).ok && e.frames(3));
    const auto hit = e.s.run("game.pick", at);
    JAGE_CHECK(hit.ok && hit.value.find("ui") && hit.value.find("ui")->find("name")->as_string() == "go" && e.s.primary().str() == pr.hud);
    JAGE_CHECK(click_game(e, "game-select") && !e.view().interact());
    JAGE_CHECK(e.s.run("play.start").ok && e.frames(3));
    const auto status = e.s.run("game.status");
    JAGE_CHECK(status.ok && status.value.find("select") && status.value.find("select")->as_bool() && !e.view().focused());
    auto* canvas = e.app->main_window().doc->root().find("game-canvas");
    JAGE_CHECK(canvas && canvas->on_pointer);
    if (!canvas || !canvas->on_pointer) return;
    e.s.clear_selection();
    e.view().set_area(20, 10, 800, 800);
    const auto pl = e.view().placement();
    canvas->on_pointer(*canvas, {"down", pl.x + pl.width * 0.625f, pl.y + pl.height * 0.625f, 1});
    JAGE_CHECK(e.s.primary().str() == pr.hud && !e.view().focused());
    jage::ui::DrawList draw;
    canvas->on_paint(*canvas, draw, {20, 10, 800, 800});
    JAGE_CHECK(draw.draw_count() == 1 && draw.batches()[0].texture != 0 && draw.vertices().back().mode != static_cast<std::uint32_t>(jage::ui::DrawMode::Image));  // the picture, the outline over it
    canvas->on_pointer(*canvas, {"down", pl.x + 5, pl.y - 5, 1});
    JAGE_CHECK(e.s.primary().str() == pr.hud);
    JAGE_CHECK(e.s.run("game.configure", obj({{"select", j::Value(false)}})).ok && e.s.run("game.focus", obj({{"on", j::Value(true)}})).ok);
    JAGE_CHECK(e.s.run("game.configure", obj({{"select", j::Value(true)}})).ok && !e.view().focused());
    JAGE_CHECK(!e.s.run("game.configure", obj({{"select", j::Value(true)}, {"interact", j::Value(true)}})).ok);
    JAGE_CHECK(e.s.run("play.stop").ok);
    p::ProcessResult result;
    const std::string_view args[] = {"edit", "game.pick", "--project", pr.dir.path(), "--scene", "main", "x=400", "y=225"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, result) && result.exit_code == 0 && result.stdout_text.find(pr.hud) != std::string::npos);
}

JAGE_TEST(gameview, pause_step_and_speed_from_the_tab_drive_the_play_clock) {
    if (!jage::test::require_native_backend("the offscreen Game View")) return;
    Project pr("gameview-clock");
    std::string error;
    JAGE_CHECK(make_project(pr, false, error));
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok && e.s.run("play.start").ok && e.frames(3));
    auto* sim = e.s.simulation();
    JAGE_CHECK(sim != nullptr);
    if (!sim) return;
    JAGE_CHECK(click_game(e, "game-pause") && e.s.paused());
    const auto before = sim->step();
    JAGE_CHECK(e.frames(4) && sim->step() == before);
    JAGE_CHECK(click_game(e, "game-step") && e.frames(1) && sim->step() == before + 1 && e.s.paused());
    auto* speed = e.app->main_window().doc->root().find("game-speed");
    JAGE_CHECK(speed && speed->on_change);
    if (!speed || !speed->on_change) return;
    speed->set_selected_index(1);
    speed->on_change(*speed);
    JAGE_CHECK(sim->scale_num() == 1 && sim->scale_den() == 2);
    JAGE_CHECK(click_game(e, "game-pause") && !e.s.paused() && e.frames(6) && sim->step() > before + 1);
}

JAGE_TEST(gameview, a_pick_in_each_half_of_a_split_screen_selects_that_cameras_entity) {
    if (!jage::test::require_native_backend("the offscreen Game View")) return;
    jage::test::TempDir dir("gameview-pick-split", false);
    std::string mesh, error;
    JAGE_CHECK(mesh_project(dir.path(), mesh, error));
    Editor e(dir.path());
    JAGE_CHECK(e.ok);
    if (!e.ok) return;
    const auto left = e.s.active()->doc->find_name("Panel")->id;
    const auto left_camera = e.s.active()->doc->find_name("Camera")->id;
    JAGE_CHECK(set_position(e.s, left, 0, -4));
    JAGE_CHECK(e.s.run("entity.duplicate", obj({{"id", j::Value(left.str())}})).ok);
    const auto right = e.s.primary();
    JAGE_CHECK(right.valid() && right != left && set_position(e.s, right, 100, -4));
    JAGE_CHECK(e.s.run("entity.duplicate", obj({{"id", j::Value(left_camera.str())}})).ok);
    const auto right_camera = e.s.primary();
    const auto set = [&](jage::scene::LocalId id, const char* type, const char* field, j::Value value) {
        return e.s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value(type)}, {"field", j::Value(field)}, {"value", std::move(value)}})).ok;
    };
    const auto rect = [](double x) { return j::Value(j::Array{j::Value(x), j::Value(0.0), j::Value(0.5), j::Value(1.0)}); };
    JAGE_CHECK(right_camera.valid() && right_camera != left_camera && e.s.run("component.add", obj({{"id", j::Value(right_camera.str())}, {"type", j::Value("Transform")}})).ok);
    JAGE_CHECK(set_position(e.s, right_camera, 100, 0));
    JAGE_CHECK(set(left_camera, "Camera", "viewport", rect(0)) && set(left_camera, "Camera", "priority", j::Value(0)));
    JAGE_CHECK(set(right_camera, "Camera", "viewport", rect(0.5)) && set(right_camera, "Camera", "priority", j::Value(1)));
    JAGE_CHECK(e.s.run("game.configure", obj({{"preset", j::Value("1280x720")}})).ok && e.frames(3));
    const auto pick = [&](int x) { return e.s.run("game.pick", obj({{"x", j::Value(x)}, {"y", j::Value(360)}})); };
    e.s.clear_selection();
    const auto in_left = pick(320);
    JAGE_CHECK(in_left.ok && e.s.primary() == left);
    const auto in_right = pick(960);
    JAGE_CHECK(in_right.ok && e.s.primary() == right);
    JAGE_CHECK(pick(320).ok && e.s.primary() == left);
}

// In editor play mode Session::tick draws target UI panels before GameView::present runs its graph: both with a camera (render_frame) and without (player-ui), the graph waits for the panels' submit and samples the same frame's pixels.
JAGE_TEST(gameview, play_mode_orders_target_ui_panels_before_the_game_views_graph_in_the_same_frame) {
    if (!jage::test::require_native_backend("the Game View")) return;
    auto run_case = [](const char* tag, bool with_camera) {
        Project pr(tag);
        std::string error;
        JAGE_CHECK(make_project(pr, with_camera, error, "<UI/>"));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        Editor e(pr.dir.path());
        JAGE_CHECK(e.ok);
        if (!e.ok) return;
        JAGE_CHECK(e.s.run("play.start").ok && e.s.playing() && e.frames(2));
        ed::GameView& v = e.view();
        JAGE_CHECK(v.host() != nullptr && v.host()->renderer() != nullptr);
        if (v.host() == nullptr || v.host()->renderer() == nullptr) return;
        const std::uint64_t rt = sc::api().render_texture_create("editor-play-panel-rt", 20, 64, 64);
        const std::uint64_t panel = sc::api().ui_document_create(64, 64);
        const std::uint64_t screen = sc::api().ui_document_create(256, 256);
        JAGE_CHECK(rt != 0 && panel != 0 && screen != 0);
        const char* pxml = "<UI/>";
        JAGE_CHECK(sc::api().ui_document_load(panel, pxml, static_cast<std::uint32_t>(std::strlen(pxml))) != 0);
        char sxml[256];
        std::snprintf(sxml, sizeof sxml, "<UI><Image src=\"jage-texture:%016llx\" style=\"width: 100%%; height: 100%%\"/></UI>", static_cast<unsigned long long>(rt));
        JAGE_CHECK(sc::api().ui_document_load(screen, sxml, static_cast<std::uint32_t>(std::strlen(sxml))) != 0);
        bool ordered = true, shown = true;
        std::uint64_t prev_submitted = 0;
        std::string seen;
        const float levels[4] = {0.2f, 0.4f, 0.6f, 0.8f};
        for (const float lv : levels) {
            JageUiPanel pd{};
            pd.target_texture = rt;
            pd.scale = 1.0f;
            pd.clear = 1;
            pd.clear_r = pd.clear_g = pd.clear_b = lv;
            pd.clear_a = 1.0f;
            sc::api().ui_document_set_panel(panel, &pd);
            v.host()->capture_next_frame();
            JAGE_CHECK(e.frames(1));
            const std::uint64_t submitted = sc::bindings::ui_targets_submitted();
            const std::uint64_t given = v.host()->renderer()->ordered_after(jage::rhi::QueueType::Graphics);
            const std::uint64_t encoded = v.host()->last_graph_waited(jage::rhi::QueueType::Graphics, jage::rhi::QueueType::Graphics);
            std::vector<std::uint8_t> rgba;
            std::uint32_t w = 0, h = 0;
            JAGE_CHECK(v.host()->captured(rgba, w, h) && w > 16 && h > 16);
            const std::uint8_t red = !rgba.empty() ? at(rgba, w, w / 2, h / 2)[0] : 0;
            const auto expected = static_cast<std::uint8_t>(std::lround(lv * 255.0f));
            const int diff = std::abs(static_cast<int>(red) - static_cast<int>(expected));
            char one[128];
            std::snprintf(one, sizeof one, "[panel %llu, given %llu, encoded %llu, red %u/%u] ",
                          static_cast<unsigned long long>(submitted), static_cast<unsigned long long>(given),
                          static_cast<unsigned long long>(encoded), red, expected);
            seen += one;
            ordered = ordered && submitted > prev_submitted && given >= submitted && encoded >= submitted;
            shown = shown && diff <= 3;
            prev_submitted = submitted;
        }
        const std::uint32_t cams = v.host()->renderer()->stats().cameras;
        std::printf("    %s (cameras=%u): %s\n", with_camera ? "with-camera" : "no-camera", cams, seen.c_str());
        JAGE_CHECK(with_camera ? cams >= 1u : cams == 0u);
        JAGE_CHECK(ordered);
        JAGE_CHECK(shown);
        sc::api().ui_document_destroy(screen);
        sc::api().ui_document_destroy(panel);
        sc::api().texture_destroy(rt);
        JAGE_CHECK(e.s.run("play.stop").ok && e.frames(1));
    };
    run_case("gameview-play-panel-cam", true);
    run_case("gameview-play-panel-nocam", false);
}

JAGE_TEST(gameview, a_sequence_scrub_draws_one_frame_and_idle_draws_none) {
    if (!jage::test::require_native_backend("the Game View")) return;
    Project pr("gameview-sequence");
    std::string error;
    JAGE_CHECK(make_project(pr, true, error));
    JAGE_CHECK(p::write_text(p::join(pr.dir.path(), "assets/cut.sequence.json"),
        R"({"format":"jage-sequence","version":1,"duration_ns":100,"frame_rate":24,"tracks":[],"bindings":[]})"));
    Editor e(pr.dir.path());
    JAGE_CHECK(e.ok && e.frames(12));
    if (!e.ok) return;
    auto& view = e.view();
    JAGE_CHECK(e.s.run("sequence.preview", j::Object{{"op", "open"}, {"path", "cut.sequence.json"}}).ok);
    for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(e.frames(1));
    const auto before = view.stats().renders;
    JAGE_CHECK(e.s.run("sequence.preview", j::Object{{"op", "seek"}, {"time_ns", 50}}).ok);
    JAGE_CHECK(view.stale() && e.frames(6) && !view.stale() && view.stats().renders == before + 1);
    JAGE_CHECK(e.s.run("sequence.preview", j::Object{{"op", "stop"}}).ok && view.stale());
}

// Bug: a camera stack at a lower render scale and a script's first blit or draw into a texture made their pipelines on a frame of play
JAGE_TEST(gameview, a_plays_start_makes_the_upscale_and_the_texture_copies_before_its_frames) {
    if (!jage::test::require_native_backend("the Game View")) return;
    namespace rn = jage::renderer;
    namespace rhi = jage::rhi;
    const std::unique_ptr<rhi::Device> device = jage::test::try_create_native_device("gameview-first-picture");
    JAGE_CHECK(device != nullptr);
    if (device == nullptr) return;
    if (!jage::jobs::started()) jage::jobs::start();
    {
        std::string error;
        rn::Renderer renderer(*device);
        JAGE_CHECK(renderer.init(error));
        jage::player::FirstPicture picture;
        picture.make(renderer, *device);
        jage::ecs::World world;
        rn::CameraTargetScene scene;
        JAGE_CHECK(rn::build_camera_target_scene(renderer, world, scene, error));
        int made = 0, upscaled = 0;
        const auto count = [&] {
            for (const rhi::NotedObject& o : rhi::take_noted_objects()) {
                if (!o.name.contains("fsUpscale") && !o.name.contains("fsCopy") && !o.name.contains("texture-draw") && !o.name.contains("texture_draw")) continue;
                ++made;
                std::printf("    on a frame: %s %s\n", o.kind.c_str(), o.name.c_str());
            }
        };
        rhi::note_objects(true);
        (void)rhi::take_noted_objects();
        for (const bool hdr : {true, false}) {
            for (const auto filter : {rn::RenderScaleFilter::Bicubic, rn::RenderScaleFilter::Bilinear}) {
                rn::RenderSettings settings = rn::test_scene_settings();
                settings.scene_hdr = hdr;
                settings.render_scale = 0.5f;
                settings.render_scale_filter = filter;
                rhi::TextureDesc td;
                td.width = settings.width;
                td.height = settings.height;
                td.format = renderer.scene_hdr_active(settings) ? rhi::Format::RGBA16Float : rhi::Format::RGBA8Srgb;
                td.usage = rhi::TextureUsage::RenderTarget | rhi::TextureUsage::CopySource;
                const rhi::TextureHandle target = device->create_texture(td);
                jage::rendergraph::Graph graph(*device);
                device->begin_frame();
                graph.begin();
                const jage::rendergraph::TextureId id = graph.import_texture(target, rhi::ResourceState::Common, "target");
                renderer.render(world, graph, id, settings);
                graph.export_resource(id, rhi::ResourceState::CopySource);
                JAGE_CHECK(graph.compile());
                graph.execute();
                device->end_frame();
                for (const jage::rendergraph::PassStats& ps : graph.frame_data().passes) upscaled += !ps.culled && ps.name == "frame-upscale" ? 1 : 0;
                count();
                device->wait_idle();
                graph.release();
                device->destroy(target);
            }
        }
        JAGE_CHECK(upscaled == 4 && made == 0);
        const std::uint64_t straight = renderer.create_texture("copies-straight", 4, 4, rn::TextureFormat::RGBAFloat, true, false);
        const std::uint64_t target = renderer.create_render_texture("copies-target", 4, 4), copy = renderer.create_render_texture("copies-copy", 4, 4);
        JAGE_CHECK(straight != 0 && target != 0 && copy != 0 && renderer.apply_texture(straight));
        const rn::TextureDrawOp ops[1] = {rn::TextureDrawOp::make_brush({2, 2}, {2, 2}, 1, 1, 1, 1, {1, 0, 0, 1}, 1, rn::TextureBlendMode::Alpha)};
        device->begin_frame();
        JAGE_CHECK(renderer.blit(straight, target) && renderer.blit(target, copy) && renderer.draw_texture(copy, ops));
        device->end_frame();
        count();
        rhi::note_objects(false);
        JAGE_CHECK(made == 0);
        device->wait_idle();
    }
    jage::jobs::stop();
}

// Bug: a project without HDR reaches the Scene view's half-float target through the bilinear program, and only the bicubic one was made ahead.
JAGE_TEST(gameview, a_scene_view_without_hdr_makes_no_program_on_a_frame) {
    if (!jage::test::require_native_backend("editor world rendering")) return;
    const jage::test::TempDir tmp("editor-view-no-hdr", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(tmp.path(), "NoHdr", error));
    {
        jage::scene::Project project;
        JAGE_CHECK(project.open(tmp.path(), error));
        project.settings().set("renderer", obj({{"scene_hdr", j::Value(false)}}));
        JAGE_CHECK(project.save(error));
    }
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    {
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        JAGE_CHECK(app.init(error));
        s.open_world_in_background = true;
        JAGE_CHECK(s.open_project(tmp.path(), error) && s.open_scene("main", error) != nullptr);
        ed::SceneView& v = ed::scene_view(s);
        v.set_size(320, 180);
        std::array<int, 2> made{};  // upscale programs made on a frame, and beside the frames
        jage::rhi::note_objects(true);
        (void)jage::rhi::take_noted_objects();
        const jage::test::HangDeadline deadline(240);
        for (int drawn = 0; drawn < 5 && deadline.open();) {
            JAGE_CHECK(app.frame(1.0f / 60.0f));
            std::string why;
            if (v.shaders_ready()) { JAGE_CHECK(v.render_now(why, false)); ++drawn; }  // headless no window draws, so nobody else takes the renderer
            for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects())
                if (o.name.contains("fsUpscale")) ++made[o.thread == p::current_thread_id() ? 0 : 1];
            p::sleep_ns(2'000'000);
        }
        jage::rhi::note_objects(false);
        std::printf("    upscale programs: %d made on a frame, %d beside them\n", made[0], made[1]);
        JAGE_CHECK(v.renderer() != nullptr && !v.renderer()->stats().scene_hdr && v.renderer()->device().lost_reason().empty());
        JAGE_CHECK(made[0] == 0 && made[1] > 0);
    }
    p::set_batch_mode(batch);
}
