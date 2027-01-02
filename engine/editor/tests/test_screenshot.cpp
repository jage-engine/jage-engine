// The picture of the Scene view and the Game View: clean pixels, the file's place and name, the note, the clipboard (manual 14, "Taking a picture").
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/platform/confine.hpp"
#include "jage/editor/screenshot.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/window_host.hpp"
#if defined(JAGE_TEST_SEND_QUIT)
#include "pasteboard_apple.hpp"
#endif

namespace a = jage::assets;
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;
namespace ui = jage::ui;

namespace {
// A click of the window system on a named element; says where it went when it did not reach it.
bool click_on(ed::EditorApp& a, const char* name) {
    ui::Document& doc = *a.main_window().doc;
    const ui::Element* e = doc.root().find(name);
    if (e == nullptr) { std::printf("    no element %s\n", name); return false; }
    const auto box = e->box().world;
    p::Event ev;
    ev.window = a.main_window().window;
    ev.x = box.x + std::min(box.width / 2, 40.0f);
    ev.y = box.y + box.height / 2;
    ev.type = p::EventType::MouseMove;
    a.handle_event(ev);
    const ui::Element* under = doc.hovered();
    while (under != nullptr && under != e) under = under->parent();
    if (under == nullptr)
        std::printf("    %s at %.0f %.0f, %.0f x %.0f in a window of %u x %u points: the pointer is over '%s'\n", name, static_cast<double>(box.x), static_cast<double>(box.y), static_cast<double>(box.width), static_cast<double>(box.height),
                    a.main_window().points_width(), a.main_window().points_height(), doc.hovered() != nullptr ? doc.hovered()->name().c_str() : "");
    for (const p::EventType t : {p::EventType::MouseDown, p::EventType::MouseUp}) { ev.type = t; a.handle_event(ev); }
    return under != nullptr;
}

// Why no picture came: what the Scene view lacks, what the editor said since the entry `after`, what lies in the folder.
void say_why(ed::Session& s, std::uint64_t after) {
    const ed::SceneView& v = ed::scene_view(s);
    std::printf("    no picture; the Scene view has drawn %s and lacks '%s'; the editor said since the click:\n", v.display().valid() ? "one" : "none", v.lacks().names.c_str());
    for (const ed::ConsoleEntry& e : s.console()) if (e.sequence > after) std::printf("      %s: %s (%u)\n", e.subsystem.c_str(), e.message.c_str(), static_cast<unsigned>(e.count));
    std::vector<p::FileInfo> files;
    (void)p::list_directory(ed::picture_folder(s), files);
    for (const p::FileInfo& f : files) std::printf("      in the folder: %s\n", f.name.c_str());
}
std::uint64_t last_entry(const ed::Session& s) { return s.console().empty() ? 0 : s.console().back().sequence; }

struct Shots {
    jage::test::TempDir dir{"screenshot"};
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    std::vector<std::uint8_t> copied;
    bool ok = false;
    explicit Shots(bool window = false, const std::function<void(sc::Document&)>& scene = {}) {
        s.autosave_enabled = false;
        std::string error;
        if (!sc::Project::create(dir.child("project"), "My Game: 2", error)) return;
        if (scene) {
            sc::Document doc;
            std::vector<sc::Issue> issues;
            const std::string main = p::join(dir.child("project"), "scenes/main");
            const bool read = doc.load(main, issues);
            scene(doc);
            if (!read || !doc.save(main, issues)) { std::printf("    the scene was not written\n"); return; }
        }
        app = std::make_unique<ed::EditorApp>(s, true);
        ok = app->init(error);
        ed::scene_view(s).set_in_window(window);  // as in a window its shaders and its renderer are made beside the frames
        ok = ok && app->open_project(dir.child("project"), error);
        s.copy_picture = [this](const p::ClipboardPicture& picture, std::string&) { copied.assign(picture.png.begin(), picture.png.end()); return true; };
        if (ok) {
            app->set_size(1280, 800);
            const auto cube = s.run("object.create", j::Value(j::Object{{"kind", j::Value("cube")}}));
            ok = s.run("entity.create", j::Value(j::Object{{"name", j::Value("Lamp")}})).ok && app->frame(0.016f) && app->frame(0.016f);
            (void)cube;
            s.picture_options = {};
            s.picture_options.folder = dir.child("pictures");
        }
        if (!ok) std::printf("    the editor did not start: %s\n", error.c_str());
    }
    ~Shots() { app.reset(); s.shutdown(); }
    // Runs the command to its end: where the view still lacks something, its picture comes with one of the next frames.
    ed::CommandResult picture(const char* view) {
        ed::CommandResult r = s.run("view.screenshot", j::Value(j::Object{{"view", j::Value(view)}}));
        const jage::test::HangDeadline wait(60.0);
        while (r.ok && r.later != nullptr && !r.later(s, r) && wait.open()) {
            JAGE_CHECK(app->frame(0.016f));
            p::sleep_ns(1'000'000);
        }
        return r;
    }
    // the file of the last picture, once its job ended and its note is told
    std::string take(const char* view) {
        const ed::CommandResult r = picture(view);
        if (!r.ok) { std::printf("    %s\n", r.error.c_str()); return {}; }
        s.finish_background();
        const ed::ConsoleEntry* note = s.last_said();
        return note != nullptr ? ed::picture_of_note(s, note->sequence) : std::string();
    }
    // the file of the next picture after `other`, which comes with the window's frames; none of them waits for loading
    std::string next(const std::string& other, const std::function<void()>& after_a_frame = {}) {
        const std::uint64_t before = last_entry(s);
        const jage::test::HangDeadline wait(60.0);
        std::string file;
        while (file.empty() && wait.open()) {
            JAGE_CHECK(app->frame(0.016f));
            if (after_a_frame) after_a_frame();
            if (const ed::ConsoleEntry* note = s.last_said(); note != nullptr) file = ed::picture_of_note(s, note->sequence);
            if (file == other) file.clear();
            p::sleep_ns(1'000'000);
        }
        if (file.empty()) say_why(s, before);
        const jage::core::FrameLoadWaits waits = jage::core::frame_load_waits();
        std::printf("    %llu waits for loading on the frames, %.2f ms, the longest: %s\n", static_cast<unsigned long long>(waits.count), static_cast<double>(waits.total_ns) / 1e6, waits.longest.c_str());
        JAGE_CHECK(waits.count == 0);
        return file;
    }
};

bool load(const std::string& file, a::Image& out) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    return p::read_file(file, bytes) && a::decode_image_rgba8(bytes, out, error);
}
std::size_t differing(const std::vector<std::uint8_t>& x, const std::vector<std::uint8_t>& y, int by) {
    std::size_t n = x.size() == y.size() ? 0 : ~std::size_t{0};
    for (std::size_t i = 0; n != ~std::size_t{0} && i + 3 < x.size(); i += 4) n += std::max({std::abs(x[i] - y[i]), std::abs(x[i + 1] - y[i + 1]), std::abs(x[i + 2] - y[i + 2])}) > by ? 1 : 0;
    return n;
}
void window_picture(ed::EditorApp& app, const char* name) {
    std::string error;
    a::Image image;
    image.width = app.main_window().width;
    image.height = app.main_window().height;
    JAGE_CHECK(app.screenshot(image.pixels, error));
    if (const char* dir = std::getenv("JAGE_EDITOR_EVIDENCE")) JAGE_CHECK(p::write_file(p::join(dir, name), a::encode_png(image)));
}
}  // namespace

JAGE_TEST(screenshot, a_free_game_tab_draws_at_the_pixels_of_the_headless_window) {
    if (!jage::test::require_native_backend("the Game tab at twice the scale")) return;
    Shots t;
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    t.app->set_dpi(2);
    JAGE_CHECK(t.s.run("object.create", j::Value(j::Object{{"kind", j::Value("camera")}})).ok);
    JAGE_CHECK(t.s.run("game.configure", j::Value(j::Object{{"preset", j::Value("Free")}})).ok);
    JAGE_CHECK(t.s.run("window.show", j::Value(j::Object{{"panel", j::Value("game")}})).ok && t.s.run("play.start").ok);
    for (int i = 0; i < 5; ++i) {
        JAGE_CHECK(t.app->frame(0.016f));
        t.app->fit_game_to_tab();
    }
    auto& view = ed::game_view(t.s);
    JAGE_CHECK(view.target().valid());
    if (!view.target().valid()) return;
    const auto before = t.app->device()->texture_desc(view.target());
    window_picture(*t.app, "game.png");
    const auto after = t.app->device()->texture_desc(view.target());
    const auto& root = t.app->main_window().doc->root();
    const auto* canvas = root.find("game-canvas");
    const auto* status = root.find("game-status");
    JAGE_CHECK(canvas && status);
    if (!canvas || !status) return;
    const auto width = static_cast<std::uint32_t>(std::round(canvas->box().world.width * 2));
    const auto height = static_cast<std::uint32_t>(std::round(canvas->box().world.height * 2));
    std::printf("    Game %ux%u before, %ux%u in picture, canvas %ux%u, %s\n", before.width, before.height, after.width, after.height, width, height, status->text().c_str());
    JAGE_CHECK(before.width == width && before.height == height && after.width == width && after.height == height);
    JAGE_CHECK(status->text().contains(std::to_string(width) + "x" + std::to_string(height) + " @2x"));
}

JAGE_TEST(screenshot, a_command_shows_a_source_file_in_the_script_editor) {
    if (!jage::test::require_native_backend("the Script Editor panel")) return;
    Shots t;
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    JAGE_CHECK(p::create_directories(t.dir.child("project/source")) && p::write_text(t.dir.child("project/source/Move.cs"), "public sealed class Move {}"));
    ed::McpServer server(t.s);
    const auto answer = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"script.show","arguments":{"file":"source/Move.cs"}}})");
    JAGE_CHECK(t.app->frame(0.016f));
    window_picture(*t.app, "script.png");
    auto& root = t.app->main_window().doc->root();
    auto* row = root.find("script-file-Move.cs");
    bool shows = false;
    if (auto* view = root.find("script-view")) view->visit([&](ui::Element& e) { shows |= e.text() == "1  public sealed class Move {}"; });
    if (!shows) std::printf("    %s\n", answer.c_str());
    JAGE_CHECK(answer.contains(R"("isError":false)") && shows && row && row->has_class("jage-row--selected"));
    JAGE_CHECK(!t.s.run("script.show", j::Value(j::Object{{"file", j::Value("source/Missing.cs")}})).ok);
}

JAGE_TEST(screenshot, the_scene_picture_is_the_view_without_grid_and_marks) {
    if (!jage::test::require_native_backend("a picture of the Scene view")) return;
    Shots t;
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    ed::SceneView& v = ed::scene_view(t.s);
    const std::uint32_t width = v.width(), height = v.height();
    std::string error;
    std::vector<std::uint8_t> with, without;
    JAGE_CHECK(v.read_display(with, error));
    const std::string file = t.take("scene");
    a::Image picture;
    JAGE_CHECK(load(file, picture) && picture.width == width && picture.height == height);
    JAGE_CHECK(t.s.overlays);  // the view itself keeps them
    std::vector<std::uint8_t> again;
    JAGE_CHECK(v.read_display(again, error));
    JAGE_CHECK(t.s.run("view.overlays", j::Value(j::Object{{"enabled", j::Value(false)}})).ok);
    JAGE_CHECK(v.read_display(without, error));
    const std::size_t to_clean = differing(picture.pixels, without, 2), to_view = differing(picture.pixels, with, 2), view_after = differing(again, with, 2);
    std::printf("    %ux%u: %zu pixels off the view without overlays, %zu off the view with them, the view afterwards %zu off itself\n", width, height, to_clean, to_view, view_after);
    const std::size_t all = static_cast<std::size_t>(width) * height;
    JAGE_CHECK(to_clean < all / 1000 && to_view > all / 200 && view_after < all / 1000);
    std::size_t clear = 0;
    for (std::size_t i = 3; i < picture.pixels.size(); i += 4) clear += picture.pixels[i] != 255 ? 1 : 0;
    JAGE_CHECK(clear == 0);
}

JAGE_TEST(screenshot, the_file_lies_in_the_pictures_folder_and_the_note_names_it) {
    if (!jage::test::require_native_backend("a picture of the Scene view")) return;
    Shots t;
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    const std::string first = t.take("scene"), second = t.take("scene");
    std::printf("    %s\n", first.c_str());
    const std::string folder = p::join(t.dir.child("pictures"), "My-Game--2");
    JAGE_CHECK(first.starts_with(folder + "/My-Game--2_") && first.ends_with(".png") && first != second && p::exists(first) && p::exists(second));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(second, bytes) && bytes == t.copied);
    JAGE_CHECK(t.s.last_said()->message == "Picture saved and copied: " + second);
    t.s.log(jage::core::Severity::Info, "editor", "something else");
    JAGE_CHECK(ed::picture_of_note(t.s, t.s.last_said()->sequence).empty());
}

// A double click: both pictures are written at the same time and neither takes the other's file.
JAGE_TEST(screenshot, two_pictures_of_one_second_are_two_files) {
    if (!jage::test::require_native_backend("a picture of the Scene view")) return;
    Shots t;
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    constexpr int kPictures = 6;
    for (int i = 0; i < kPictures; ++i) JAGE_CHECK(t.picture("scene").ok);
    t.s.finish_background();
    std::set<std::string> named;
    for (const ed::ConsoleEntry& e : t.s.console()) if (const std::size_t at = e.message.find(": "); e.message.starts_with("Picture saved") && at != std::string::npos) named.insert(e.message.substr(at + 2));
    std::vector<p::FileInfo> files;
    JAGE_CHECK(p::list_directory(p::join(t.dir.child("pictures"), "My-Game--2"), files));
    std::printf("    %d taken, %zu named, %zu files\n", kPictures, named.size(), files.size());
    JAGE_CHECK(named.size() == kPictures && files.size() == kPictures);
    for (const std::string& file : named) { a::Image picture; JAGE_CHECK(load(file, picture)); }
}

// The picture of a running game: no tick, no frame and no value of the game moves by it.
JAGE_TEST(screenshot, a_running_games_picture_changes_nothing_in_the_game) {
    if (!jage::test::require_native_backend("a picture of the Game View")) return;
    Shots t;
    JAGE_CHECK(t.ok && t.s.run("window.show", j::Value(j::Object{{"panel", j::Value("game")}})).ok);
    if (!t.ok) return;
    JAGE_CHECK(t.app->frame(0.016f) && t.s.run("play.start").ok);
    for (int i = 0; i < 5; ++i) JAGE_CHECK(t.app->frame(0.016f));
    const auto state = [&] { const ed::CommandResult r = t.s.run("play.status"); return r.ok ? j::write_line(r.value) : r.error; };
    const std::string before = state();
    a::Image picture;
    JAGE_CHECK(load(t.take("game"), picture));
    std::printf("    %s\n", before.c_str());
    JAGE_CHECK(before.find("frame") != std::string::npos && state() == before && t.s.playing());
    JAGE_CHECK(t.app->frame(0.016f) && t.app->frame(0.016f) && state() != before && t.s.run("play.stop").ok);
}

JAGE_TEST(screenshot, a_paused_games_picture_is_its_frame_and_moves_no_time) {
    if (!jage::test::require_native_backend("a picture of the Game View")) return;
    Shots t;
    JAGE_CHECK(t.ok && t.s.run("window.show", j::Value(j::Object{{"panel", j::Value("game")}})).ok);
    if (!t.ok) return;
    JAGE_CHECK(t.app->frame(0.016f) && t.s.run("play.start").ok && t.app->frame(0.016f) && t.s.run("play.pause").ok && t.app->frame(0.016f));
    std::vector<std::uint8_t> shown;
    std::uint32_t w = 0, h = 0;
    std::string error;
    JAGE_CHECK(ed::game_view(t.s).render_now(error, &shown, &w, &h, false));
    a::Image picture;
    JAGE_CHECK(load(t.take("game"), picture) && picture.width == w && picture.height == h);
    std::printf("    %ux%u: %zu pixels off the paused frame\n", w, h, differing(picture.pixels, shown, 2));
    JAGE_CHECK(differing(picture.pixels, shown, 2) < static_cast<std::size_t>(w) * h / 1000);
    JAGE_CHECK(t.s.playing() && t.s.run("play.stop").ok);
}

JAGE_TEST(screenshot, a_name_makes_a_file_name_on_every_system) {
    JAGE_CHECK(ed::picture_name_part("Käfer: Level 1/2") == "Käfer--Level-1-2" && ed::picture_name_part("") == "untitled");
}

JAGE_TEST(screenshot, with_aids_and_a_chosen_size_the_picture_shows_what_the_view_shows) {
    if (!jage::test::require_native_backend("a picture of the Scene view")) return;
    Shots t;
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    ed::SceneView& v = ed::scene_view(t.s);
    // the view as the window shows it: its part of the window's picture, whose paint gives the view the panel's size
    std::vector<std::uint8_t> window;
    std::string error;
    JAGE_CHECK(t.app->screenshot(window, error));
    const std::uint32_t width = v.width(), height = v.height();
    const float scale = v.scale();
    std::vector<std::uint8_t> view(static_cast<std::size_t>(width) * height * 4);
    const jage::ui::Element* canvas = t.app->host().main_window().doc->root().find("viewport-canvas");
    JAGE_CHECK(canvas != nullptr);
    if (canvas == nullptr) return;
    const std::size_t left = static_cast<std::size_t>(std::lround(canvas->box().world.x * scale)), top = static_cast<std::size_t>(std::lround(canvas->box().world.y * scale));
    const std::size_t row = t.app->host().main_window().width;
    for (std::uint32_t y = 0; y < height; ++y)
        std::copy_n(window.begin() + static_cast<std::ptrdiff_t>(((top + y) * row + left) * 4), width * 4, view.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(y) * width * 4));
    t.s.picture_options.aids = true;
    a::Image same, large;
    JAGE_CHECK(load(t.take("scene"), same) && same.width == width && same.height == height);
    const std::size_t off = differing(same.pixels, view, 24);
    std::printf("    with aids: %zu of %zu pixels off the window's own (%ux%u)\n", off, view.size() / 4, width, height);
    JAGE_CHECK(off < view.size() / 4 / 100);
    t.s.picture_options.width = 1920;
    t.s.picture_options.height = 1080;
    JAGE_CHECK(load(t.take("scene"), large) && large.width == 1920 && large.height == 1080);
    JAGE_CHECK(load(t.take("game"), large) && large.width == 1920 && large.height == 1080);
    JAGE_CHECK(v.width() == width && v.height() == height && v.scale() == scale && ed::game_view(t.s).preset().name != "picture");
}

// Bug: a picture taken while dynamic GI built its first level showed the start's sky light. In a window it waits for the level and its fade.
JAGE_TEST(screenshot, a_picture_in_a_window_waits_for_the_skys_light_around_the_camera) {
    if (!jage::test::require_native_backend("a picture of the Scene view")) return;
    struct Windowed { bool batch = p::batch_mode(); Windowed() { p::set_batch_mode(false); } ~Windowed() { p::set_batch_mode(batch); } } const windowed;
    Shots t;
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    t.s.frame_loop = t.s.open_world_in_background = true;
    ed::SceneView& v = ed::scene_view(t.s);
    v.set_in_window(true);
    const jage::test::HangDeadline deadline(120.0);
    std::string error;
    const auto lacks_light = [&] { return v.lacks().names.find("the sky's light") != std::string::npos; };
    const auto frame = [&] { t.s.tick(0.016f); JAGE_CHECK(v.render_now(error)); p::sleep_ns(1'000'000); };
    JAGE_CHECK(t.s.in_window());
    while (!v.lacks().names.empty() && deadline.open()) frame();
    JAGE_CHECK(t.s.run("viewport.clipmap", j::Value(j::Object{{"tier", j::Value("low")}})).ok);
    for (int i = 0; i < 4 && !lacks_light(); ++i) frame();
    JAGE_CHECK(lacks_light());
    const ed::CommandResult r = t.s.run("viewport.render", j::Value(j::Object{{"width", j::Value(static_cast<double>(v.width()))}, {"height", j::Value(static_cast<double>(v.height()))}, {"out", j::Value("cache/came.png")}}));
    JAGE_CHECK(r.ok && r.later != nullptr);
    if (r.later == nullptr) return;
    ed::CommandResult out;
    int frames = 0;
    std::string lacked;
    const auto say = [&] {
        const std::string now = v.lacks().names;
        if (now != lacked) std::printf("    frame %d lacks: %s\n", frames, now.empty() ? "nothing" : now.c_str());
        lacked = now;
    };
    while (!r.later(t.s, out) && deadline.open()) { say(); frame(); ++frames; }
    say();
    std::printf("    the picture came after %d frames: %s\n", frames, out.ok ? j::write(out.value).c_str() : out.error.c_str());
    JAGE_CHECK(out.ok && out.value.find("lacks") == nullptr);
    JAGE_CHECK(!lacks_light());
}

// A picture by command without a window is the last one its view draws: it never stands halfway through the sky light's fade.
JAGE_TEST(screenshot, a_picture_without_a_window_never_stands_halfway_through_the_skys_fade) {
    if (!jage::test::require_native_backend("a picture of the Scene view")) return;
    Shots t;
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    ed::SceneView& v = ed::scene_view(t.s);
    std::string error;
    JAGE_CHECK(t.s.run("viewport.clipmap", j::Value(j::Object{{"tier", j::Value("low")}})).ok);
    const jage::test::HangDeadline deadline(120.0);
    while (!(v.renderer() != nullptr && v.renderer()->sky_light_fades()) && deadline.open()) JAGE_CHECK(v.render_now(error));
    JAGE_CHECK(v.renderer() != nullptr && v.renderer()->sky_light_fades());
    JAGE_CHECK(t.s.run("viewport.render", j::Value(j::Object{{"width", j::Value(static_cast<double>(v.width()))}, {"height", j::Value(static_cast<double>(v.height()))}, {"out", j::Value("cache/whole.png")}})).ok);
    JAGE_CHECK(!v.renderer()->sky_light_fades());
}

// Encoding, writing and copying 3840x2160 leave the editor's own frames short; the frame drawn for the picture is told apart.
JAGE_TEST(screenshot, a_3840x2160_picture_is_encoded_beside_the_frames) {
    if (!jage::test::require_native_backend("a picture of the Scene view")) return;
    Shots t;
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    const auto ms = [](std::int64_t from) { return static_cast<double>(p::monotonic_ns() - from) / 1e6; };
    double plain = 0;
    for (int i = 0; i < 30; ++i) { const std::int64_t from = p::monotonic_ns(); JAGE_CHECK(t.app->frame(0.016f)); plain = std::max(plain, ms(from)); }
    t.s.picture_options.width = 3840;
    t.s.picture_options.height = 2160;
    for (const char* view : {"scene", "game"}) {
        const std::uint64_t before = t.s.last_said() != nullptr ? t.s.last_said()->sequence : 0;
        const std::int64_t start = p::monotonic_ns();
        ed::CommandResult shot = t.s.run("view.screenshot", j::Value(j::Object{{"view", j::Value(view)}}));
        const std::string lacked = shot.value.find("waits") != nullptr ? std::string(shot.value.find("waits")->as_string()) : std::string();
        // the picture of a view that lacks something is taken in a later frame
        int waited = 0;
        while (shot.later != nullptr && !shot.later(t.s, shot) && ms(start) < 60'000) { JAGE_CHECK(t.app->frame(0.016f)); ++waited; p::sleep_ns(1'000'000); }
        if (waited != 0) std::printf("    %s: %d frames until the picture was taken, it waited for %s\n", view, waited, lacked.c_str());
        JAGE_CHECK(shot.ok && shot.later == nullptr);
        const double drawn = ms(start);
        JAGE_CHECK(!t.s.background().empty());  // the command left the encoding to the job
        double longest = 0;
        int frames = 0;
        while (!t.s.background().empty() && ms(start) < 60'000) { const std::int64_t from = p::monotonic_ns(); JAGE_CHECK(t.app->frame(0.016f)); longest = std::max(longest, ms(from)); ++frames; p::sleep_ns(5'000'000); }
        std::printf("    %s: drawn and read back in %.1f ms, saved after %.0f ms, the longest of %d frames meanwhile %.1f ms (without a picture %.1f ms)\n", view, drawn, ms(start), frames, longest, plain);
        JAGE_CHECK(t.s.last_said() != nullptr && t.s.last_said()->sequence > before && !ed::picture_of_note(t.s, t.s.last_said()->sequence).empty());
    }
}

// The button itself, pressed as a person presses it, in a small window and at two pixels per point.
JAGE_TEST(screenshot, a_click_on_the_camera_saves_the_picture_the_note_names) {
    Shots t;
    if (!jage::test::require_native_backend("a picture of the Scene view")) return;
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    t.app->set_dpi(2);
    t.app->set_size(1000, 700);
    JAGE_CHECK(t.app->frame(0.016f) && t.app->frame(0.016f));
    const ui::Rect bar = t.app->main_window().doc->root().find("panel-viewport")->box().world;
    const ui::Rect button = t.app->main_window().doc->root().find("viewport-screenshot-menu")->box().world;
    std::printf("    the panel ends at %.0f, the buttons at %.0f\n", static_cast<double>(bar.x + bar.width), static_cast<double>(button.x + button.width));
    JAGE_CHECK(button.x + button.width <= bar.x + bar.width && click_on(*t.app, "viewport-screenshot"));
    std::string file;
    for (int i = 0; i < 300 && file.empty(); ++i) {
        JAGE_CHECK(t.app->frame(0.016f));
        if (const ed::ConsoleEntry* note = t.s.last_said(); note != nullptr) file = ed::picture_of_note(t.s, note->sequence);
        p::sleep_ns(5'000'000);
    }
    std::printf("    %s\n", file.c_str());
    JAGE_CHECK(!file.empty() && p::exists(file));
}

// Bug: a click before the view had drawn anything was refused, and no picture came.
JAGE_TEST(screenshot, a_click_before_the_views_first_picture_waits_for_it) {
    if (!jage::test::require_native_backend("a picture of the Scene view")) return;
    Shots t(true);
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    t.s.open_world_in_background = true;
    JAGE_CHECK(t.s.in_window() && !ed::scene_view(t.s).display().valid());
    jage::core::reset_frame_load_waits();
    JAGE_CHECK(click_on(*t.app, "viewport-screenshot"));
    const ed::ConsoleEntry* said = t.s.last_said();
    JAGE_CHECK(said != nullptr && said->message == "The picture is taken as soon as the view is drawn");
    t.s.camera.yaw += 0.1f;  // nobody has seen the view yet: this does not end the wait
    t.s.camera_moved();
    const std::string scene = t.next("");
    a::Image image;
    JAGE_CHECK(!scene.empty() && load(scene, image) && image.width == ed::scene_view(t.s).width() && !t.copied.empty());
    // the Game view, which no frame has shown yet
    jage::core::reset_frame_load_waits();
    JAGE_CHECK(t.s.run("view.screenshot", j::Value(j::Object{{"view", j::Value("game")}})).ok);
    JAGE_CHECK(!t.next(scene).empty());
}

// Bug: a click after the view's first frame and before its metering was refused, and the Game view's picture stood at the camera's own ev100.
JAGE_TEST(screenshot, a_click_before_the_first_metering_waits_for_the_picture_the_window_shows) {
    if (!jage::test::require_native_backend("a picture of the Scene view")) return;
    const auto json = [](const char* text) { j::Value v; j::ParseError why; JAGE_CHECK(j::parse(text, v, why)); return v; };
    Shots t(true, [&](sc::Document& doc) {
        sc::Entity& camera = doc.create("Camera", {});
        // metered far from its own ev100
        camera.components["Camera"] = json(R"({"$v": 2, "fov": 60.0, "main": true, "exposure_mode": "Auto", "ev100": 6.0, "post_processing": true})");
        camera.components["Transform"] = json(R"({"position": [0.0, 1.5, 6.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        doc.create("Sun", {}).components["Light"] = json(R"({"kind": "Directional", "color": [1.0, 1.0, 1.0, 1.0], "intensity": 1.2})");
    });
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    t.s.open_world_in_background = true;
    t.s.view_look = {};  // the scene's own brightness, metered
    ed::SceneView& v = ed::scene_view(t.s);
    const jage::test::HangDeadline drawn(60.0);
    std::string error;
    // drawn as the window's frame draws it, up to the very first one, shown or held for a surface in the making: no metering is back yet
    const auto frames = [&] { return v.stats().renders + v.stats().held_frames; };
    while (frames() == 0 && drawn.open()) { JAGE_CHECK(t.app->frame(0.016f) && v.render_now(error, false)); p::sleep_ns(1'000'000); }
    std::printf("    %llu frames of the Scene view, %llu of them held, a picture shown: %d\n", static_cast<unsigned long long>(frames()), static_cast<unsigned long long>(v.stats().held_frames), v.display().valid() ? 1 : 0);
    JAGE_CHECK(t.s.in_window() && frames() == 1 && !v.display().valid());
    jage::core::reset_frame_load_waits();
    JAGE_CHECK(click_on(*t.app, "viewport-screenshot"));
    const ed::ConsoleEntry* said = t.s.last_said();
    JAGE_CHECK(said != nullptr && said->message == "The picture is taken as soon as the view is drawn");
    std::string file;
    std::size_t waited = 0, unsaid = 0;  // frames before the first metering of the whole picture; those whose view said that it lacks nothing
    const auto light = [&](bool scene) {
        file = t.next(file, [&] {
            ed::GameView& g = ed::game_view(t.s);
            const jage::renderer::Renderer* r = scene ? v.renderer() : g.host() != nullptr ? g.host()->renderer() : nullptr;
            if (r == nullptr || !r->stats().exposure_waits || r->stats().exposure_known) return;
            ++waited;
            unsaid += (scene ? v.lacks() : g.lacks()).names.empty() ? 1 : 0;
        });
        a::Image image;
        if (file.empty() || !load(file, image) || image.pixels.empty()) return -1.0;
        double sum = 0;
        for (std::size_t i = 0; i + 3 < image.pixels.size(); i += 4) sum += 0.2126 * image.pixels[i] + 0.7152 * image.pixels[i + 1] + 0.0722 * image.pixels[i + 2];
        return sum / static_cast<double>(image.pixels.size() / 4);
    };
    for (const char* view : {"scene", "game"}) {
        jage::core::reset_frame_load_waits();
        if (view[0] == 'g') JAGE_CHECK(t.s.run("view.screenshot", j::Value(j::Object{{"view", j::Value(view)}})).ok);
        const bool scene = view[0] == 's';
        waited = unsaid = 0;
        const double first = light(scene);
        std::printf("    %s: %zu frames before the whole picture was metered, %zu of them named nothing that lacks\n", view, waited, unsaid);
        JAGE_CHECK(waited > 0 && unsaid == 0);
        for (int i = 0; i < 30; ++i) JAGE_CHECK(t.app->frame(0.016f));
        JAGE_CHECK(t.s.run("view.screenshot", j::Value(j::Object{{"view", j::Value(view)}})).ok);
        const double rest = light(scene);
        std::printf("    %s: the light of the first picture %.2f, of one at rest %.2f\n", view, first, rest);
        JAGE_CHECK(first > 1 && rest > 1 && std::fabs(first / rest - 1) < 0.03);
    }
}

JAGE_TEST(screenshot, the_choices_are_the_users_and_the_project_takes_no_picture) {
    jage::test::TempDir dir{"screenshot-options"};
    const char* before = std::getenv("JAGE_EDITOR_STATE");
    const std::string kept = before != nullptr ? before : "";
    JAGE_CHECK(p::set_env("JAGE_EDITOR_STATE", dir.child("state.json")));
    std::string error;
    JAGE_CHECK(sc::Project::create(dir.child("project"), "Shots", error));
    const auto options = [](ed::Session& s, j::Object o) { return s.run("view.screenshot_options", j::Value(std::move(o))); };
    {
        ed::Session s;
        JAGE_CHECK(s.open_project(dir.child("project"), error));
        JAGE_CHECK(ed::picture_folder(s).ends_with("/JAGE/Shots"));
        JAGE_CHECK(options(s, {{"aids", j::Value(true)}, {"size", j::Value("3840x2160")}, {"folder", j::Value(dir.child("mine"))}}).ok);
        JAGE_CHECK(ed::picture_folder(s) == p::join(dir.child("mine"), "Shots"));
        const ed::CommandResult inside = options(s, {{"folder", j::Value(p::join(dir.child("project"), "assets/new"))}});
        std::printf("    %s\n", inside.error.c_str());
        JAGE_CHECK(!inside.ok && !options(s, {{"size", j::Value("12x12")}}).ok && !options(s, {{"folder", j::Value("shots")}}).ok);
        s.shutdown();
    }
    {
        ed::Session s;
        JAGE_CHECK(s.open_project(dir.child("project"), error));
        JAGE_CHECK(s.picture_options.aids && s.picture_options.width == 3840 && s.picture_options.height == 2160 && ed::picture_folder(s) == p::join(dir.child("mine"), "Shots"));
        s.shutdown();
    }
    JAGE_CHECK(before != nullptr ? p::set_env("JAGE_EDITOR_STATE", kept) : p::unset_env("JAGE_EDITOR_STATE"));
}

JAGE_TEST(screenshot, project_settings_rendering_opens_and_resets_a_visible_row) {
    jage::test::TempDir dir{"rendering-gui"};
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    const auto folder = dir.child("project");
    JAGE_CHECK(sc::Project::create(folder, "Daylight", error));
    sc::Project project;
    JAGE_CHECK(project.open(folder, error));
    project.settings().set("renderer", j::Value(j::Object{{"ambient_occlusion", j::Value("half")}}));
    JAGE_CHECK(project.save(error));
    auto app = std::make_unique<ed::EditorApp>(s, true);
    const auto frames = [&] { for (int i = 0; i < 4; ++i) if (!app->frame(0.016f)) return false; return true; };
    const bool started = app->init(error) && app->open_project(folder, error);
    if (started) app->set_size(1920, 1200);
    const bool ready = started && frames() && app->show_panel("settings") && frames();
    JAGE_CHECK(ready);
    if (ready) {
        JAGE_CHECK(click_on(*app, "settings-rendering") && frames());
        if (std::string dest; p::get_env("JAGE_RENDERING_PICTURE", dest) && !dest.empty()) {
            a::Image image;
            image.width = app->main_window().width;
            image.height = app->main_window().height;
            JAGE_CHECK(app->screenshot(image.pixels, error) && p::write_file(dest, a::encode_png(image)));
        }
        const auto& root = app->main_window().doc->root();
        const auto* tiers = root.find("rendering-tiers-ao.form");
        const auto* bounce = root.find("rendering-tiers-gi.bounce");
        const auto* source = root.find("rendering-source-ao.form");
        const auto* need = root.find("rendering-need-ao.form");
        JAGE_CHECK(source && source->text() == "Set in this project. Engine default: Full");
        JAGE_CHECK(need && need->text().contains("AmbientOcclusion"));
        JAGE_CHECK(tiers && bounce && tiers->child_count() == 4 && bounce->child_count() == 4);
        if (tiers && bounce && tiers->child_count() == 4 && bounce->child_count() == 4) {
            unsigned active = 0;
            for (std::size_t i = 0; i < 4; ++i) {
                const auto* pair = tiers->child(i);
                JAGE_CHECK(pair->child_count() == 2 && pair->child(1)->text() == "Half");
                JAGE_CHECK(pair->box().world.x == bounce->child(i)->box().world.x);
                if (i) {
                    const auto prev = tiers->child(i - 1)->box().world;
                    JAGE_CHECK(pair->box().world.x > prev.x + prev.width);
                }
                if (pair->child_count() && pair->child(0)->has_class("jage-rendering__active")) ++active;
            }
            JAGE_CHECK(active == 1);
        }
        JAGE_CHECK(root.find("rendering-enable-ao.form") != nullptr && root.find("rendering-scale-note") != nullptr);
        JAGE_CHECK(click_on(*app, "rendering-reset-ao.form") && frames());
        const auto* renderer = s.project()->settings().find("renderer");
        JAGE_CHECK(renderer == nullptr || renderer->find("ambient_occlusion") == nullptr);
        JAGE_CHECK(s.run("edit.undo").ok && frames());
        const auto* restored = s.project()->settings().find("renderer");
        JAGE_CHECK(restored != nullptr && restored->find("ambient_occlusion") != nullptr);
    }
    app.reset();
    s.shutdown();
}

#if defined(JAGE_TEST_SEND_QUIT)
// The person's way in a real window: the button, the picture in the clipboard as other programs read it, the note, a click on it.
JAGE_TEST(screenshot_gui, a_click_on_the_camera_copies_the_picture_and_a_click_on_the_note_opens_finder) {
    if (!jage::test::windows_allowed()) { std::printf("    runs without a window: no clipboard and no Finder\n"); return; }
    const ed::tests::KeptPasteboard kept;
    jage::test::TempDir dir{"screenshot-gui"};
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(sc::Project::create(dir.child("project"), "Shots", error));
    auto app = std::make_unique<ed::EditorApp>(s, false);
    const bool started = app->init(error) && app->open_project(dir.child("project"), error);
    if (!started) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(started);
    if (!started) { app.reset(); s.shutdown(); return; }
    s.picture_options = {};
    s.picture_options.folder = dir.child("pictures");
    const auto frames = [&](int n) { for (int i = 0; i < n; ++i) if (!app->frame(0.016f)) return false; return true; };
    const auto click = [&](const char* name) { return click_on(*app, name); };
    JAGE_CHECK(frames(10));
    const std::uint64_t before = last_entry(s);
    JAGE_CHECK(click("viewport-screenshot"));
    std::string file;
    // the click comes before the view's first picture, which a cold cache makes for seconds
    const jage::test::HangDeadline wait(60.0);
    while (file.empty() && wait.open()) {
        JAGE_CHECK(frames(1));
        if (const ed::ConsoleEntry* note = s.last_said(); note != nullptr) file = ed::picture_of_note(s, note->sequence);
    }
    if (file.empty()) say_why(s, before);
    std::vector<std::uint8_t> bytes;
    a::Image picture;
    double w = 0, h = 0;
    JAGE_CHECK(p::read_file(file, bytes) && load(file, picture) && ed::tests::pasted_png() == bytes);
    JAGE_CHECK(ed::tests::pasted_image_size(w, h) && w == picture.width && h == picture.height);
    JAGE_CHECK(picture.width == ed::scene_view(s).width() && picture.height == ed::scene_view(s).height());
    std::printf("    %s, %ux%u at %.0f pixels per point, pasted as %.0fx%.0f, in front: %s\n", file.c_str(), picture.width, picture.height, static_cast<double>(app->main_window().dpi), w, h,
                ed::tests::front_application().c_str());
    JAGE_CHECK(frames(2) && click("status-text"));
    std::string front;
    for (int i = 0; i < 300 && front != "com.apple.finder"; ++i) { JAGE_CHECK(frames(1)); front = ed::tests::front_application(); }
    std::printf("    after the click on the note in front: %s\n", front.c_str());
    JAGE_CHECK(front == "com.apple.finder");
    app.reset();
    s.shutdown();
}
#endif

// A deferred screenshot taken on a later frame keeps the caller that asked for it.
JAGE_TEST(screenshot, deferred_screenshot_keeps_its_callers_confinement) {
    if (!jage::test::require_native_backend("a picture of the Scene view")) return;
    Shots t(true);
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    t.s.open_world_in_background = true;
    JAGE_CHECK(t.s.in_window() && !ed::scene_view(t.s).display().valid());

    // Case A: MCP caller asks for a deferred picture; before the later frame draws, cache/pictures links outside.
    const std::string ext_mcp = t.dir.child("ext-mcp-pics");
    JAGE_CHECK(p::create_directories(ext_mcp));
    ed::McpServer server(t.s);
    const j::Value req = j::Value(j::Object{
        {"jsonrpc", j::Value("2.0")}, {"id", j::Value(1)}, {"method", j::Value("tools/call")},
        {"params", j::Value(j::Object{{"name", j::Value("view.screenshot")}, {"arguments", j::Value(j::Object{{"view", j::Value("scene")}})}})},
    });
    const std::string immediate = server.handle(j::write(req));
    JAGE_CHECK(immediate.empty());
    const std::string cache_pics = p::join(t.s.project_folder(), "cache/pictures");
    if (p::exists(cache_pics)) JAGE_CHECK(p::remove_directory(cache_pics));
    if (!p::create_directory_link(ext_mcp, cache_pics)) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }

    std::string mcp_reply;
    const jage::test::HangDeadline wait_a(60.0);
    while ((mcp_reply.empty() || !t.s.background().empty()) && wait_a.open()) {
        JAGE_CHECK(t.app->frame(0.016f));
        if (mcp_reply.empty()) {
            const std::vector<std::string> polled = server.poll();
            if (!polled.empty()) mcp_reply = polled.front();
        }
        p::sleep_ns(1'000'000);
    }
    t.s.finish_background();
    std::vector<p::FileInfo> escaped;
    JAGE_CHECK(p::list_directory(ext_mcp, escaped));
    if (!escaped.empty()) std::printf("    Case A: deferred MCP picture escaped into linked folder: %s\n", escaped.front().name.c_str());
    JAGE_CHECK(!mcp_reply.empty() && escaped.empty());

    // Case B: a person's deferred picture to their pictures folder succeeds even when frames tick inside an MCP scope.
    JAGE_CHECK(t.s.run("view.screenshot", j::Value(j::Object{{"view", j::Value("game")}})).ok);
    const std::uint64_t before_seq = t.s.last_said() != nullptr ? t.s.last_said()->sequence : 0;
    std::string person_file;
    bool save_failed = false;
    const std::string resolved_proj = p::resolved_path(t.s.project_folder());
    const jage::test::HangDeadline wait_b(60.0);
    while (((person_file.empty() && !save_failed) || !t.s.background().empty()) && wait_b.open()) {
        {
            const jage::core::McpCallScope as_mcp;
            const p::ConfinementScope hold({{resolved_proj}, {}});
            JAGE_CHECK(t.app->frame(0.016f));
        }
        if (person_file.empty() && !save_failed) {
            for (const ed::ConsoleEntry& e : t.s.console()) {
                if (e.sequence <= before_seq) continue;
                if (e.message.starts_with("The picture was not saved:")) { save_failed = true; break; }
                const std::string f = ed::picture_of_note(t.s, e.sequence);
                if (!f.empty()) { person_file = f; break; }
            }
        }
        p::sleep_ns(1'000'000);
    }
    t.s.finish_background();
    if (person_file.empty() || !p::exists(person_file)) std::printf("    Case B: person deferred picture missing\n");
    JAGE_CHECK(!person_file.empty() && p::exists(person_file));
}
