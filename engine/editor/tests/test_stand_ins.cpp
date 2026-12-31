// The plain surface that stands for an object in the Scene view while its material's program is made (manual 15, "Stand-in surfaces").
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model.hpp"
#include "jage/build/start_set.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/stand_in_requests.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/renderer/water_material.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/scene/project.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace a = jage::assets;
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;
namespace sg = jage::shadergraph;

namespace {
constexpr std::uint32_t kW = 320, kH = 180;
using Rgba = std::vector<std::uint8_t>;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
j::Value json(const std::string& text) { j::Value v; j::ParseError e; JAGE_CHECK(j::parse(text, v, e)); return v; }

struct StoreBack {
    std::string cache = jage::shaders::cache_directory(), shipped = jage::shaders::shipped_directory();
    ~StoreBack() { jage::shaders::set_cache_directory(cache); jage::shaders::set_shipped_directory(shipped); }
};

// An editor whose frames wait for nothing, as a window's do, over a red box; a box of either graph material, both a plain blue, is placed by the test.
struct Window {
    jage::test::TempDir dir{"editor-stand-ins", false};
    std::string mesh, opaque, blended, error;
    ed::Session s;
    std::unique_ptr<ed::EditorApp> app;
    ed::SceneView* view = nullptr;
    bool batch = p::batch_mode();

    Window() {
        JAGE_CHECK(sc::Project::create(dir.path(), "Stand-ins", error));
        write_assets();
        s.autosave_enabled = false;
        p::set_batch_mode(false);
        app = std::make_unique<ed::EditorApp>(s, true);
        JAGE_CHECK(app->init(error));
        s.open_world_in_background = true;
        JAGE_CHECK(s.in_window() && s.open_project(dir.path(), error) && s.open_scene("main", error) != nullptr);
        JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(1.5)}, {"z", j::Value(6.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.2)}, {"fov", j::Value(60.0)}, {"focus", j::Value(6.0)}})).ok);
        view = &ed::scene_view(s);
        view->set_in_window(true);
        view->set_size(kW, kH);
    }
    ~Window() {
        app.reset();
        s.shutdown();
        p::set_batch_mode(batch);
    }
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;

    bool frame() { return app->frame(1.0f / 60) && (!view->visible() || !view->shaders_ready() || view->render_now(error, false)); }
    bool rests() {
        for (const jage::test::HangDeadline deadline; deadline.open(); p::sleep_ns(200'000)) {
            if (!frame()) return false;
            if (view->shaders_ready() && !view->stale() && view->assets_loading() == 0) return true;
        }
        return false;
    }
    Rgba picture() { Rgba px; JAGE_CHECK(view->read_display(px, error, false) && px.size() == std::size_t{kW} * kH * 4); return px; }
    bool holds(const std::string& material) const {
        const auto id = [](const std::string& hex) { return std::strtoull(hex.c_str(), nullptr, 16); };
        const jage::renderer::Renderer* r = view->renderer();
        return r != nullptr && r->mesh_parts_bound(id(mesh)) && r->bound_material(id(material)) != 0xFFFFFFFFu && view->assets_loading() == 0;
    }
    std::string place(const std::string& material, double x) {
        const ed::CommandResult made = s.run("entity.create", obj({{"name", j::Value("Box")}}));
        JAGE_CHECK(made.ok);
        const std::string id = made.ok ? made.value.find("created")->as_string() : std::string();
        const j::Value transform(j::Object{{"position", j::Value(j::Array{j::Value(x), j::Value(1.6), j::Value(1.5)})}, {"rotation", json("[0.0, 0.0, 0.0, 1.0]")}, {"scale", json("[1.0, 1.0, 1.0]")}});
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"value", transform}})).ok);
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("MeshRenderer")}, {"value", obj({{"mesh", j::Value(mesh)}, {"material", j::Value(material)}})}})).ok);
        return id;
    }

private:
    void write_assets() {
        const std::string assets = p::join(dir.path(), "assets");
        JAGE_CHECK(p::create_directories(p::join(assets, "models")) && p::create_directories(p::join(assets, "materials")));
        a::Model model;
        a::MeshPrimitive cube = jage::renderer::make_cube(1.0f);
        cube.name = "Box";
        cube.material = 0;
        model.meshes = {a::MeshData{"Box", {cube}}};
        a::MaterialData red;
        red.name = "Red";
        red.base_color = {0.9f, 0.15f, 0.1f, 1};
        model.materials = {red};
        JAGE_CHECK(p::write_file(p::join(assets, "models/shapes.glb"), a::save_glb(model)));
        for (const bool clear : {false, true}) {
            sg::Graph g = sg::new_graph(clear ? "Clear blue" : "Blue", sg::TargetMaterial::Lit);
            if (clear) g.target.surface = sg::SurfaceType::Transparent;
            for (const std::string& b : g.fragment_blocks)
                if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") JAGE_CHECK(sg::set_input(g, b, 0, json("[0.1, 0.2, 0.9]"), error));
            const std::string name = clear ? "materials/clear" : "materials/blue";
            const j::Value material(j::Object{{"shader", j::Value("ShaderGraph")}, {"graph", j::Value(name + ".shadergraph.json")}, {"properties", j::Value(j::Object{})}});
            JAGE_CHECK(p::write_text(p::join(assets, name + ".shadergraph.json"), g.write()) && p::write_text(p::join(assets, name + ".material.json"), j::write(material)));
        }
        a::Database db(dir.path());
        JAGE_CHECK(db.open());
        db.scan();
        JAGE_CHECK(db.save());
        std::string base;
        for (const a::AssetRecord& r : db.records())
            for (const a::SubAsset& sub : r.subassets) {
                if (sub.name == "mesh:Box") mesh = sub.id.str();
                if (sub.name == "material:Red") base = sub.id.str();
            }
        const auto id_of = [&](const char* path) { const auto r = db.find_path(path); return r != nullptr ? r->id.str() : std::string(); };
        opaque = id_of("materials/blue.material.json");
        blended = id_of("materials/clear.material.json");
        JAGE_CHECK(!mesh.empty() && !base.empty() && !opaque.empty() && !blended.empty());
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(p::join(dir.path(), "scenes/main"), issues));
        sc::Entity& box = doc.create("Red box", {});
        box.components["Transform"] = json(R"({"position": [-1.8, 0.5, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
        box.components["MeshRenderer"] = obj({{"mesh", j::Value(mesh)}, {"material", j::Value(base)}});
        sc::Entity& sun = doc.create("Test sun", {});
        sun.components["Light"] = json(R"({"kind": "Directional", "color": [1.0, 1.0, 1.0, 1.0], "intensity": 1.2})");
        sun.components["Transform"] = json(R"({"position": [-2.0, 3.0, 1.0], "rotation": [-0.3, 0.5, 0.19, 0.79], "scale": [1.0, 1.0, 1.0]})");
        JAGE_CHECK(doc.save(p::join(dir.path(), "scenes/main"), issues));
    }
};

std::size_t differing(const Rgba& x, const Rgba& y) {
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < std::min(x.size(), y.size()); i += 4) n += std::abs(x[i] - y[i]) + std::abs(x[i + 1] - y[i + 1]) + std::abs(x[i + 2] - y[i + 2]) > 24 ? 1u : 0u;
    return n;
}

// A picture shown after the box's mesh and material were in: how many pixels it changed and the colour at the box's middle.
struct Seen {
    std::size_t changed = 0;
    std::array<int, 3> rgb{};
    [[nodiscard]] bool own() const { return rgb[2] > rgb[0] + 60; }
};
}  // namespace

// Bug: with an empty shader store the id pass drew what no other pass could yet: for as long as the programs were made, an object hid the grid
// behind a flat shape in the sky's colour. It stands in a plain surface now; what nothing stands for covers nothing.
JAGE_TEST(stand_ins, an_object_stands_plain_until_its_own_program_is_made) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    Window w;
    JAGE_CHECK(w.rests());
    const StoreBack back;
    const jage::test::TempDir store("editor-stand-ins-store", false);
    jage::shaders::set_cache_directory(store.path());  // no program of a graph is there
    for (const bool clear : {false, true}) {
        const std::string& material = clear ? w.blended : w.opaque;
        const float at[3] = {0, 1.6f, 1.5f};
        float x = 0, y = 0, depth = 0;
        JAGE_CHECK(ed::world_to_view(w.s.camera, static_cast<float>(kW), static_cast<float>(kH), at, x, y, depth));
        const std::size_t middle = (static_cast<std::size_t>(y) * kW + static_cast<std::size_t>(x)) * 4;
        const Rgba before = w.picture();
        jage::rhi::note_objects(true);
        const std::string placed = w.place(material, 0);
        std::vector<Seen> seen;
        std::uint64_t shown = w.view->stats().renders;
        const jage::test::HangDeadline deadline(120.0);
        while ((seen.empty() || !seen.back().own() || w.view->stale()) && deadline.open()) {
            const bool there = w.holds(material);
            JAGE_CHECK(w.frame());
            if (std::exchange(shown, w.view->stats().renders) == w.view->stats().renders) { p::sleep_ns(1'000'000); continue; }
            if (!there) continue;
            const Rgba px = w.picture();
            seen.push_back({differing(before, px), {px[middle], px[middle + 1], px[middle + 2]}});
        }
        std::size_t on_frame = 0;
        for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
            if (o.thread != p::current_thread_id() || !o.cause.starts_with("material ") || (o.kind != "shader" && !o.kind.ends_with("pipeline"))) continue;
            ++on_frame;
            std::printf("    made on the frame's thread: %s %s for %s\n", o.kind.c_str(), o.name.c_str(), o.cause.c_str());
        }
        jage::rhi::note_objects(false);
        JAGE_CHECK(on_frame == 0 && !seen.empty() && seen.back().own());
        if (seen.empty()) continue;
        const std::size_t whole = seen.back().changed;
        const auto waited = std::ranges::count_if(seen, [](const Seen& n) { return !n.own(); });
        std::printf("    %s: %d pictures before its own surface, the first changed %zu of %zu pixels, its middle %d %d %d; %llu frames held\n", clear ? "blended" : "opaque", static_cast<int>(waited),
                    seen.front().changed, whole, seen.front().rgb[0], seen.front().rgb[1], seen.front().rgb[2], static_cast<unsigned long long>(w.view->stats().held_frames));
        JAGE_CHECK(waited > 0 && whole > 400);
        for (const Seen& n : seen) {
            if (n.own()) JAGE_CHECK(n.changed * 10 >= whole * 9);
            else if (clear) JAGE_CHECK(n.changed * 20 <= whole);
            else JAGE_CHECK(n.changed * 10 >= whole * 9 && std::abs(n.rgb[0] - n.rgb[2]) < 40);
        }
        JAGE_CHECK(w.s.run("entity.delete", obj({{"id", j::Value(placed)}})).ok && w.rests());
    }
}

// A Scene view without water makes the water's first surface beside the frames it draws anyway; at rest it draws none for it.
JAGE_TEST(stand_ins, a_scene_view_without_water_makes_the_waters_first_surface_and_rests_without_a_frame_for_it) {
    if (!jage::test::require_native_backend("the Scene view")) return;
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    std::size_t on_frame = 0, beside = 0;
    {
        Window w;
        JAGE_CHECK(w.rests());
        for (int i = 0; i < 20; ++i, p::sleep_ns(1'000'000)) JAGE_CHECK(w.frame());  // what the editor's own start still brings
        JAGE_CHECK(w.rests());
        const jage::renderer::Renderer* r = w.view->renderer();
        JAGE_CHECK(r != nullptr);
        if (r == nullptr) { jage::rhi::note_objects(false); return; }
        const std::uint64_t rested = w.view->stats().renders;
        const bool comes = r->plain_water_comes();
        for (int i = 0; i < 60; ++i, p::sleep_ns(1'000'000)) JAGE_CHECK(w.frame() && !w.view->stale());
        JAGE_CHECK(w.view->stats().renders == rested && r->plain_water_comes() == comes);
        // somebody turns the camera a little
        double x = 0;
        for (const jage::test::HangDeadline deadline(120.0); r->plain_water_comes() && deadline.open(); p::sleep_ns(1'000'000)) {
            x = x == 0 ? 0.05 : 0;
            JAGE_CHECK(w.s.run("view.camera", obj({{"x", j::Value(x)}, {"y", j::Value(1.5)}, {"z", j::Value(6.0)}})).ok && w.frame());
        }
        JAGE_CHECK(!r->plain_water_comes() && w.rests());
        for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects())
            if (o.kind == "pipeline" && o.name == "renderer-" + std::string(jage::renderer::kJageWater)) ++(o.thread == p::current_thread_id() ? on_frame : beside);
        std::printf("    %zu water pipelines on the frame's thread, %zu beside it; the view rested through 60 frames with the surface %s\n", on_frame, beside, comes ? "still to come" : "made");
    }
    jage::rhi::note_objects(false);
    JAGE_CHECK(on_frame == 0 && beside == 1);
}

// Play in the Game view over the blue box with an empty store and the set the engine brings; its worker makes a program only when the test steps it.
struct HeldPlay {
    Window w;
    StoreBack back;
    jage::test::TempDir store{"editor-stand-ins-play-store", false};
    jage::renderer::Renderer* renderer = nullptr;
    const jage::test::HangDeadline deadline{120.0};

    HeldPlay() {
        JAGE_CHECK(w.rests());
        jage::shaders::set_cache_directory(store.path());
        jage::shaders::set_shipped_directory(JAGE_TEST_SHIPPED_SHADERS);  // the passes' own programs, which a play does wait for
        const std::uint64_t compiled = jage::shaders::compiled_here();
        const ed::CommandResult camera = w.s.run("entity.create", obj({{"name", j::Value("Camera")}}));
        const std::string id = camera.ok ? camera.value.find("created")->as_string() : std::string();
        JAGE_CHECK(w.s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"value", json(R"({"position": [0.0, 1.5, 6.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})")}})).ok);
        JAGE_CHECK(w.s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Camera")}, {"value", j::Value(j::Object{})}})).ok);
        (void)w.place(w.opaque, 0);
        JAGE_CHECK(w.s.run("window.show", obj({{"panel", j::Value("game")}})).ok && w.app->frame(1.0f / 60) && w.s.run("play.start").ok);
        hold();
        while ((!w.s.playing() || w.s.play_starting()) && deadline.open()) { JAGE_CHECK(w.app->frame(1.0f / 60)); hold(); p::sleep_ns(1'000'000); }
        std::printf("    %llu programs compiled on this machine until the play began\n", static_cast<unsigned long long>(jage::shaders::compiled_here() - compiled));
        JAGE_CHECK(renderer != nullptr && w.s.playing() && !w.s.play_starting());
    }
    [[nodiscard]] std::uint64_t left() const { return renderer->off_frame_work().unfinished; }
    void release() {
        while ((renderer->step_threaded_pipelines() || left() != 0) && deadline.open()) JAGE_CHECK(w.app->frame(1.0f / 60));
    }

private:
    void hold() {
        jage::player::Host* h = ed::game_view(w.s).host();
        jage::renderer::Renderer* r = h != nullptr ? h->renderer() : nullptr;
        if (r == nullptr || r == renderer) return;
        JAGE_CHECK(r->threaded_pipelines());
        r->set_threaded_pipelines(false);
        r->set_threaded_pipelines(true, 0, jage::renderer::Renderer::kWorkerSteps);
        renderer = r;
    }
};

// Play's first picture does not wait for the programs of its surfaces: the game runs on under plain ones, and each gets its own look when it is made.
JAGE_TEST(stand_ins, a_play_begins_before_its_surfaces_programs_are_made) {
    if (!jage::test::require_native_backend("the Game view")) return;
    HeldPlay play;
    if (play.renderer == nullptr) return;
    const std::uint64_t left = play.left(), plain = play.renderer->stats().stand_in_draws, begun = play.w.s.play_frames();
    for (int i = 0; i < 3; ++i) JAGE_CHECK(play.w.app->frame(1.0f / 60));
    play.release();
    const std::uint64_t meanwhile = play.w.s.play_frames() - begun;
    for (int i = 0; i < 4; ++i) JAGE_CHECK(play.w.app->frame(1.0f / 60));
    std::printf("    play began with %llu programs in the making and %llu plain draws; %llu frames of play until the last was made, %u plain draws after it\n", static_cast<unsigned long long>(left),
                static_cast<unsigned long long>(plain), static_cast<unsigned long long>(meanwhile), play.renderer->stats().stand_in_draws);
    JAGE_CHECK(left > 0 && plain > 0 && meanwhile > 0 && play.renderer->stats().stand_in_draws == 0);
    JAGE_CHECK(play.w.s.run("play.stop").ok);
}

// The view on the screen goes on with plain surfaces; a picture somebody asks for is taken only when every surface has its own.
JAGE_TEST(stand_ins, a_picture_asked_for_waits_for_the_programs_of_its_surfaces) {
    if (!jage::test::require_native_backend("the Game view")) return;
    HeldPlay play;
    if (play.renderer == nullptr) return;
    ed::Session& s = play.w.s;
    ed::CommandResult asked = s.run("game.render", obj({{"out", j::Value("held.png")}, {"width", j::Value(static_cast<std::int64_t>(kW))}, {"height", j::Value(static_cast<std::int64_t>(kH))}}));
    const j::Value* names = asked.value.find("waits");
    JAGE_CHECK(asked.ok && asked.later != nullptr && names != nullptr && names->as_string().find("shaders") != std::string::npos);
    if (asked.later == nullptr) return;
    ed::CommandResult answer;
    const std::uint64_t begun = s.play_frames();
    int early = 0;
    for (int i = 0; i < 20; ++i) { JAGE_CHECK(play.w.app->frame(1.0f / 60)); early += asked.later(s, answer) ? 1 : 0; }
    const std::uint64_t held = play.left(), played = s.play_frames() - begun;
    JAGE_CHECK(early == 0 && held > 0 && played > 0 && !p::exists(p::join(play.w.dir.path(), "held.png")));
    if (early != 0) return;
    play.release();
    while (!asked.later(s, answer) && play.deadline.open()) JAGE_CHECK(play.w.app->frame(1.0f / 60));
    JAGE_CHECK(answer.ok && answer.value.find("out") != nullptr && answer.value.find("lacks") == nullptr);
    std::vector<std::uint8_t> png;
    a::Image image;
    JAGE_CHECK(answer.ok && p::read_file(p::join(play.w.dir.path(), "held.png"), png) && a::decode_png(png, image, play.w.error) && image.width == kW && image.height == kH);
    if (image.pixels.size() != std::size_t{kW} * kH * 4) return;
    const std::uint8_t* middle = &image.pixels[(std::size_t{kH} / 2 * kW + kW / 2) * 4];
    std::printf("    %llu programs held back through %llu frames of play without a picture; then its middle is %d %d %d\n", static_cast<unsigned long long>(held), static_cast<unsigned long long>(played), middle[0], middle[1], middle[2]);
    JAGE_CHECK(middle[2] > middle[0] + 60);
    JAGE_CHECK(s.run("play.stop").ok);
}

// An engine brings the stand-ins compiled: with an empty store each of their stages is answered by that set, and the renderer asks for no other.
JAGE_TEST(stand_ins, the_engines_own_set_answers_each_of_their_stages) {
    if (!jage::test::require_native_backend("the stand-in surfaces")) return;
    const std::string set = JAGE_TEST_SHIPPED_SHADERS;
    jage::build::StartSet brought;
    std::string unread;
    const bool reads = jage::build::read_start_set(set, brought, &unread);
    JAGE_CHECK(reads);
    if (!reads) { std::printf("    %s\n", unread.c_str()); return; }
    if (brought.programs == 0) { std::printf("    %s\n", jage::build::start_set_line(brought).c_str()); return; }
    const std::unique_ptr<jage::rhi::Device> device = jage::test::try_create_native_device("editor-stand-ins", true);
    if (!jage::test::require_graphics_device(device, "the stand-in surfaces")) return;
    jage::renderer::Renderer r(*device);
    std::string error;
    JAGE_CHECK(r.init(error));
    const StoreBack back;
    const jage::test::TempDir store("editor-stand-ins-set", false);
    jage::shaders::set_cache_directory(store.path());
    jage::shaders::set_shipped_directory(set);
    const std::uint64_t compiled = jage::shaders::compiled_here(), answered = jage::shaders::shipped_hits();
    JAGE_CHECK(r.make_stand_in_surfaces());
    const std::uint64_t asked = jage::shaders::shipped_hits() - answered;
    std::printf("    %llu stages from the set, %llu compiled\n", static_cast<unsigned long long>(asked), static_cast<unsigned long long>(jage::shaders::compiled_here() - compiled));
    const jage::shaders::Target target = jage::rhi::shader_target(*device);
    const std::vector<jage::shaders::CompileRequest> water = jage::renderer::plain_water_requests(target);
    JAGE_CHECK(!water.empty() && asked + water.size() == jage::renderer::stand_in_requests(target).size() && jage::shaders::compiled_here() == compiled);
    // the plain water's are asked for by the frames after a start, or by the water in one
    const std::uint64_t others = jage::shaders::shipped_hits();
    for (const jage::shaders::CompileRequest& q : water) JAGE_CHECK(jage::shaders::compile(q).ok);
    JAGE_CHECK(jage::shaders::shipped_hits() == others + water.size() && jage::shaders::compiled_here() == compiled);
}
