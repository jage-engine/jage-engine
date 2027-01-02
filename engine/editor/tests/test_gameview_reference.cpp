#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/csg/brush.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/test/project.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }

// The frames each leg draws before its capture: the player's fixed steps, the editor's renders.
constexpr int kFrames = 8;
// Frames after which an accumulating effect holds its settled image: 32 for the scene to arrive, 16 for the still run.
constexpr int kSettledFrames = 48;

struct Shot {
    std::vector<std::uint8_t> rgba;
    std::uint32_t width = 0, height = 0;
};

bool read_png(const std::string& file, Shot& out) {
    std::vector<std::uint8_t> bytes;
    jage::assets::Image img;
    std::string error;
    if (!p::read_file(file, bytes) || !jage::assets::decode_png(bytes, img, error)) { std::printf("    %s does not read: %s\n", file.c_str(), error.c_str()); return false; }
    out.rgba = std::move(img.pixels);
    out.width = img.width;
    out.height = img.height;
    return true;
}

// The size of one pass: the editor's game.render size or preset and the player's options for the same target.
struct Pass {
    const char* name;
    std::uint32_t width, height;
    j::Value preset;                       // a user preset of the Game View, null for game.render's width and height
    std::vector<std::string> player_size;  // the player's options
    int frames = kFrames;
};

// game.render in Edit Mode, then in Play Mode, in one offscreen editor with the Game tab in front.
bool editor_shots(const std::string& root, const Pass& pass, Shot& edit, Shot& play, jage::rhi::Backend& backend) {
    ed::Session s;
    s.autosave_enabled = false;
    auto app = std::make_unique<ed::EditorApp>(s, true);
    std::string error;
    bool ok = app->init(error) && app->open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr);
    if (ok) { app->set_size(1280, 800); ok = s.run("window.show", obj({{"panel", j::Value("game")}})).ok && app->frame(0.016f); }
    if (!ok) { std::printf("    the editor did not start: %s\n", error.c_str()); app.reset(); s.shutdown(); return false; }
    backend = app->device()->capabilities().backend;
    j::Value render = obj({{"frames", j::Value(pass.frames)}});
    if (pass.preset.type() == j::Type::Object) {
        const ed::CommandResult added = s.run("game.preset.add", pass.preset);
        if (!added.ok) std::printf("    game.preset.add: %s\n", added.error.c_str());
        ok = added.ok;
        render.set("preset", *pass.preset.find("name"));
    } else {
        render.set("width", j::Value(static_cast<std::int64_t>(pass.width)));
        render.set("height", j::Value(static_cast<std::int64_t>(pass.height)));
    }
    const auto shot = [&](const char* leg, Shot& out) {
        j::Value params = render;
        const std::string file = p::join(root, std::string(pass.name) + "-" + leg + ".png");
        params.set("out", j::Value(file));
        const ed::CommandResult r = s.run("game.render", params);
        if (!r.ok) { std::printf("    game.render in %s: %s\n", leg, r.error.c_str()); return false; }
        const j::Value* docs = r.value.find("documents");
        std::printf("    %s %s: mode %s, documents %lld\n", pass.name, leg, r.value.find("mode")->as_string().c_str(), docs != nullptr ? static_cast<long long>(docs->as_int()) : -1LL);
        return read_png(file, out);
    };
    ok = ok && shot("edit", edit);
    ok = ok && s.run("play.start", obj({{"compile", j::Value(false)}})).ok && s.playing();
    for (int i = 0; ok && i < kFrames; ++i) ok = app->frame(1.0f / 60.0f);
    ok = ok && shot("play", play);
    if (s.playing()) (void)s.run("play.stop");
    app.reset();
    s.shutdown();
    return ok;
}

// The player of `jage play`, offscreen at one pixel per point, on a fixed clock: its last frame.
bool player_shot(const std::string& root, const Pass& pass, Shot& out) {
    const std::string file = p::join(root, std::string(pass.name) + "-player.png");
    const std::string frames = std::to_string(pass.frames);
    std::vector<std::string_view> args = {"play", root, "--offscreen", "--no-splash", "--batch-mode", "--low-dpi", "--fixed-hz", "60", "--frames", frames, "--screenshot", file};
    for (const std::string& a : pass.player_size) args.push_back(a);
    p::ProcessResult r;
    if (!jage::test::run_process(JAGE_CLI_BINARY, args, r)) return false;
    return read_png(file, out);
}

bool same(const Shot& a, const Shot& b, const char* what) {
    if (a.width == b.width && a.height == b.height && a.rgba == b.rgba) return true;
    std::printf("    %s: %ux%u against %ux%u; %s\n", what, a.width, a.height, b.width, b.height, a.width == b.width ? jage::rhi::describe_difference(a.rgba, b.rgba, a.width).c_str() : "other sizes");
    return false;
}

void run_pass(const Pass& pass) {
    const jage::test::TempDir dir("gameview-reference", false);
    const std::string root = p::join(dir.path(), "project");
    std::string error;
    JAGE_CHECK(jage::test::copy_project(JAGE_GAMEVIEW_FIXTURE, root, error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Shot edit, play, player;
    jage::rhi::Backend backend = jage::rhi::Backend::Null;
    JAGE_CHECK(editor_shots(root, pass, edit, play, backend));
    JAGE_CHECK(player_shot(root, pass, player));
    if (edit.rgba.empty() || play.rgba.empty() || player.rgba.empty()) return;
    JAGE_CHECK(edit.width == pass.width && edit.height == pass.height);
    // the card's badge is an Image whose picture is its sheet's background-image: drawn orange, not as the error texture
    const std::uint8_t* badge = player.rgba.data() + (static_cast<std::size_t>(52) * player.width + 62) * 4u;
    std::printf("    badge %u %u %u\n", badge[0], badge[1], badge[2]);
    JAGE_CHECK(badge[0] > 200 && badge[1] > 100 && badge[1] < 180 && badge[2] < 80);
    const bool a = same(edit, play, "Edit Mode against Play Mode"), b = same(edit, player, "Edit Mode against the player"), c = same(play, player, "Play Mode against the player");
    JAGE_CHECK(a && b && c);
    if (!(a && b && c)) {
        // the three frames beside the test executable, never in the source tree
        for (const char* leg : {"edit", "play", "player"}) {
            const std::string name = std::string(pass.name) + "-" + leg + ".png", to = p::join(p::executable_directory(), name);
            std::vector<std::uint8_t> bytes;
            if (p::read_file(p::join(root, name), bytes) && p::write_file(to, bytes)) std::printf("    kept %s\n", to.c_str());
        }
    }
    const std::string ref_file = std::string(JAGE_EDITOR_REFS) + "/" + pass.name + std::string(jage::rhi::reference_suffix(backend)) + ".rgba";
    std::vector<std::uint8_t> ref;
    const bool owns = jage::renderer::owns_reference(backend);
    if (jage::test::load_reference(ref_file, player.rgba, ref, owns)) {
        // the three frames match byte for byte; the file is one GPU family's, so another one's holds within the editor's tolerance
        const std::size_t diff = jage::rhi::compare_reference(player.rgba, ref, 3);
        if (diff != 0) { std::printf("    %zu bytes differ from %s\n", diff, ref_file.c_str()); jage::test::keep_actual(ref_file, player.rgba); }
        JAGE_CHECK(diff == 0);
    }
}
// An offscreen editor whose Game tab is never shown (a headless editor, an agent attached to it): game.render at 640 x 360, after
// play.start and eight frames when asked, so in play the Game View's host is made by the render.
bool hidden_tab_render(const std::string& root, bool play, const char* name, Shot& out, std::string& error) {
    ed::Session s;
    s.autosave_enabled = false;
    auto app = std::make_unique<ed::EditorApp>(s, true);
    bool ok = app->init(error) && app->open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr);
    if (ok) { app->set_size(1280, 800); ok = s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && s.run("game.configure", obj({{"show_on_play", j::Value(false)}})).ok && app->frame(0.016f); }
    if (ok && play) ok = s.run("play.start", obj({{"compile", j::Value(false)}})).ok && s.playing();
    for (int i = 0; ok && play && i < kFrames; ++i) ok = app->frame(1.0f / 60.0f);
    ok = ok && ed::game_view(s).host() == nullptr;  // no host before the render
    const std::string file = p::join(root, name);
    ed::CommandResult r;
    if (ok) r = s.run("game.render", obj({{"width", j::Value(640)}, {"height", j::Value(360)}, {"frames", j::Value(kFrames)}, {"out", j::Value(file)}}));
    if (ok && !r.ok) error = r.error;
    ok = ok && r.ok && read_png(file, out);
    if (s.playing()) (void)s.run("play.stop");
    app.reset();
    s.shutdown();
    return ok;
}

// Without a native backend the commands answer and say why nothing was drawn.
void null_device_commands() {
    const jage::test::TempDir dir("gameview-reference-null", false);
    const std::string root = p::join(dir.path(), "project");
    std::string error;
    JAGE_CHECK(jage::test::copy_project(JAGE_GAMEVIEW_FIXTURE, root, error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    const ed::CommandResult status = s.run("game.status");
    const ed::CommandResult render = s.run("game.render", obj({{"width", j::Value(640)}, {"height", j::Value(360)}}));
    std::printf("    Null device: game.status %d, game.render refused: %s\n", status.ok, render.error.c_str());
    JAGE_CHECK(status.ok && status.value.find("mode") != nullptr && !render.ok && render.error.find("native graphics backend") != std::string::npos);
    s.shutdown();
}
}  // namespace

// The same document in the Game View in Edit Mode, in Play Mode and in the player: the three frames are equal byte for byte.
JAGE_TEST(gameview_reference, edit_mode_play_mode_and_the_player_draw_the_same_pixels) {
    if (!jage::test::require_native_backend("the Game View")) { null_device_commands(); return; }
    run_pass({"gameview", 640, 360, j::Value(), {"--size", "640x360"}});
}

JAGE_TEST(gameview_reference, a_sign_created_at_the_focus_shows_before_play_and_in_the_player) {
    if (!jage::test::require_native_backend("a sign in the Scene view")) return;
    const jage::test::TempDir dir("world-sign", false);
    const std::string root = p::join(dir.path(), "project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "town", error));
    std::string id;
    {
        ed::Session s;
        s.autosave_enabled = false;
        auto app = std::make_unique<ed::EditorApp>(s, true);
        bool ok = app->init(error) && app->open_project(root, error) && (s.active() || s.open_scene("main", error));
        if (ok) { app->set_size(1280, 800); ok = s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && app->frame(0.016f); }
        s.camera.focus = 2.0f;
        s.camera.pitch = 0;
        ok = ok && s.run("object.create", obj({{"kind", j::Value("camera")}})).ok;
        ok = ok && s.run("object.create", obj({{"kind", j::Value("text")}})).ok;
        id = s.primary().str();
        ok = ok && s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("WorldText")}, {"field", j::Value("text")}, {"value", j::Value("River Walk")}})).ok;
        ok = ok && s.run("scene.save").ok && app->frame(0.016f) && ed::scene_view(s).render_now(error);
        if (!ok) std::printf("    could not make the sign: %s\n", error.c_str());
        JAGE_CHECK(ok && !s.playing() && ed::scene_view(s).renderer() && ed::scene_view(s).renderer()->procedural_draws() == 1);
        app.reset();
        s.shutdown();
        if (!ok) return;
    }
    const Pass pass{"sign", 640, 360, j::Value(), {"--size", "640x360"}};
    Shot edit, play, player;
    jage::rhi::Backend backend = jage::rhi::Backend::Null;
    JAGE_CHECK(editor_shots(root, pass, edit, play, backend) && player_shot(root, pass, player));
    if (edit.rgba.empty() || play.rgba.empty() || player.rgba.empty()) return;
    JAGE_CHECK(same(edit, play, "a sign before and during Play") && same(edit, player, "a sign in Edit and jage play"));
    std::string target;
    if (p::get_env("JAGE_WORLD_TEXT_BUILD", target) && !target.empty()) {
        const std::string out = p::join(dir.path(), "built"), file = p::join(dir.path(), "built.png");
        const std::string_view build[] = {"build", root, "--platform", target, "--out", out, "--development", "--json"};
        p::ProcessResult result;
        j::Value report;
        j::ParseError perr;
        const bool ok = jage::test::run_process(JAGE_CLI_BINARY, build, result) && j::parse(result.stdout_text, report, perr);
        if (!ok || !report.find("executable")) { JAGE_CHECK(false); return; }
        const std::string frames = std::to_string(pass.frames);
        const std::string_view args[] = {"--offscreen", "--no-splash", "--batch-mode", "--low-dpi", "--fixed-hz", "60", "--frames", frames, "--size", "640x360", "--screenshot", file};
        Shot built;
        JAGE_CHECK(jage::test::run_process(report.find("executable")->as_string(), args, result) && read_png(file, built) && same(player, built, "a sign in jage play and the built player"));
    }
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error));
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("WorldText")}, {"field", j::Value("enabled")}, {"value", j::Value(false)}})).ok);
        JAGE_CHECK(s.run("scene.save").ok);
        s.shutdown();
    }
    Shot without;
    JAGE_CHECK(player_shot(root, pass, without) && without.rgba.size() == player.rgba.size() && without.rgba != player.rgba);
}


JAGE_TEST(gameview_reference, a_monitor_in_edit_mode_and_the_command_line_share_the_authored_button) {
    if (!jage::test::require_native_backend("a world panel in the Scene view")) return;
    const jage::test::TempDir dir("monitor", false);
    const std::string root = p::join(dir.path(), "project"), output = p::join(dir.path(), "screen.png");
    std::string error, id;
    JAGE_CHECK(jage::scene::Project::create(root, "town", error));
    JAGE_CHECK(p::create_directories(p::join(root, "assets")));
    JAGE_CHECK(p::write_text(p::join(root, "assets/monitor.xml"), R"(<UI><Button name="feed" text="Live" style="width: 100%; height: 100%; background-color: #1ea873"/></UI>)"));
    {
        ed::Session s;
        s.autosave_enabled = false;
        auto app = std::make_unique<ed::EditorApp>(s, true);
        bool ok = app->init(error) && app->open_project(root, error) && (s.active() || s.open_scene("main", error));
        if (ok) { app->set_size(1280, 800); ok = s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && app->frame(0.016f); }
        ok = ok && s.run("asset.scan").ok;
        const auto asset = ok ? s.assets()->find_path("monitor.xml") : nullptr;
        s.camera.focus = 2.0f;
        s.camera.pitch = 0;
        ok = ok && asset && s.run("object.create", obj({{"kind", j::Value("camera")}, {"name", j::Value("Station")}})).ok;
        ok = ok && s.run("object.create", obj({{"kind", j::Value("panel")}})).ok;
        id = s.primary().str();
        ok = ok && s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("WorldPanel")}, {"field", j::Value("markup")}, {"value", j::Value(asset->id.str())}})).ok;
        auto& view = ed::scene_view(s);
        ok = ok && s.run("scene.save").ok && app->frame(0.016f) && view.render_now(error);
        JAGE_CHECK(ok && !s.playing() && view.renderer() && view.renderer()->procedural_draws() > 0);
        if (ok) {
            const auto pick = s.run("ui.world.pick", obj({{"x", j::Value(static_cast<double>(view.width()) / 2)}, {"y", j::Value(static_cast<double>(view.height()) / 2)}}));
            std::printf("    Scene view %s\n", pick.ok ? j::write_line(pick.value).c_str() : pick.error.c_str());
            JAGE_CHECK(pick.ok && pick.value.find("id") && pick.value.find("id")->as_string() == id && pick.value.find("element")->as_string() == "feed");
        } else std::printf("    Monitor setup failed: %s\n", error.c_str());
        app.reset();
        s.shutdown();
        if (!ok) return;
    }
    const std::string_view args[] = {"ui", "world", "pick", root, "main", "--camera", "Station", "--size", "640x360", "--at", "320,180", "--json"};
    p::ProcessResult result;
    const bool picked = jage::test::run_process(JAGE_CLI_BINARY, args, result);
    std::printf("    Command line %s\n", result.stdout_text.c_str());
    JAGE_CHECK(picked && result.stdout_text.contains(id) && result.stdout_text.contains("\"element\":\"feed\""));
    const std::string_view render[] = {"ui", "world", "render", root, "main", "--camera", "Station", "--size", "640x360", "--out", output};
    Shot shot;
    const bool drawn = jage::test::run_process(JAGE_CLI_BINARY, render, result);
    std::printf("    Monitor %s\n", result.stdout_text.c_str());
    JAGE_CHECK(drawn && read_png(output, shot) && shot.width == 640 && shot.height == 360);
    if (shot.rgba.size() == 640 * 360 * 4) {
        const auto at = (180 * 640 + 300) * 4;
        JAGE_CHECK(shot.rgba[at + 1] > shot.rgba[at]);
    }
}

JAGE_TEST(gameview_reference, a_name_plate_shows_in_the_scene_view_game_view_and_player_without_play_code) {
    if (!jage::test::require_native_backend("a world label in the Scene view")) return;
    const jage::test::TempDir dir("world-plate", false);
    const std::string root = p::join(dir.path(), "project");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(root, "town", error));
    {
        ed::Session s;
        s.autosave_enabled = false;
        auto app = std::make_unique<ed::EditorApp>(s, true);
        bool ok = app->init(error) && app->open_project(root, error) && (s.active() || s.open_scene("main", error));
        if (ok) { app->set_size(1280, 800); ok = s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && app->frame(0.016f); }
        s.camera.focus = 3.0f;
        s.camera.pitch = 0;
        ok = ok && s.run("object.create", obj({{"kind", j::Value("camera")}, {"name", j::Value("Station")}})).ok;
        ok = ok && s.run("object.create", obj({{"kind", j::Value("label")}})).ok;
        const auto id = s.primary().str();
        auto& view = ed::scene_view(s);
        const auto draw = [&](bool enabled, std::vector<std::uint8_t>& image) {
            return s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("WorldLabel")}, {"field", j::Value("enabled")}, {"value", j::Value(enabled)}})).ok &&
                   s.run("scene.save").ok && app->frame(0.016f) && view.picture(&image, false, true, error);
        };
        std::vector<std::uint8_t> bare, labelled;
        ok = ok && draw(false, bare) && draw(true, labelled);
        if (!ok) std::printf("    could not make the name plate: %s\n", error.c_str());
        JAGE_CHECK(ok && !s.playing() && !bare.empty() && bare != labelled);
        app.reset();
        s.shutdown();
        if (!ok) return;
    }
    const std::string_view args[] = {"ui", "world", "labels", root, "main", "--camera", "Station", "--size", "640x360", "--frames", "2", "--json"};
    p::ProcessResult result;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, result) && result.stdout_text.find("\"shown\":true") != std::string::npos);
    const auto image = p::join(dir.path(), "plate.png");
    const std::string_view render[] = {"ui", "world", "render", root, "main", "--camera", "Station", "--size", "640x360", "--out", image};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, render, result) && result.stdout_text.contains("\"shown\":1"));
    const Pass pass{"plate", 640, 360, j::Value(), {"--size", "640x360"}};
    Shot edit, play, player;
    jage::rhi::Backend backend = jage::rhi::Backend::Null;
    JAGE_CHECK(editor_shots(root, pass, edit, play, backend) && player_shot(root, pass, player));
    if (edit.rgba.empty() || play.rgba.empty() || player.rgba.empty()) return;
    JAGE_CHECK(same(edit, play, "a plate before and during Play") && same(edit, player, "a plate in Edit and jage play"));
    const std::size_t center = (static_cast<std::size_t>(player.height / 2 - 12) * player.width + player.width / 2) * 4;
    JAGE_CHECK(player.rgba[center] != player.rgba[0] || player.rgba[center + 1] != player.rgba[1]);
}

// A portrait target at two pixels per point: the screen-scaled HUD and the constant-pixel card scale as the player scales them.
JAGE_TEST(gameview_reference, a_portrait_target_at_two_pixels_per_point_scales_as_the_player_does) {
    if (!jage::test::require_native_backend("the Game View")) { null_device_commands(); return; }
    const j::Value preset = obj({{"name", j::Value("Portrait 2x")}, {"kind", j::Value("resolution")}, {"width", j::Value(360)}, {"height", j::Value(640)}, {"dpi_scale", j::Value(2.0)}, {"orientation", j::Value("portrait")}});
    run_pass({"gameview-portrait", 360, 640, preset, {"--size", "180x320", "--dpi-scale", "2"}});
}

// A Game View host made in Play Mode by game.render (the Game tab never shown) lays its documents out at the render's size.
JAGE_TEST(gameview_reference, a_host_made_in_play_mode_lays_the_documents_out_at_the_render_size) {
    if (!jage::test::require_native_backend("the Game View")) { null_device_commands(); return; }
    const jage::test::TempDir dir("gameview-reference-play-host", false);
    const std::string root = p::join(dir.path(), "project");
    std::string error;
    JAGE_CHECK(jage::test::copy_project(JAGE_GAMEVIEW_FIXTURE, root, error));
    Shot edit, play;
    JAGE_CHECK(hidden_tab_render(root, false, "edit.png", edit, error));
    JAGE_CHECK(hidden_tab_render(root, true, "play.png", play, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    if (edit.rgba.empty() || play.rgba.empty()) return;
    const bool equal = same(edit, play, "Edit Mode against a host made in Play Mode");
    JAGE_CHECK(equal);
    for (const char* name : {"edit.png", "play.png"}) {
        std::vector<std::uint8_t> bytes;
        const std::string to = p::join(p::executable_directory(), std::string("gameview-play-host-") + name);
        if (!equal && p::read_file(p::join(root, name), bytes) && p::write_file(to, bytes)) std::printf("    kept %s\n", to.c_str());
    }
}

// Bug: a picture asked for after the play had another caller than the Game View's host read a host that had just gone.
JAGE_TEST(gameview_reference, a_client_takes_a_picture_before_in_and_after_its_play) {
    if (!jage::test::require_native_backend("the Game View")) { null_device_commands(); return; }
    const jage::test::TempDir dir("gameview-reference-client", false);
    const std::string root = p::join(dir.path(), "project");
    std::string error;
    JAGE_CHECK(jage::test::copy_project(JAGE_GAMEVIEW_FIXTURE, root, error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    {
        ed::McpServer server(s);
        const auto served = [&](const char* tool, j::Value args) {
            const std::string line = server.handle(j::write(obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1)}, {"method", j::Value("tools/call")}, {"params", obj({{"name", j::Value(tool)}, {"arguments", std::move(args)}})}})));
            j::Value answer;
            j::ParseError perr;
            const j::Value* result = j::parse(line, answer, perr) ? answer.find("result") : nullptr;
            const bool ok = result != nullptr && result->find("isError") != nullptr && !result->find("isError")->as_bool();
            if (!ok) std::printf("    %s: %s\n", tool, line.c_str());
            return ok;
        };
        const auto pictured = [&](const char* name) {
            Shot shot;
            const std::string file = p::join(root, name);
            return served("game.render", obj({{"width", j::Value(320)}, {"height", j::Value(180)}, {"out", j::Value(file)}})) && read_png(file, shot) && shot.width == 320;
        };
        JAGE_CHECK(pictured("before.png") && served("play.start", obj({{"compile", j::Value(false)}})) && s.playing());
        JAGE_CHECK(pictured("in.png") && served("play.stop", obj({})) && pictured("after.png"));
    }
    s.shutdown();
}

// Contact shadows that accumulate over frames (the renderer's default): the three settled frames are equal byte for byte.
JAGE_TEST(gameview_reference, with_accumulating_contact_shadows_the_settled_frames_are_the_same_pixels) {
    if (!jage::test::require_native_backend("the Game View")) { null_device_commands(); return; }
    const jage::test::TempDir dir("gameview-reference-temporal", false);
    const std::string root = p::join(dir.path(), "project");
    std::string error, text;
    JAGE_CHECK(jage::test::copy_project(JAGE_GAMEVIEW_FIXTURE, root, error));
    const std::string project = p::join(root, "project.json");
    const std::string off = "\"contact_shadows_temporal\": false";
    JAGE_CHECK(p::read_text(project, text) && text.find(off) != std::string::npos);
    text.replace(text.find(off), off.size(), "\"contact_shadows_temporal\": true");
    JAGE_CHECK(p::write_text(project, text));
    // the scene clipmap's levels build over some 700 frames, so with them the picture after 48 depends on the count of frames before it
    const std::string scene = p::join(root, "scenes/main/scene.json"), gi = "\"dynamic_gi\": true";
    JAGE_CHECK(p::read_text(scene, text) && text.find(gi) != std::string::npos);
    text.replace(text.find(gi), gi.size(), "\"dynamic_gi\": false");
    JAGE_CHECK(p::write_text(scene, text));
    const Pass pass{"gameview-temporal", 640, 360, j::Value(), {"--size", "640x360"}, kSettledFrames};
    Shot edit, play, player;
    jage::rhi::Backend backend = jage::rhi::Backend::Null;
    JAGE_CHECK(editor_shots(root, pass, edit, play, backend) && player_shot(root, pass, player));
    if (edit.rgba.empty() || play.rgba.empty() || player.rgba.empty()) return;
    JAGE_CHECK(same(edit, player, "Edit Mode against the player"));
    JAGE_CHECK(same(play, player, "Play Mode against the player"));
}

// A greybox combine that finishes on the last play frame before game.render (no further step) still draws at its world transform.
JAGE_TEST(gameview_reference, a_greybox_ready_on_the_last_play_frame_draws_at_its_world_position) {
    if (!jage::test::require_native_backend("the Game View")) { null_device_commands(); return; }
    const jage::test::TempDir dir("gameview-reference-late-csg", false);
    const std::string root = p::join(dir.path(), "project");
    std::string error;
    JAGE_CHECK(jage::test::copy_project(JAGE_GAMEVIEW_FIXTURE, root, error));
    ed::Session s;
    s.autosave_enabled = false;
    auto app = std::make_unique<ed::EditorApp>(s, true);
    bool ok = app->init(error) && app->open_project(root, error) && (s.active() != nullptr || s.open_scene("main", error) != nullptr);
    if (ok) { app->set_size(1280, 800); ok = s.run("window.show", obj({{"panel", j::Value("game")}})).ok && app->frame(0.016f); }
    const auto shot = [&](const char* name, Shot& out) {
        const std::string file = p::join(root, name);
        const ed::CommandResult r = s.run("game.render", obj({{"width", j::Value(640)}, {"height", j::Value(360)}, {"frames", j::Value(kFrames)}, {"out", j::Value(file)}}));
        if (!r.ok) std::printf("    game.render %s: %s\n", name, r.error.c_str());
        return r.ok && read_png(file, out);
    };
    Shot edit, play;
    ok = ok && shot("edit.png", edit);
    ok = ok && s.run("play.start", obj({{"compile", j::Value(false)}})).ok && s.playing();
    // one tick composes the play world and starts the greybox jobs, with no present yet; finishing them now mimics completion on the last play frame
    if (ok) { s.tick(1.0f / 60.0f); (void)jage::csg::update_combines(*s.world(), true); }
    ok = ok && shot("play.png", play);
    if (s.playing()) (void)s.run("play.stop");
    app.reset();
    s.shutdown();
    JAGE_CHECK(ok);
    if (!edit.rgba.empty() && !play.rgba.empty()) JAGE_CHECK(same(edit, play, "Edit Mode against a greybox ready on the last play frame"));
}

JAGE_TEST(sequence_render, a_preview_opens_with_the_scene_documents_and_lays_them_out_as_it_moves) {
    if (!jage::test::require_native_backend("a sequence's screen documents")) return;
    const jage::test::TempDir dir("jage-sequence-title", false);
    const std::string root = p::join(dir.path(), "project");
    std::string error;
    JAGE_CHECK(jage::test::copy_project(JAGE_GAMEVIEW_FIXTURE, root, error));
    JAGE_CHECK(p::write_text(p::join(root, "assets/fade.sequence.json"), R"({
        "format":"jage-sequence","version":1,"duration_ns":1000000000,"frame_rate":30,"bindings":[{"name":"hud","kind":"runtime"}],
        "tracks":[{"id":1,"type":"ui","target":"hud","element":"title","property":"opacity","keys":[{"t":0,"v":1},{"t":1000000000,"v":0}]}]})"));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    namespace panels = jage::scripting::bindings;
    const auto title = [&] {
        const auto* world = ed::game_view(s).current_world();
        for (const auto& d : panels::ui_documents()) {
            if (world == nullptr || d.world != world->id()) continue;
            auto* document = panels::ui_document(d.document);
            if (const auto* e = document != nullptr ? document->find("title") : nullptr) return e->style().opacity;
        }
        return -1.0f;
    };
    const auto at = [](std::string_view op, std::int64_t ns) {
        return obj({{"op",j::Value(op)},{"path","fade.sequence.json"},{"time_ns",j::Value(ns)},{"bindings",obj({{"hud","aaaaai"}})}});
    };
    const auto shows = [&](const char* what, float expected) {
        const float is = title();
        std::printf("    %s: opacity %.2f, %.2f expected\n", what, static_cast<double>(is), static_cast<double>(expected));
        JAGE_CHECK(std::abs(is - expected) < 0.01f);
    };
    // a second open stands on a new mirror world, whose documents no frame has made yet
    for (const char* what : {"Edit Mode", "Edit Mode opened again"}) {
        const auto opened = s.run("sequence.preview", at("open", 500000000));
        jage::test::check(opened.ok, opened.error);
        JAGE_CHECK(ed::game_view(s).render_now(error));
        shows(what, 0.5f);
    }
    JAGE_CHECK(s.run("sequence.preview", obj({{"op","stop"}})).ok);
    JAGE_CHECK(s.run("play.start", obj({{"compile",j::Value(false)}})).ok && s.playing());
    s.tick(1.0f / 60.0f);
    JAGE_CHECK(ed::game_view(s).render_now(error));
    JAGE_CHECK(s.run("sequence.preview", at("open", 0)).ok);
    JAGE_CHECK(s.run("sequence.preview", at("seek", 250000000)).ok);
    shows("Play Mode right after a seek", 0.75f);
    JAGE_CHECK(s.run("sequence.preview", obj({{"op","stop"}})).ok);
    if (s.playing()) (void)s.run("play.stop");
    s.shutdown();
}

JAGE_TEST(sequence_render, fixed_times_draw_the_same_cue_in_the_game_view_cli_and_mcp) {
    const jage::test::TempDir dir("jage-sequence-render", false);
    const std::string root = p::join(dir.path(), "project");
    std::string error;
    JAGE_CHECK(jage::test::copy_project(JAGE_GAMEVIEW_FIXTURE, root, error));
    JAGE_CHECK(p::write_text(p::join(root, "assets/ui/hud.xml"),
        R"(<UI><Label name="subtitle" class="title"/><Label name="subtitle-speaker"/></UI>)"));
    JAGE_CHECK(p::write_text(p::join(root, "assets/name.sequence.json"), R"({
        "format":"jage-sequence","version":1,"duration_ns":2000000000,"frame_rate":30,"bindings":[],
        "tracks":[{"id":1,"type":"subtitle","cues":[{"start_ns":1000000000,"end_ns":2000000000,"term":"ARRIVAL"}]}]})"));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr);
    const auto request = obj({{"path","name.sequence.json"},{"at",j::Array{0,1,1.5}},{"width",320},{"height",180},{"out","stills"}});
    const auto before = s.active()->doc->content_hash();
    for (const auto& [key, value] : j::Object{{"path","../escape.sequence.json"},{"director","broken"},{"width",0},
             {"at",j::Array{-1}},{"at",j::Array{3}},{"at",j::Array{}},{"at",j::Array{"1"}},{"at",j::Array{0.25,4}}}) {
        auto wrong = request;
        wrong.set(key, value);
        JAGE_CHECK(!s.run("sequence.render", wrong).ok);
    }
    JAGE_CHECK(!p::exists(p::join(root, "stills/0.png")));
    JAGE_CHECK(s.run("sequence.preview", obj({{"op","open"},{"path","name.sequence.json"},{"time_ns",1250000000}})).ok);
    const auto capture = s.run("sequence.render", request);
    const auto preview = s.run("sequence.status");
    JAGE_CHECK(preview.ok && preview.value.find("time_ns") && preview.value.find("time_ns")->as_int() == 1250000000);
    JAGE_CHECK(s.run("sequence.preview", obj({{"op","stop"}})).ok);
    if (!jage::test::require_native_backend("sequence stills")) {
        JAGE_CHECK(!capture.ok && capture.error.find("native graphics backend") != std::string::npos);
        s.shutdown();
        return;
    }
    jage::test::check(capture.ok, capture.error);
    if (!capture.ok) { s.shutdown(); return; }
    Shot first, cue;
    JAGE_CHECK(read_png(p::join(root, "stills/0.png"), first) && read_png(p::join(root, "stills/1.png"), cue));
    JAGE_CHECK(first.width == 320 && first.height == 180 && first.rgba != cue.rgba);
    auto params = request;
    params.set("out","mcp");
    ed::McpServer mcp(s);
    const j::Value rpc(j::Object{{"jsonrpc","2.0"},{"id",1},{"method","tools/call"},
        {"params",j::Object{{"name","sequence.render"},{"arguments",params}}}});
    const auto reply = mcp.handle(j::write(rpc));
    jage::test::check(reply.find(R"("isError":false)") != std::string::npos, reply);
    JAGE_CHECK(s.active()->doc->content_hash() == before && !s.active()->dirty);
    s.shutdown();
    p::ProcessResult result;
    const std::vector<std::string_view> args{"sequence","render",root,"--scene","main","--sequence","name.sequence.json",
        "--size","320x180","--at","0,1,1.5","--profile","desktop","--out","cli"};
    if (!jage::test::run_process(JAGE_CLI_BINARY, args, result)) { JAGE_CHECK(false); return; }
    for (const auto* name : {"0.png", "1.png", "2.png"}) {
        Shot view, tool, cli;
        JAGE_CHECK(read_png(p::join(root, std::string("stills/") + name), view));
        JAGE_CHECK(read_png(p::join(root, std::string("mcp/") + name), tool));
        JAGE_CHECK(read_png(p::join(root, std::string("cli/") + name), cli));
        JAGE_CHECK(same(view, tool, "Sequence MCP") && same(view, cli, "Sequence CLI"));
    }
}

JAGE_TEST(sequence_window, a_hidden_game_view_binds_the_preview_without_drawing_or_waiting) {
    if (!jage::test::require_native_backend("the sequence preview")) return;
    JAGE_CHECK(!p::batch_mode());
    const jage::test::TempDir dir("sequence-hidden", false);
    const auto root = p::join(dir.path(), "project");
    const jage::jobs::ScopedStart pool;
    ed::Session session;
    session.autosave_enabled = false;
    std::string error;
    auto app = std::make_unique<ed::EditorApp>(session, true);
    if (!jage::test::copy_project(JAGE_SEQUENCE_FIXTURE, root, error) || !app->init(error) || !app->open_project(root, error) ||
        (!session.active() && !session.open_scene("main", error))) {
        jage::test::check(false, error);
        return;
    }
    session.open_world_in_background = true;
    auto& view = ed::game_view(session);
    JAGE_CHECK(session.in_window() && app->show_panel("viewport"));
    const auto ready = [&] {
        const auto answer = session.run("sequence.status");
        const auto* value = answer.value.find("ready");
        return answer.ok && value && value->as_bool();
    };
    const auto bound = [&](std::uint64_t id) {
        return view.host() && view.host()->renderer() && view.host()->renderer()->asset_bound_now(id);
    };
    constexpr std::uint64_t mesh = 0x4a534551a00a0002ULL, material = 0x4a534551a00a0004ULL;
    jage::renderer::StreamedAssets::hold_reads(true);
    jage::core::reset_frame_load_waits();
    {
        const jage::core::FrameThread frame("opening the sequence preview");
        const auto opened = session.run("sequence.preview", obj({{"op","open"},{"director","aaaaak"}}));
        jage::test::check(opened.ok, opened.error);
        JAGE_CHECK(session.run("sequence.preview", obj({{"op","seek"},{"time_ns",std::int64_t{2'250'000'000}}})).ok);
    }
    const jage::test::HangDeadline deadline(120.0);
    while (!view.host() && deadline.open() && app->frame(0.016f)) p::sleep_ns(1'000'000);
    JAGE_CHECK(app->frame(0.016f));
    std::printf("    held: hidden %d, ready %d, mesh %d, material %d, pending %s\n", !view.visible(), ready(), bound(mesh), bound(material),
                view.host() ? view.host()->pending_names().c_str() : "no host");
    JAGE_CHECK(view.host() && !view.visible() && !ready() && !bound(mesh));
    jage::renderer::StreamedAssets::hold_reads(false);
    while (!ready() && deadline.open() && app->frame(0.016f)) p::sleep_ns(1'000'000);
    const auto waits = jage::core::frame_load_waits();
    std::printf("    released: ready %d, mesh %d, material %d, draws %llu, frame waits %llu\n", ready(), bound(mesh), bound(material),
                static_cast<unsigned long long>(view.stats().renders), static_cast<unsigned long long>(waits.count));
    JAGE_CHECK(ready() && bound(mesh) && bound(material));
    JAGE_CHECK(!view.visible() && view.stats().renders == 0 && waits.count == 0);
    const auto status = session.run("sequence.status");
    JAGE_CHECK(status.ok && status.value.find("time_ns") && status.value.find("time_ns")->as_int() == 2'250'000'000);
    bool caption = false;
    for (const auto& panel : jage::scripting::bindings::ui_documents()) {
        auto* document = jage::scripting::bindings::ui_document(panel.document);
        const auto* label = document ? document->find("subtitle") : nullptr;
        if (label && label->text() == "Signal received.") caption = true;
    }
    JAGE_CHECK(caption);
    JAGE_CHECK(session.run("sequence.preview", obj({{"op","stop"}})).ok);
    app.reset();
    session.shutdown();
}

JAGE_TEST(sequence_window, the_edit_preview_sounds_on_play_and_falls_silent_on_pause) {
    JAGE_CHECK(!p::batch_mode());
    const jage::test::TempDir dir("sequence-sound", false);
    const auto root = p::join(dir.path(), "project");
    std::string error;
    const jage::jobs::ScopedStart pool;
    ed::Session s;
    if (!jage::test::copy_project(JAGE_SEQUENCE_FIXTURE, root, error) ||
        !p::write_text(p::join(root, "assets/cue.sequence.json"), R"({
          "format":"jage-sequence","version":1,"duration_ns":1000000000,"frame_rate":60,
          "tracks":[{"id":1,"type":"audio","clips":[{"start_ns":100000000,"sound":"4a534551a00a0005"}]}]})") ||
        !s.open_project(root, error) || !s.open_scene("main", error)) {
        jage::test::check(false, error);
        return;
    }
    s.frame_loop = s.open_world_in_background = true;
    auto& engine = jage::audio::engine();
    engine.stop();
    const auto op = [&](const char* name) { return s.run("sequence.preview", obj({{"op",name},{"path","cue.sequence.json"}})); };
    {
        const jage::core::FrameThread frame("playing the sequence preview");
        JAGE_CHECK(op("open").ok);
        const auto ready = [&] {
            const auto answer = s.run("sequence.status");
            const auto* value = answer.value.find("ready");
            return answer.ok && value && value->as_bool();
        };
        for (const jage::test::HangDeadline deadline; !ready() && deadline.open();) { s.tick(0.01f); p::sleep_ns(1'000'000); }
        JAGE_CHECK(ready() && engine.running() && engine.device_info().backend == "offline");
        engine.trace_parameters(true);
        const auto peak = [&] {
            float rms = 0;
            for (const auto& block : engine.take_parameter_trace()) rms = std::max(rms, block.rms);
            return rms;
        };
        JAGE_CHECK(s.run("sequence.preview", obj({{"op","seek"},{"time_ns",100000000}})).ok && engine.stats().voices == 0);
        JAGE_CHECK(op("play").ok);
        for (int i = 0; i < 6; ++i) s.tick(0.01f);
        const float playing = peak();
        JAGE_CHECK(op("pause").ok);
        for (int i = 0; i < 6; ++i) s.tick(0.01f);
        const float paused = peak();
        std::printf("    offline preview: peak block RMS playing %.6f, paused %.6f\n", static_cast<double>(playing), static_cast<double>(paused));
        JAGE_CHECK(playing > 1e-4f && paused == 0 && engine.stats().voices == 0);
        engine.trace_parameters(false);
        JAGE_CHECK(op("stop").ok);
    }
    s.shutdown();
    engine.stop();
}

JAGE_TEST(gameview_reference, relay_shots_match_preview_play_and_command_at_three_times) {
    if (!jage::test::require_native_backend("the relay cutscene")) return;
    jage::test::TempDir dir("jage-relay", false);
    const auto root = p::join(dir.path(), "project");
    std::string error;
    if (!jage::test::copy_project(JAGE_SEQUENCE_FIXTURE, root, error)) {
        jage::test::check(false, error);
        return;
    }
    const std::int64_t times[] = {1000000000, 2250000000, 3500000000};
    Shot stills[3];
    p::ProcessResult result;
    const std::vector<std::string_view> args{"sequence","render",root,"--scene","main","--sequence","relay.sequence.json",
        "--director","aaaaak","--size","480x270","--at","1,2.25,3.5","--out","stills"};
    if (!jage::test::run_process(JAGE_CLI_BINARY, args, result)) { JAGE_CHECK(false); return; }
    for (unsigned i = 0; i < 3; ++i) JAGE_CHECK(read_png(p::join(root, "stills/" + std::to_string(i) + ".png"), stills[i]));
    JAGE_CHECK(stills[0].rgba != stills[1].rgba && stills[1].rgba != stills[2].rgba);
    ed::Session session;
    session.autosave_enabled = false;
    auto app = std::make_unique<ed::EditorApp>(session, true);
    if (!app->init(error) || !app->open_project(root, error) || (!session.active() && !session.open_scene("main", error))) {
        jage::test::check(false, error);
        app.reset();
        session.shutdown();
        return;
    }
    const auto backend = app->device()->capabilities().backend;
    const auto before = session.active()->doc->content_hash();
    const auto preview = [&](const j::Value& params) {
        const auto r = session.run("sequence.preview", params);
        jage::test::check(r.ok, r.error);
        return r;
    };
    for (bool play : {false, true}) {
        if (play) {
            JAGE_CHECK(session.run("play.start", obj({{"compile",false}})).ok && session.playing());
            JAGE_CHECK(app->frame(1.0f / 60.0f));
        }
        if (!preview(obj({{"op","open"},{"director","aaaaak"}})).ok) break;
        // a window's stills wait for nothing: what the sequence names comes with the frames
        const jage::test::HangDeadline deadline(120.0);
        const auto ready = [&] { return session.run("sequence.status", {}).value.find("ready")->as_bool(); };
        while (!ready() && deadline.open()) JAGE_CHECK(app->frame(1.0f / 60.0f));
        JAGE_CHECK(deadline.open());
        JAGE_CHECK(preview(obj({{"op","play"}})).ok);
        JAGE_CHECK(app->frame(1.0f / 60.0f));
        JAGE_CHECK(preview(obj({{"op","pause"}})).ok);
        for (unsigned i : {1u, 0u, 2u}) {
            const auto time = times[i];
            const auto seek = preview(obj({{"op","seek"},{"time_ns",time}}));
            if (!seek.ok) continue;
            JAGE_CHECK(seek.value.find("time_ns")->as_int() == time);
            const auto name = std::string(play ? "play" : "edit") + std::to_string(i) + ".png";
            const auto file = p::join(root, name);
            const auto shot = session.run("game.render", obj({{"width",480},{"height",270},{"frames",kFrames},{"out",file}}));
            jage::test::check(shot.ok, shot.error);
            Shot view;
            if (!shot.ok || !read_png(file, view)) { JAGE_CHECK(false); continue; }
            if (!same(stills[i], view, name.c_str())) {
                std::vector<std::uint8_t> bytes;
                if (p::read_file(file, bytes)) (void)p::write_file(p::join(p::executable_directory(), name), bytes);
                JAGE_CHECK(false);
            }
        }
        const auto skip = preview(obj({{"op","skip"}}));
        JAGE_CHECK(skip.ok && skip.value.find("state")->as_string() == "finished" && skip.value.find("time_ns")->as_int() == 4000000000LL);
        JAGE_CHECK(preview(obj({{"op","stop"}})).ok);
    }
    if (session.playing()) (void)session.run("play.stop");
    JAGE_CHECK(session.active() && session.active()->doc->content_hash() == before && !session.active()->dirty);
    for (unsigned i = 0; i < 3; ++i) {
        if (stills[i].rgba.empty()) continue;
        const auto file = std::string(JAGE_EDITOR_REFS) + "/relay" + std::to_string(i) + ".rgba";
        std::vector<std::uint8_t> reference;
        const bool writer = backend == jage::rhi::Backend::Metal;
        if (!jage::test::load_reference(file, stills[i].rgba, reference, writer)) continue;
        using jage::test::ReferenceAdapter;
        const auto difference = jage::test::compare_with_reference(stills[i].rgba, reference, 3,
            writer ? ReferenceAdapter::Writer : ReferenceAdapter::Hardware);
        if (!difference.holds) jage::test::keep_actual(file, stills[i].rgba);
        jage::test::check(difference.holds, file);
    }
    app.reset();
    session.shutdown();
}

JAGE_TEST(gameview_reference, a_scaled_right_aligned_sign_picks_and_frames_its_two_lines) {
    if (!jage::test::require_native_backend("selecting a sign")) return;
    const jage::test::TempDir dir("sign-selection", false);
    std::string error;
    ed::Session s;
    s.autosave_enabled = false;
    auto app = std::make_unique<ed::EditorApp>(s, true);
    bool ok = jage::scene::Project::create(dir.path(), "pier", error) && app->init(error) && app->open_project(dir.path(), error) &&
              (s.active() || s.open_scene("main", error));
    app->set_size(1280, 800);
    ok = ok && s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && app->frame(0.016f);
    s.camera.focus = 6;
    s.camera.pitch = 0;
    s.camera.y = 0;
    ok = ok && s.run("object.create", obj({{"kind", j::Value("text")}})).ok;
    const auto sign = s.primary();
    const auto set = [&](const char* type, const char* field, const j::Value& value) {
        return s.run("property.set", obj({{"id", j::Value(sign.str())}, {"type", j::Value(type)}, {"field", j::Value(field)}, {"value", value}})).ok;
    };
    ok = ok && set("WorldText", "text", j::Value("GATE\n7")) && set("WorldText", "align", j::Value("Right")) &&
         set("WorldText", "size", j::Value(0.4)) && set("WorldText", "wrap_width", j::Value(3.0)) &&
         set("Transform", "scale", j::Value(j::Array{j::Value(2.0), j::Value(1.5), j::Value(1.0)}));
    auto& view = ed::scene_view(s);
    ok = ok && s.run("tool.rect").ok && app->frame(0.016f) && view.render_now(error);
    JAGE_CHECK(ok);
    if (!ok) return;
    float lo[3]{}, hi[3]{};
    const bool bounded = view.selection_bounds(lo, hi);
    JAGE_CHECK(bounded && lo[0] > 0.3f && hi[0] > 2.9f && hi[0] < 3.3f);
    JAGE_CHECK(bounded && hi[1] - lo[1] > 1.0f && hi[1] - lo[1] < 1.6f);
    const auto g = ed::gizmo_frame(s, static_cast<float>(view.width()), static_cast<float>(view.height()));
    JAGE_CHECK(g.valid && g.centre[0] > 1.5f && std::abs(g.centre[0] + g.rect[2] - hi[0]) < 0.001f);
    const auto hits = [&](float x, float y) {
        const float at[] = {x, y, 0};
        float u, v, depth;
        std::vector<jage::scene::LocalId> found;
        return ed::world_to_view(s.camera, static_cast<float>(view.width()), static_cast<float>(view.height()), at, u, v, depth) &&
               view.pick(static_cast<std::uint32_t>(u), static_cast<std::uint32_t>(v), 1, 1, found, error) &&
               std::ranges::find(found, sign) != found.end();
    };
    JAGE_CHECK(hits(1.6f, 0.3f) && hits(2.8f, -0.3f));
    JAGE_CHECK(!hits(-1.6f, 0.3f));
    JAGE_CHECK(s.run("view.focus").ok && s.camera.x > 1.5f && std::abs(s.camera.x - g.centre[0]) < 0.001f);
    app.reset();
    s.shutdown();
}
