// The Scene view's clock while editing: Animate, set times, the particles of the edited world and the idle editor (manual 14, "View clock"); the light,
// effects and brightness the view draws with (manual 14, "Light, effects and brightness").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/frame_thread.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/view_look.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/foreground.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/vfx/vfx.hpp"
#include "jage/weather/render.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {
constexpr std::uint32_t kW = 320, kH = 180;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }

// The player's particle fixture: a fire of a project particle asset over the ground, the scene clipmap off.
bool copy_fire(const std::string& dir) {
    const std::string fixture = std::string(JAGE_REPO_ROOT) + "/engine/player/tests/fixtures/particles";
    for (const char* file : {"project.json", "assets.manifest.json", "assets/vfx/drip.particles.json", "assets/materials/drip.material.json", "scenes/Main/scene.json",
                             "scenes/Main/objects/aaaaab.json", "scenes/Main/objects/aaaaac.json", "scenes/Empty/scene.json", "scenes/Empty/objects/aaaaab.json"}) {
        std::vector<std::uint8_t> bytes;
        const std::string to = p::join(dir, file);
        if (!p::read_file(p::join(fixture, file), bytes) || !p::create_directories(p::parent_path(to)) || !p::write_file(to, bytes)) return false;
    }
    return true;
}

void frame_fire(ed::Session& s) {
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(1.0)}, {"z", j::Value(4.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(50.0)}})).ok);
}

std::vector<std::uint8_t> picture(ed::SceneView& view) {
    std::string error;
    for (int i = 0; i < 400 && view.stale(); ++i) JAGE_CHECK(view.render_now(error));
    std::vector<std::uint8_t> px;
    JAGE_CHECK(view.read_display(px, error) && px.size() == std::size_t{kW} * kH * 4);
    return px;
}

std::size_t fire_pixels(const std::vector<std::uint8_t>& px) {
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < px.size(); i += 4) if (px[i] > 150 && px[i] > px[i + 1] + 40 && px[i + 2] < 100) ++n;
    return n;
}

j::Value json(const char* text) { j::Value v; j::ParseError e; JAGE_CHECK(j::parse(text, v, e)); return v; }

// The fire under a sky with raymarched clouds, a fog layer and rain, beside a lake, seen through a metering camera. The air is thin enough for the
// clouds to show through it: in the neutral light nothing else tells a view with them from one without.
void add_weather(const std::string& dir) {
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    JAGE_CHECK(doc.load(p::join(dir, "scenes/Main"), issues));
    const auto entity = [&](const char* name, const char* type, const char* component, const char* transform = nullptr) {
        jage::scene::Entity& e = doc.create(name, {});
        e.components[type] = json(component);
        if (transform != nullptr) e.components["Transform"] = json(transform);
    };
    entity("Sun", "Light", R"({"kind": "Directional", "intensity": 90000.0})", R"({"position": [0.0, 5.0, 0.0], "rotation": [-0.3, 0.5, 0.19, 0.79], "scale": [1.0, 1.0, 1.0]})");
    entity("Sky", "Sky", R"({"time_of_day": 10.0})");
    entity("Weather", "Weather", R"({"preset": "Custom", "wind_speed": 8.0, "cloud_coverage": 0.7, "cloud_density": 0.6, "cloud_tier": "Volumetric", "rain": 0.1, "rain_source": "Everywhere", "fog_density": 0.0001, "fog_layer_density": 0.006, "fog_layer_height": 20.0})");
    entity("Lake", "Water", R"({"kind": "Lake", "size": [12.0, 1.0, 12.0]})", R"({"position": [0.0, -0.5, 0.0], "rotation": [0.0, 0.0, 0.0, 1.0], "scale": [1.0, 1.0, 1.0]})");
    jage::scene::Entity* camera = nullptr;
    for (const jage::scene::LocalId id : doc.roots()) if (jage::scene::Entity* e = doc.find(id); e != nullptr && e->components.contains("Camera")) camera = e;
    JAGE_CHECK(camera != nullptr);
    if (camera != nullptr) camera->components["Camera"] = json(R"({"$v": 2, "fov": 60.0, "main": true, "exposure_mode": "Auto", "ev100": 14.0, "post_processing": true})");
    JAGE_CHECK(doc.save(p::join(dir, "scenes/Main"), issues));
}

// The names of the passes the last frame ran, sorted.
std::vector<std::string> passes(const ed::SceneView& view) {
    std::vector<std::string> out;
    if (view.graph() == nullptr) return out;
    for (const jage::rendergraph::PassStats& x : view.graph()->frame_data().passes) if (!x.culled) out.push_back(x.name);
    std::ranges::sort(out);
    return out;
}
std::string missing_from(const std::vector<std::string>& all, const std::vector<std::string>& some) {
    std::vector<std::string> gone;
    std::ranges::set_difference(all, some, std::back_inserter(gone));
    std::string out;
    for (const std::string& name : gone) out += (out.empty() ? "" : ", ") + name;
    return out.empty() ? "none" : out;
}
bool any_starts_with(const std::vector<std::string>& names, std::string_view start) { return std::ranges::any_of(names, [&](const std::string& n) { return n.starts_with(start); }); }
// The share of the pixels a channel of which is more than `by` steps off.
double off_share(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, int by) {
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < a.size() && i + 3 < b.size(); i += 4) n += std::max({std::abs(a[i] - b[i]), std::abs(a[i + 1] - b[i + 1]), std::abs(a[i + 2] - b[i + 2])}) > by ? 1 : 0;
    return static_cast<double>(n) / static_cast<double>(std::max<std::size_t>(a.size() / 4, 1));
}
ed::CommandResult set_effect(ed::Session& s, const char* effect, bool on) { return s.run("view.effects", obj({{"effect", j::Value(effect)}, {"on", j::Value(on)}})); }
}  // namespace

// Animate plays the scene's effects in the view; off, the picture, the document and its undo stand as if it never ran.
JAGE_TEST(view_clock, animate_plays_the_effects_and_off_gives_the_still_picture_back) {
    if (!jage::test::require_native_backend("the scene view's clock")) return;
    jage::test::TempDir dir("editor-view-clock", false);
    JAGE_CHECK(copy_fire(dir.path()));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(dir.path(), error) && s.open_scene("Main", error) != nullptr);
    frame_fire(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    const std::vector<std::uint8_t> still = picture(view);
    const std::uint64_t sequence = s.active()->undo->sequence();
    JAGE_CHECK(fire_pixels(still) == 0 && !view.stale() && !view.needs_frames() && s.run("view.clock").value.find("time")->as_double() == 0);
    const std::size_t entities = ed::edit_mirror(s).world()->entity_count();

    view.want(kW, kH);
    JAGE_CHECK(s.run("view.animate", obj({{"on", j::Value(true)}})).ok && view.needs_frames());
    const std::uint64_t whole = view.stats().id_frames;
    for (int i = 0; i < 60; ++i) { view.advance_clock(1.0f / 60); JAGE_CHECK(view.stale() && view.render_now(error, false)); }
    JAGE_CHECK(view.stats().id_frames == whole + 60);  // what hides the ground grid behind water and objects
    const ed::CommandResult ran = s.run("view.clock");
    std::vector<std::uint8_t> px;
    JAGE_CHECK(view.read_display(px, error));
    std::printf("    after 1 s: %zu fire pixels, %lld particles, clock %.3f ms\n", fire_pixels(px), static_cast<long long>(ran.value.find("particles")->as_int()), ran.value.find("clock_ms")->as_double());
    JAGE_CHECK(fire_pixels(px) >= 200 && ran.value.find("particles")->as_int() >= 20 && std::fabs(ran.value.find("time")->as_double() - 1) < 1e-3);

    JAGE_CHECK(s.run("view.animate", obj({{"on", j::Value(false)}})).ok);
    JAGE_CHECK(picture(view) == still && !view.stale() && !view.needs_frames());
    JAGE_CHECK(ed::edit_mirror(s).world()->entity_count() == entities && jage::vfx::system_of(*ed::edit_mirror(s).world()) == nullptr);
    JAGE_CHECK(!s.has_unsaved_changes() && s.active()->undo->sequence() == sequence);
}

// A set time gives the same picture every time, and it stands.
JAGE_TEST(view_clock, a_set_time_draws_the_same_picture_again) {
    if (!jage::test::require_native_backend("the scene view's clock")) return;
    jage::test::TempDir dir("editor-view-clock-time", false);
    JAGE_CHECK(copy_fire(dir.path()));
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(dir.path(), error) && s.open_scene("Main", error) != nullptr);
    frame_fire(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    (void)picture(view);
    JAGE_CHECK(s.run("view.clock", obj({{"time", j::Value(1.5)}})).ok && !s.view_animate);
    const std::vector<std::uint8_t> first = picture(view);
    JAGE_CHECK(fire_pixels(first) >= 200 && !view.stale() && !view.needs_frames());
    JAGE_CHECK(s.run("view.clock", obj({{"time", j::Value(0.2)}})).ok && picture(view) != first);
    JAGE_CHECK(s.run("view.clock", obj({{"time", j::Value(1.5)}})).ok && picture(view) == first);
    JAGE_CHECK(!s.run("view.clock", obj({{"time", j::Value(-1.0)}})).ok && !s.run("view.animate", obj({{"on", j::Value(1.0)}})).ok);
}

// Each effect goes alone, in the scene's light and in the neutral one, and comes back; its passes go with it, and with all off no effect has one left.
JAGE_TEST(view_clock, each_effect_of_the_view_goes_alone_and_takes_its_passes_along) {
    if (!jage::test::require_native_backend("the scene view's effects")) return;
    jage::test::TempDir dir("editor-view-look", false);
    JAGE_CHECK(copy_fire(dir.path()));
    add_weather(dir.path());
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(dir.path(), error) && s.open_scene("Main", error) != nullptr && s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(1.0)}, {"z", j::Value(4.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(0.15)}, {"fov", j::Value(60.0)}})).ok);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    JAGE_CHECK(s.run("view.brightness", obj({{"mode", j::Value("fixed")}})).ok && s.run("view.clock", obj({{"time", j::Value(1.5)}})).ok);
    const std::uint64_t steps = s.active()->undo->sequence();
    for (const char* light : {"game", "neutral"}) {
        JAGE_CHECK(s.run("view.light", obj({{"light", j::Value(light)}})).ok);
        const std::vector<std::uint8_t> whole = picture(view);
        const std::vector<std::string> all = passes(view);
        std::printf("    %s light: all effects, %zu passes\n", light, all.size());
        const jage::weather::RenderStats drawn = jage::weather::render_stats(*view.renderer());
        JAGE_CHECK(drawn.volumetric_clouds && drawn.rain && s.run("view.clock").value.find("particles")->as_int() > 0);
        for (const ed::ViewEffectInfo& e : ed::kViewEffects) {
            const std::string id(e.id);
            JAGE_CHECK(set_effect(s, id.c_str(), false).ok);
            const std::vector<std::uint8_t> without = picture(view);
            const std::vector<std::string> left = passes(view);
            const jage::weather::RenderStats now = jage::weather::render_stats(*view.renderer());
            const std::int64_t particles = s.run("view.clock").value.find("particles")->as_int();
            JAGE_CHECK(set_effect(s, id.c_str(), true).ok);
            const double gone = off_share(whole, without, 2), back = off_share(whole, picture(view), 2);
            std::printf("      without %s: %.3f of the picture, %zu passes, gone: %s, come: %s; back: %.4f off\n", id.c_str(), gone, left.size(), missing_from(all, left).c_str(), missing_from(left, all).c_str(), back);
            JAGE_CHECK(gone > 0.001 && back < 0.0005 && left.size() <= all.size());
            JAGE_CHECK(now.volumetric_clouds == (id != "clouds") && now.rain == (id != "precipitation") && (particles == 0) == (id == "particles"));
            if (id == "clouds") JAGE_CHECK(left.size() < all.size());
            if (id == "post") JAGE_CHECK(missing_from(all, left) != "none");
        }
        JAGE_CHECK(s.run("view.effects", obj({{"on", j::Value(false)}})).ok);
        const std::vector<std::uint8_t> bare = picture(view);
        const std::vector<std::string> left = passes(view);
        std::printf("      without all: %.3f of the picture, %zu passes, gone: %s\n", off_share(whole, bare, 2), left.size(), missing_from(all, left).c_str());
        const jage::weather::RenderStats now = jage::weather::render_stats(*view.renderer());
        JAGE_CHECK(!now.volumetric_clouds && !now.layer_clouds && !now.rain && left.size() < all.size());
        for (const char* start : {"vfx", "exposure-", "light-shafts", "fog-lights", "Weather Clouds", "Weather Rain"}) JAGE_CHECK(!any_starts_with(left, start));
        for (const char* mode : {"shaded-wireframe", "lighting"}) {
            JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value(mode)}})).ok);
            const std::vector<std::uint8_t> off = picture(view);
            JAGE_CHECK(s.run("view.effects", obj({{"on", j::Value(true)}})).ok);
            JAGE_CHECK(off_share(off, picture(view), 2) > 0.01 && s.run("view.effects", obj({{"on", j::Value(false)}})).ok);
        }
        JAGE_CHECK(s.run("view.draw_mode", obj({{"mode", j::Value("shaded")}})).ok && off_share(picture(view), bare, 2) < 0.0005);
        JAGE_CHECK(s.run("view.effects", obj({{"on", j::Value(true)}})).ok);
    }
    JAGE_CHECK(!s.has_unsaved_changes() && s.active()->undo->sequence() == steps);
}

// The neutral light changes the light alone: the sky behind the scene stays to the last step.
JAGE_TEST(view_clock, the_neutral_light_leaves_the_sky_and_the_brightness_as_they_are) {
    if (!jage::test::require_native_backend("the scene view's light")) return;
    jage::test::TempDir dir("editor-view-look-light", false);
    JAGE_CHECK(copy_fire(dir.path()));
    add_weather(dir.path());
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(dir.path(), error) && s.open_scene("Main", error) != nullptr && s.run("view.overlays", obj({{"enabled", j::Value(false)}})).ok);
    frame_fire(s);
    ed::SceneView& view = ed::scene_view(s);
    view.set_size(kW, kH);
    s.view_look = ed::first_view_look();
    s.touch("tool");
    const std::vector<std::uint8_t> game = picture(view);
    const double ev = static_cast<double>(view.renderer()->stats().exposure_ev100);
    JAGE_CHECK(s.run("view.light", obj({{"light", j::Value("neutral")}})).ok);
    const std::vector<std::uint8_t> neutral = picture(view);
    const std::size_t sky = std::size_t{kW} * 4 * (kH / 4);  // the quarter above the lake
    int widest = 0;
    for (std::size_t i = 0; i < sky; ++i) widest = std::max(widest, std::abs(game[i] - neutral[i]));
    std::printf("    the sky: %d steps at most; the picture: %.3f off; EV100 %.2f and %.2f\n", widest, off_share(game, neutral, 2), ev, static_cast<double>(view.renderer()->stats().exposure_ev100));
    JAGE_CHECK(widest <= 1 && game != neutral && static_cast<double>(view.renderer()->stats().exposure_ev100) == ev && !view.renderer()->stats().exposure_auto);
    JAGE_CHECK(s.run("view.brightness", obj({{"mode", j::Value("game")}})).ok);
    (void)picture(view);
    JAGE_CHECK(view.renderer()->stats().exposure_auto);
}

// A window that was never set starts with light and sky alone; every choice, the button's set included, is there after a restart; today's neutral light goes over.
JAGE_TEST(view_clock, the_views_look_starts_plain_in_a_window_and_is_kept_per_project) {
    if (!jage::test::require_native_backend("the scene view's look")) return;
    jage::test::TempDir dir("editor-view-look-kept", false);
    JAGE_CHECK(copy_fire(dir.path()));
    std::string error;
    const auto open = [&](ed::Session& s, bool window) {
        s.autosave_enabled = false;
        s.frame_loop = s.open_world_in_background = window;
        JAGE_CHECK(s.open_project(dir.path(), error) && s.open_scene("Main", error) != nullptr);
    };
    const auto end = [&](ed::Session& s) { JAGE_CHECK(!s.has_unsaved_changes() && s.save_preferences(error)); s.shutdown(); };
    const auto shown = [](const ed::Session& s) { std::string out; for (const bool on : s.view_look.on) out += on ? '1' : '0'; return out + (ed::view_brightness_fixed(s) ? " fixed" : " game") + (s.view_neutral ? " neutral" : " scene") + (s.view_animate ? " runs" : ""); };
    const auto button = [](ed::Session& s) { JAGE_CHECK(s.run("view.effects", ed::person_params("view.effects", j::Value(j::Object{}))).ok); };
    std::string file;
    { ed::Session s; open(s, false); file = s.preferences_file(); JAGE_CHECK(shown(s) == "1111111 game scene" && !s.view_look.kept); s.shutdown(); }
    {
        ed::Session s;
        open(s, true);
        JAGE_CHECK(shown(s) == "1000000 fixed scene" && !ed::view_effects_on(s));
        button(s);
        JAGE_CHECK(shown(s) == "1111111 fixed scene runs");
        JAGE_CHECK(set_effect(s, "post", false).ok && set_effect(s, "fog", false).ok && s.run("view.brightness", obj({{"mode", j::Value("game")}})).ok);
        JAGE_CHECK(shown(s) == "1101011 game scene runs");
        button(s);
        JAGE_CHECK(shown(s) == "0000000 game scene" && !ed::view_effects_on(s));
        end(s);
    }
    {
        ed::Session s;
        open(s, true);
        JAGE_CHECK(shown(s) == "0000000 game scene");
        button(s);
        JAGE_CHECK(shown(s) == "1101011 game scene runs");
        // without anything that moves the clock stands; the camera's own choice yields to the switch
        JAGE_CHECK(set_effect(s, "particles", false).ok && s.view_animate && set_effect(s, "motion", false).ok && !s.view_animate);
        JAGE_CHECK(s.run("view.exposure", obj({{"post", j::Value("on")}})).ok && ed::view_effect_on(s, ed::ViewEffect::Post));
        JAGE_CHECK(set_effect(s, "post", false).ok && !ed::view_effect_on(s, ed::ViewEffect::Post) && s.camera.post == ed::PostChoice::Scene);
        JAGE_CHECK(!s.run("view.effects", obj({{"effect", j::Value("bloom")}})).ok && !s.run("view.brightness", obj({{"mode", j::Value("dark")}})).ok);
        s.view_neutral = true;
        end(s);
    }
    // the preferences as they were before each effect had a switch
    std::string text;
    j::Value kept;
    j::ParseError bad;
    JAGE_CHECK(!file.empty() && p::read_text(file, text) && j::parse(text, kept, bad));
    j::Value* tools = kept.find("scene_tools");
    JAGE_CHECK(tools != nullptr && tools->find("look") != nullptr);
    if (tools == nullptr) return;
    std::erase_if(tools->as_object(), [](const auto& field) { return field.first == "look"; });
    // neutral light showed no choice of the camera
    j::Value* cameras = kept.find("cameras");
    JAGE_CHECK(cameras != nullptr && !cameras->as_object().empty());
    if (cameras == nullptr) return;
    for (auto& [name, camera] : cameras->as_object()) for (auto& [key, value] : camera.as_object()) {
        if (key == "exposure") value = j::Value("auto");
        if (key == "post") value = j::Value("on");
    }
    JAGE_CHECK(p::write_text(file, j::write(kept)));
    ed::Session s;
    open(s, true);
    JAGE_CHECK(shown(s) == "0000000 fixed neutral");
    JAGE_CHECK(s.camera.exposure == ed::ExposureChoice::Scene && s.camera.post == ed::PostChoice::Scene);
    s.shutdown();
}

// A switch makes no shader and no pipeline on the window's frame: they were made ahead, or are made beside the frames while the old picture stands.
JAGE_TEST(view_clock, a_switch_of_the_views_look_makes_no_pipeline_on_a_frame) {
    if (!jage::test::require_native_backend("the scene view's switches")) return;
    jage::test::TempDir dir("editor-view-look-pipelines", false);
    JAGE_CHECK(copy_fire(dir.path()));
    add_weather(dir.path());
    const bool batch = p::batch_mode();
    p::set_batch_mode(false);
    {
        ed::Session s;
        s.autosave_enabled = false;
        ed::EditorApp app(s, true);
        std::string error;
        JAGE_CHECK(app.init(error));
        s.open_world_in_background = true;
        JAGE_CHECK(s.in_window() && s.open_project(dir.path(), error) && s.open_scene("Main", error) != nullptr);
        ed::SceneView& view = ed::scene_view(s);
        view.set_size(kW, kH);
        const jage::test::HangDeadline deadline(240);
        int on_frame = 0, beside = 0;
        const char* what = "the opening";
        const auto settle = [&] {
            for (int i = 0; (i < 4 || view.renderer() == nullptr || view.stale()) && deadline.open(); ++i) {
                JAGE_CHECK(app.frame(1.0f / 60.0f));
                const jage::core::FrameThread paint("the editor's paint");
                std::string why;
                if (view.shaders_ready() && view.stale()) JAGE_CHECK(view.render_now(why, false));
                for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
                    if (o.kind != "shader" && !o.kind.ends_with("pipeline")) continue;
                    const bool here = o.thread == p::current_thread_id();
                    ++(here ? on_frame : beside);
                    if (here) std::printf("    %s, on a frame: %s %s\n", what, o.kind.c_str(), o.name.c_str());
                }
                if (s.view_animate) JAGE_CHECK(s.run("view.animate", obj({{"on", j::Value(false)}})).ok);  // a running clock never settles
                p::sleep_ns(2'000'000);
            }
        };
        jage::rhi::note_objects(true);
        (void)jage::rhi::take_noted_objects();  // those of the tests before it
        settle();
        on_frame = 0;
        for (const char* light : {"game", "neutral"}) {
            what = light;
            JAGE_CHECK(s.run("view.light", obj({{"light", j::Value(light)}})).ok);
            settle();
            for (const bool on : {true, false})
                for (const ed::ViewEffectInfo& e : ed::kViewEffects) {
                    what = e.id.data();
                    JAGE_CHECK(set_effect(s, e.id.data(), on).ok);
                    settle();
                }
        }
        what = "brightness";
        for (const char* mode : {"game", "fixed"}) { JAGE_CHECK(s.run("view.brightness", obj({{"mode", j::Value(mode)}})).ok); settle(); }
        jage::rhi::note_objects(false);
        std::printf("    on a frame %d, beside them %d\n", on_frame, beside);
        JAGE_CHECK(on_frame == 0 && deadline.open());
        s.shutdown();
    }
    p::set_batch_mode(batch);
}

// The windowed loop: frames come while Animate runs and the Scene tab shows, and the editor waits again once it is off.
JAGE_TEST(view_clock, the_loop_runs_only_while_animate_is_on_and_the_view_shows) {
    if (!jage::test::require_native_backend("the offscreen editor's scene view")) return;
    jage::test::TempDir dir("editor-view-clock-loop", false);
    JAGE_CHECK(copy_fire(dir.path()));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    const bool opened = app.init(error) && app.open_project(dir.path(), error);
    JAGE_CHECK(opened);
    if (!opened) return;
    app.set_size(1280, 800);
    std::vector<std::uint8_t> pixels;
    const auto frame = [&] { return app.frame(0.016f) && app.screenshot(pixels, error); };
    JAGE_CHECK(frame() && frame());
    ed::SceneView& view = ed::scene_view(s);
    JAGE_CHECK(view.wanted() && !view.animating());
    JAGE_CHECK(app.main_window().doc != nullptr && app.main_window().doc->root().find("viewport-animate") != nullptr);
    JAGE_CHECK(s.run("view.animate").ok && !s.view_animate && !view.needs_frames());  // a call without arguments only reads
    JAGE_CHECK(s.run("view.animate", obj({{"toggle", j::Value(true)}})).ok && s.view_animate && frame() && view.needs_frames());
    const double at = view.clock().seconds();
    JAGE_CHECK(frame() && view.clock().seconds() > at);
    view.set_in_front(false);
    const double rest = view.clock().seconds();
    view.advance_clock(0.1f);
    JAGE_CHECK(view.clock().seconds() == rest && !view.stale() && !view.needs_frames() && view.frame_time_text().find("clock rests") != std::string::npos);
    JAGE_CHECK(s.run("view.clock").value.find("rests")->as_bool());
    view.set_in_front(true);
    view.advance_clock(0.1f);
    JAGE_CHECK(view.clock().seconds() > rest && view.needs_frames());
    JAGE_CHECK(s.save_preferences(error) && s.load_preferences() && s.view_animate);
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("game")}})).ok && frame());
    const double hidden = view.clock().seconds();
    JAGE_CHECK(frame() && view.clock().seconds() == hidden && !view.needs_frames());
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok && frame() && view.needs_frames());
    JAGE_CHECK(s.run("view.animate", obj({{"toggle", j::Value(true)}})).ok && !s.view_animate && frame() && view.clock().seconds() == 0);
    for (int i = 0; i < 60 && view.stale(); ++i) JAGE_CHECK(frame());
    JAGE_CHECK(!view.needs_frames());
}

// Bug: a client's picture of a Scene view at rest never came: the frame drew the view for what was stale in it, and the call waited for that frame
JAGE_TEST(view_clock, a_client_gets_the_picture_of_a_view_at_rest_and_the_editor_rests_again) {
    if (!jage::test::require_native_backend("the offscreen editor's scene view")) return;
    jage::test::TempDir dir("editor-view-rest-picture", false);
    JAGE_CHECK(copy_fire(dir.path()));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    const bool opened = app.init(error) && app.open_project(dir.path(), error);
    JAGE_CHECK(opened);
    if (!opened) return;
    app.set_size(1280, 800);
    JAGE_CHECK(s.run("view.animate", obj({{"on", j::Value(false)}})).ok);
    ed::SceneView& view = ed::scene_view(s);
    std::vector<std::uint8_t> pixels;
    // the picture of the window draws the panel, so the view counts as shown
    const auto rests = [&] {
        const jage::test::HangDeadline deadline(60);
        do JAGE_CHECK(app.frame(0.016f) && app.screenshot(pixels, error)); while (view.needs_frames() && deadline.open());
        return view.wanted() && !view.needs_frames();
    };
    JAGE_CHECK(rests());
    ed::McpServer mcp(s);
    mcp.take_seat(1);
    const char* const render = R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"viewport.render","arguments":{"width":64,"height":36}}})";
    const char* const pick = R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"viewport.pick","arguments":{"x":32,"y":18,"width":64,"height":36,"mode":"none"}}})";
    int asked = 0;
    for (const char* const call : {render, render, pick}) {
        const std::uint64_t before = view.stats().renders;
        JAGE_CHECK(mcp.handle(call).empty());
        std::vector<std::string> answers;
        const jage::test::HangDeadline deadline(60);
        while (answers.empty() && deadline.open()) {
            JAGE_CHECK(app.frame(0.016f));
            for (std::string& a : mcp.poll()) answers.push_back(std::move(a));
            p::sleep_ns(1'000'000);
        }
        const std::uint64_t drawn = view.stats().renders - before;
        std::printf("    call %d: %llu frames of the view, %.200s\n", ++asked, static_cast<unsigned long long>(drawn), answers.empty() ? "no answer" : answers[0].c_str());
        JAGE_CHECK(answers.size() == 1 && answers[0].find("\"isError\":false") != std::string::npos);
        if (answers.empty()) return;
        if (asked == 2) JAGE_CHECK(drawn >= 1 && drawn <= 5);  // its pipelines are there since the first
        JAGE_CHECK(rests());
        const std::uint64_t rest = view.stats().renders;
        for (int i = 0; i < 10; ++i) JAGE_CHECK(app.frame(0.016f) && mcp.poll().empty());
        JAGE_CHECK(view.stats().renders == rest && !view.needs_frames());
    }
}

// Bug: the loop knew nothing of a client's picture that was drawn and not read back yet: each answer waited for the next idle beat, half a second
JAGE_TEST(view_clock, a_clients_picture_of_a_view_at_rest_waits_for_no_idle_beat) {
    if (!jage::test::require_native_backend("the offscreen editor's scene view")) return;
    jage::test::TempDir dir("editor-view-rest-beat", false);
    JAGE_CHECK(copy_fire(dir.path()));
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    std::string error;
    const bool opened = app.init(error) && app.open_project(dir.path(), error);
    JAGE_CHECK(opened);
    if (!opened) return;
    app.set_size(1280, 800);
    JAGE_CHECK(s.run("view.animate", obj({{"on", j::Value(false)}})).ok);
    ed::SceneView& view = ed::scene_view(s);
    const auto sleeps = [&] {  // the loop has nothing to look for
        const jage::test::HangDeadline deadline(60);
        while (app.idle_wait() < ed::kIdleHeartbeat / 2 && deadline.open()) JAGE_CHECK(app.frame(0.016f));
        return app.idle_wait() >= ed::kIdleHeartbeat / 2;
    };
    const auto request = [](const char* tool, const char* arguments) {
        return std::string(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":")") + tool + R"(","arguments":)" + arguments + "}}";
    };
    const char* const tiny = R"({"width":64,"height":36})";
    const char* const middle = R"({"x":32,"y":18,"width":64,"height":36,"mode":"none"})";
    ed::McpServer mcp(s);
    mcp.take_seat(1);
    // the loop of an open editor: it sleeps, draws a frame and looks at its clients' calls. A long sleep goes on here until something wakes it.
    const auto ask = [&](const char* what, const char* tool, const char* arguments, bool measured) {
        const std::uint64_t before = view.stats().renders;
        JAGE_CHECK(mcp.handle(request(tool, arguments)).empty());
        std::vector<std::string> answers = mcp.poll();
        int looks = 0, beats = 0;
        double asleep = 0;
        const jage::test::HangDeadline deadline(60);
        while (answers.empty() && deadline.open()) {
            const double wait = app.idle_wait();
            const bool beat = wait > 0.1;
            const std::int64_t from = p::monotonic_ns();
            if (wait > 0) p::wait_events(beat ? 5.0 : wait);
            const double slept = static_cast<double>(p::monotonic_ns() - from) / 1e9;
            asleep += std::min(wait, slept);
            if (beat && slept > 4.5) ++beats;
            ++looks;
            JAGE_CHECK(app.frame(0.016f));
            for (std::string& a : mcp.poll()) answers.push_back(std::move(a));
        }
        const std::uint64_t drawn = view.stats().renders - before;
        std::printf("    %s: %.1f ms asleep in %d looks, %d idle beats, %llu frames of the view\n", what, asleep * 1e3, looks, beats, static_cast<unsigned long long>(drawn));
        JAGE_CHECK(answers.size() == 1 && answers[0].find("\"isError\":false") != std::string::npos);
        if (measured) JAGE_CHECK(beats == 0 && drawn >= 1 && drawn <= 10);  // a look that only waits draws nothing
        JAGE_CHECK(sleeps());
    };
    // no window ever drew the view: its client's looks draw the picture
    JAGE_CHECK(view.render_now(error) && !view.wanted() && sleeps());
    ask("the first picture", "viewport.render", tiny, false);  // it waits for its pipelines
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("Later")}})).ok && sleeps());  // the edit itself keeps the loop awake no longer
    ask("a picture after an edit, in no window", "viewport.render", tiny, true);
    // the picture of the window draws the panel, so the view counts as shown
    std::vector<std::uint8_t> pixels;
    const auto rests = [&] {
        const jage::test::HangDeadline deadline(60);
        do JAGE_CHECK(app.frame(0.016f) && app.screenshot(pixels, error)); while (view.needs_frames() && deadline.open());
        return view.wanted() && !view.needs_frames() && sleeps();
    };
    JAGE_CHECK(rests());
    ask("the first pick", "viewport.pick", middle, false);
    ask("a picture", "viewport.render", tiny, true);
    ask("two pictures", "viewport.render", R"({"width":64,"height":36,"frames":2})", true);
    ask("a picture in a file", "viewport.render", R"({"width":64,"height":36,"out":"client.png"})", true);
    ask("a pick", "viewport.pick", middle, true);
    {
        ed::McpServer gone(s);
        gone.take_seat(2);
        JAGE_CHECK(gone.handle(request("viewport.render", tiny)).empty() && gone.poll().empty() && app.frame(0.016f));
    }
    JAGE_CHECK(rests());  // the picture of a client that left keeps nothing awake
}

// An open editor window: the clock runs with real time, rests while its window is off the screen, and goes on.
JAGE_TEST(view_clock_gui, the_clock_runs_in_an_open_window_and_rests_while_it_is_hidden) {
    if (!jage::test::windows_allowed()) { std::printf("    runs without a window: nothing to watch\n"); return; }
    if (!p::init() || !p::has_display()) { std::printf("    no display: the windowed case needs one\n"); return; }
    jage::test::TempDir dir("editor-view-clock-window", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "viewclock", error));
    ed::Session s;
    s.autosave_enabled = false;
    auto app = std::make_unique<ed::EditorApp>(s, false);
    const bool opened = app->init(error) && app->open_project(dir.path(), error) && s.open_scene("main", error) != nullptr;
    if (!opened) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(opened);
    if (!opened) return;
    JAGE_CHECK(s.run("vfx.add", obj({{"effect", j::Value("fire")}})).ok && s.run("window.show", obj({{"panel", j::Value("viewport")}})).ok);
    JAGE_CHECK(s.run("view.animate", obj({{"on", j::Value(true)}})).ok);
    ed::SceneView& view = ed::scene_view(s);
    const p::WindowId window = app->main_window().window;
    std::string why;
    if (!p::raise_process_window(p::current_process_id(), why)) std::printf("    the editor did not come to the front: %s\n", why.c_str());
    p::focus_window(window);
    const auto until = [&](const auto& reached) {
        const jage::test::HangDeadline deadline(30);
        while (!reached()) {
            if (!deadline.open() || !app->frame(0.016f)) return false;
            p::wait_events(0.005);
        }
        return true;
    };
    JAGE_CHECK(until([&] { return view.clock().seconds() >= 0.5 && view.clock().particles() > 0; }));
    std::printf("    in the window: %s\n", view.frame_time_text().c_str());
    p::show_window(window, false);
    JAGE_CHECK(until([&] { return view.clock_rests(); }));
    const double rest = view.clock().seconds();
    for (int i = 0; i < 5; ++i) JAGE_CHECK(app->frame(0.016f));
    JAGE_CHECK(view.clock().seconds() == rest && !view.needs_frames());
    p::show_window(window, true);
    p::focus_window(window);
    JAGE_CHECK(until([&] { return view.clock().seconds() > rest; }));
    app.reset();
    s.shutdown();
}
