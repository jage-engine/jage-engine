// The audio environment in the editor (manual 14, "Audio zones in the editor"): the audition on the edit mirror, the overlay,
// the zone handles of the gizmo, the bit foldouts and pickers of the Inspector, audio.zone.resolve and its CLI twin.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/components.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/audio_environment.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sc = jage::scene;
namespace au = jage::audio;

namespace {
constexpr float kW = 800, kH = 600;

j::Value parse(const std::string& text) {
    j::Value v;
    j::ParseError e;
    (void)j::parse(text, v, e);
    return v;
}
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
j::Value vec(std::initializer_list<double> v) { j::Array a; for (const double x : v) a.emplace_back(x); return j::Value(std::move(a)); }
double now_ms() { return static_cast<double>(p::monotonic_ns()) / 1e6; }

void start_audio() {
    au::Engine& e = au::engine();
    if (e.running()) return;
    au::EngineDesc d;
    d.device = "offline";
    std::string error;
    JAGE_CHECK(e.start(d, error));
}
// the loudest block the mixer rendered since the last call
float loudest() {
    float m = 0;
    const std::vector<au::Engine::ParameterBlock> blocks = au::engine().take_parameter_trace();
    for (const au::Engine::ParameterBlock& b : blocks) m = std::max(m, b.rms);
    return m;
}

// A scene with a looping 2D ambient source, a reverb zone Hall (box 10 x 4 x 10 at the origin), a filter zone Booth (the Collider shape,
// a 2 m box at x 4) and a wall 3 m in front of the origin; the audio renders on the offline device.
struct Scene {
    jage::test::TempDir dir_owner;
    std::string dir;
    ed::Session s;
    std::string ambience, hall, booth, wall;
    explicit Scene(const char* tag) : dir_owner(tag, false), dir(dir_owner.path()) {
        start_audio();
        std::string error;
        JAGE_CHECK(sc::Project::create(dir, "Audition", error));
        jage::assets::AudioClip tone;
        tone.sample_rate = 48000;
        tone.channels = 1;
        tone.samples.resize(48000);
        for (std::size_t i = 0; i < tone.samples.size(); ++i) tone.samples[i] = 0.3f * std::sin(static_cast<float>(i) * 0.06f);
        JAGE_CHECK(p::write_file(p::join(dir, "assets/tone.wav"), jage::assets::encode_wav(tone)));
        JAGE_CHECK(p::write_text(p::join(dir, "assets.manifest.json"), R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "tone.wav", "licence": "proprietary", "settings": {}}]})"));
        JAGE_CHECK(s.open_project(dir, error) && s.open_scene("main", error) != nullptr);
        s.autosave_enabled = false;
        JAGE_CHECK(s.run("view.camera", obj({{"x", j::Value(0.0)}, {"y", j::Value(2.0)}, {"z", j::Value(16.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.1)}, {"fov", j::Value(60.0)}})).ok);
        ambience = make("Ambience", {0, 0, 0}, "AudioSource", R"({"clip": "00000000000000a1", "loop": true, "play_on_awake": true, "spatial_blend": 0})");
        hall = make("Hall", {0, 0, 0}, "AudioZone", R"({"shape": "Box", "size": [10, 4, 10], "blend": 1, "behaviours": 1, "reverb": "Room"})");
        booth = make("Booth", {4, 0, 0}, "AudioZone", R"({"shape": "Collider", "blend": 1, "priority": 1, "behaviours": 2, "lowpass_hz": 2000})");
        JAGE_CHECK(s.run("physics.collider.add", obj({{"id", j::Value(booth)}, {"shape", j::Value("Box")}, {"size", vec({2, 2, 2})}})).ok);
        wall = make("Wall", {0, 0, -3}, "", "");
        JAGE_CHECK(s.run("physics.collider.add", obj({{"id", j::Value(wall)}, {"shape", j::Value("Box")}, {"size", vec({6, 4, 0.5})}})).ok);
    }
    ~Scene() {
        (void)s.run("audio.audition", obj({{"action", j::Value("stop")}}));
        s.close_project();
    }
    std::string make(const char* name, std::initializer_list<double> at, const char* type, const char* value) {
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value(name)}})).ok);
        const std::string id = s.primary().str();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec(at)}})).ok);
        if (type[0] != '\0') JAGE_CHECK(s.run("component.add", parse(std::string(R"({"id": ")") + id + R"(", "type": ")" + type + R"(", "value": )" + value + "}")).ok);
        return id;
    }
    ed::CommandResult audition(j::Value args) {
        const ed::CommandResult r = s.run("audio.audition", std::move(args));
        if (!r.ok) std::printf("    audio.audition: %s\n", r.error.c_str());
        return r;
    }
    bool running() {
        const ed::CommandResult r = s.run("audio.audition");
        return r.ok && r.value.find("running") != nullptr && r.value.find("running")->as_bool();
    }
    void frames(int n) { for (int i = 0; i < n; ++i) s.tick(1.0f / 60); }
    std::size_t steps() { return s.active()->undo->undo_count(); }
    const j::Value& component(const std::string& id, const char* type) { return s.active()->doc->find(sc::LocalId::parse(id))->components.at(type); }
    // the weight of each zone the listener stands in, by entity name order of the environment's answer
    std::vector<double> weights() {
        const ed::CommandResult r = s.run("audio.environment");
        std::vector<double> out;
        if (!r.ok || r.value.find("listener") == nullptr) { std::printf("    audio.environment: %s\n", r.error.c_str()); return out; }
        for (const j::Value& z : r.value.find("listener")->find("zones")->as_array()) out.push_back(z.find("weight")->as_double());
        return out;
    }
    float ray_ahead() {
        float hit = -1;
        if (!au::engine().ray({0, 0, 0}, {0, 0, -1}, 10, ~0u, hit)) return -1;
        return hit;
    }
};
}  // namespace

JAGE_TEST(audio_environment, loudness_edits_are_live_undoable_and_visible_in_the_audio_view) {
    Scene sc("editor-loudness");
    auto& e = au::engine();
    JAGE_CHECK(ed::channel_class("audio.window") == ed::ChannelClass::Checked);
    JAGE_CHECK(sc.s.run("audio.window", parse(R"({"enabled":true,"height_db":25,"rise":0.2,"fall":2})")).ok);
    JAGE_CHECK(sc.s.run("audio.window", parse(R"({"height_db":32})")).ok);
    JAGE_CHECK(e.loudness_window().settings.height_db == 32 && e.loudness_window().settings.fall == 2);
    JAGE_CHECK(sc.s.run("edit.undo").ok && e.loudness_window().settings.height_db == 25);
    JAGE_CHECK(!sc.s.run("audio.window", parse(R"({"height_db":0})")).ok);
    JAGE_CHECK(sc.s.run("audio.bus.define", parse(R"({"bus":"speech","bypass_window":true})")).ok);
    JAGE_CHECK(sc.s.run("audio.bus.define", parse(R"({"bus":"speech","volume":0.5})")).ok);
    const auto buses = e.buses();
    const auto speech = e.find_bus("speech");
    JAGE_CHECK(speech < buses.size() && buses[speech].bypass_window);
    const auto panel = ed::make_panel("audio");
    jage::ui::Document doc;
    panel->build(sc.s, doc.root());
    JAGE_CHECK(doc.root().find("audio-window-enabled") && doc.root().find("audio-window-meter") && doc.root().find("audio-bypass-speech"));
    JAGE_CHECK(sc.s.run("audio.group.save", parse(R"({"document":{"id":"wind","variations":[]}})")).ok);
    ed::build_group_loudness(sc.s, doc.root(), "assets/audio/wind.soundgroup.json");
    auto* pick = doc.root().find("audio-group-presets");
    const auto* help = doc.root().find("audio-group-help");
    JAGE_CHECK(pick && help && help->text().find("bypasses") != std::string::npos);
    if (!pick || !pick->on_change) return;
    pick->set_selected_index(2);
    pick->on_change(*pick);
    const auto wind = e.find_group("wind");
    JAGE_CHECK(e.group(wind) && e.group(wind)->loudness_db == 30);
    JAGE_CHECK(sc.s.run("edit.undo").ok && e.group(wind) && !e.group(wind)->loudness_db);
    const auto stats = sc.s.run("audio.stats");
    JAGE_CHECK(stats.ok && stats.value.find("loudness_window") && stats.value.find("loudness_window")->find("enabled")->as_bool());
}

// The audition sounds the edit mirror's ambient source through the reverb zone without play mode; stop resets the engine.
JAGE_TEST(audio_environment, audition_start_renders_sound_without_play_mode_and_stop_leaves_the_engine_reset) {
    Scene sc("editor-audition-start");
    au::Engine& e = au::engine();
    e.trace_parameters(true);
    (void)loudest();
    const double t0 = now_ms();
    JAGE_CHECK(sc.audition(obj({{"action", j::Value("start")}, {"position", vec({0, 0, 0})}})).ok);
    double first = -1;
    for (int i = 0; i < 400 && first < 0; ++i) {
        sc.frames(1);
        if (loudest() > 1e-4f) first = now_ms() - t0;
        else p::sleep_ns(1'000'000);  // a clip reads beside the frames
    }
    std::printf("    M7 audition start to the first non-silent output block: %.3f ms (offline device, 1/60 s frames)\n", first);
    JAGE_CHECK(first >= 0 && !sc.s.playing() && sc.running());
    const ed::CommandResult env = sc.s.run("audio.environment");
    JAGE_CHECK(env.ok);
    if (env.ok) {
        bool zone_slot = false;
        for (const j::Value& slot : env.value.find("slots")->as_array()) zone_slot = zone_slot || slot.find("owner")->as_string() == "zone";
        JAGE_CHECK(zone_slot && env.value.find("zones")->as_double() == 2);
        std::printf("    environment: %s\n", j::write_line(*env.value.find("listener")).c_str());
    }
    JAGE_CHECK(std::fabs(sc.ray_ahead() - 2.75f) < 1e-3f);
    ed::EditMirror& m = ed::edit_mirror(sc.s);
    JAGE_CHECK(m.world() != nullptr && au::attached(*m.world()));
    JAGE_CHECK(sc.audition(obj({{"action", j::Value("stop")}})).ok);
    sc.frames(2);
    e.trace_parameters(false);
    const au::Stats st = e.stats();
    JAGE_CHECK(!sc.running() && st.voices == 0 && e.zones().empty() && e.group_ids().empty());
    JAGE_CHECK(m.world() != nullptr && !au::attached(*m.world()) && sc.ray_ahead() < 0);
}

// A structural edit rebuilds the mirror's world: the hook moves the engine, physics and the ray onto the new one and it keeps sounding.
JAGE_TEST(audio_environment, a_structural_edit_while_the_audition_runs_keeps_it_sounding_on_the_new_mirror_world) {
    Scene sc("editor-audition-rebuild");
    au::Engine& e = au::engine();
    JAGE_CHECK(sc.audition(obj({{"action", j::Value("start")}, {"position", vec({0, 0, 0})}})).ok);
    sc.frames(4);
    ed::EditMirror& m = ed::edit_mirror(sc.s);
    const std::uint64_t structure = m.structure();
    JAGE_CHECK(sc.s.run("entity.create", obj({{"name", j::Value("Extra")}})).ok);
    e.trace_parameters(true);
    (void)loudest();
    float level = 0;
    for (int i = 0; i < 400 && level <= 1e-4f; ++i) {
        sc.frames(1);
        level = std::max(level, loudest());
        if (level <= 1e-4f) p::sleep_ns(1'000'000);
    }
    e.trace_parameters(false);
    JAGE_CHECK(m.structure() != structure && m.world() != nullptr && au::attached(*m.world()));
    JAGE_CHECK(level > 1e-4f && sc.running() && e.environment().zones == 2);
    JAGE_CHECK(std::fabs(sc.ray_ahead() - 2.75f) < 1e-3f);
    const ed::CommandResult status = sc.s.run("audio.audition");
    JAGE_CHECK(status.ok && status.value.find("physics_sync_ms") != nullptr);
    if (status.ok && status.value.find("physics_sync_ms") != nullptr)
        std::printf("    M7 physics::sync on the edit mirror of the test scene: %.4f ms (level after the rebuild %.4f)\n", status.value.find("physics_sync_ms")->as_double(), static_cast<double>(level));
}

// Play stops the audition before it attaches the play world, and it does not come back when play ends.
JAGE_TEST(audio_environment, entering_play_stops_the_audition) {
    Scene sc("editor-audition-play");
    JAGE_CHECK(sc.audition(obj({{"action", j::Value("start")}, {"position", vec({0, 0, 0})}})).ok);
    sc.frames(2);
    ed::EditMirror& m = ed::edit_mirror(sc.s);
    jage::ecs::World* mirror = m.world();
    JAGE_CHECK(sc.s.run("play.start").ok && sc.s.playing());
    JAGE_CHECK(!sc.running() && mirror != nullptr && !au::attached(*mirror) && sc.s.world() != nullptr && au::attached(*sc.s.world()));
    sc.frames(2);
    JAGE_CHECK(sc.s.run("play.stop").ok && !sc.s.playing());
    sc.frames(2);
    JAGE_CHECK(!sc.running() && m.world() != nullptr && !au::attached(*m.world()));
}

// The audition's listener walks out of the zone: the environment's weights follow.
JAGE_TEST(audio_environment, moving_the_audition_listener_across_a_zone_border_changes_the_environment_weights) {
    Scene sc("editor-audition-listener");
    JAGE_CHECK(sc.audition(obj({{"action", j::Value("start")}, {"position", vec({0, 0, 0})}})).ok);
    sc.frames(2);
    const std::vector<double> inside = sc.weights();
    JAGE_CHECK(inside.size() == 1 && inside[0] == 1);
    JAGE_CHECK(sc.audition(obj({{"action", j::Value("listener")}, {"position", vec({4.5, 0, 0})}})).ok);
    sc.frames(2);
    const std::vector<double> border = sc.weights();
    JAGE_CHECK(border.size() == 2 && border[0] > 0.4 && border[0] < 0.6);
    JAGE_CHECK(sc.audition(obj({{"action", j::Value("listener")}, {"position", vec({20, 0, 0})}})).ok);
    sc.frames(2);
    JAGE_CHECK(sc.weights().empty());
}

// The overlay's zones layer names every zone; a layer it does not know is refused with the known ones.
JAGE_TEST(audio_environment, the_overlay_draw_list_names_the_zones) {
    Scene sc("editor-audio-overlay");
    const ed::CommandResult on = sc.s.run("audio.environment.overlay", obj({{"on", j::Value(true)}, {"layers", j::Value(j::Array{j::Value("zones")})}}));
    JAGE_CHECK(on.ok);
    if (!on.ok) { std::printf("    audio.environment.overlay: %s\n", on.error.c_str()); return; }
    std::vector<std::string> names;
    for (const j::Value& l : on.value.find("labels")->as_array()) names.push_back(l.find("text")->as_string());
    std::printf("    overlay: %s\n", j::write_line(*on.value.find("labels")).c_str());
    JAGE_CHECK(std::find(names.begin(), names.end(), "Hall") != names.end() && std::find(names.begin(), names.end(), "Booth") != names.end());
    JAGE_CHECK(on.value.find("lines")->as_double() > 24);
    const ed::CommandResult refused = sc.s.run("audio.environment.overlay", obj({{"layers", j::Value(j::Array{j::Value("echoes")})}}));
    JAGE_CHECK(!refused.ok && refused.error.find("zones") != std::string::npos);
    double total = 0;
    constexpr int kFrames = 50;
    for (int i = 0; i < kFrames; ++i) {
        const ed::CommandResult r = sc.s.run("audio.environment.overlay", obj({{"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
        if (r.ok) total += r.value.find("draw_ms")->as_double();
    }
    std::printf("    M7 overlay draw time per viewport frame: %.4f ms (mean of %d, two zones, %d x %d points)\n", total / kFrames, kFrames, static_cast<int>(kW), static_cast<int>(kH));
}

// With the selection tool a zone's face handle is picked; its drag sets size about the centre and is one undo step.
JAGE_TEST(audio_environment, gizmo_pick_finds_a_zone_face_handle_with_the_selection_tool_and_its_drag_is_one_undo_step) {
    Scene sc("editor-zone-gizmo");
    JAGE_CHECK(sc.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(sc.hall)})}, {"primary", j::Value(sc.hall)}})).ok);
    JAGE_CHECK(sc.s.run("tool.select").ok);
    const auto screen = [&](float x, float y, float z, float& sx, float& sy) { const float w[3] = {x, y, z}; float d = 0; JAGE_CHECK(ed::world_to_view(sc.s.camera, kW, kH, w, sx, sy, d)); };
    const auto pick = [&](float x, float y) {
        const ed::CommandResult r = sc.s.run("gizmo.pick", obj({{"x", j::Value(static_cast<double>(x))}, {"y", j::Value(static_cast<double>(y))}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
        return r.ok ? r.value.find("handle")->as_string() : "(" + r.error + ")";
    };
    float fx = 0, fy = 0, gx = 0, gy = 0, hx = 0, hy = 0;
    screen(5, 0, 0, fx, fy);
    screen(5.5f, 0, 0, gx, gy);
    screen(6, 0, 0, hx, hy);
    std::printf("    pick at the +x face: %s\n", pick(fx, fy).c_str());
    JAGE_CHECK(pick(fx, fy) == "zone-face-x+");
    screen(0, 0, 5, gx, gy);
    JAGE_CHECK(pick(gx, gy) == "zone-face-z+");
    screen(5.5f, 0, 0, gx, gy);
    const std::size_t before = sc.steps();
    const auto drag = [&](float x, float y) {
        const ed::CommandResult r = sc.s.run("gizmo.drag", obj({{"x0", j::Value(static_cast<double>(fx))}, {"y0", j::Value(static_cast<double>(fy))}, {"x", j::Value(static_cast<double>(x))}, {"y", j::Value(static_cast<double>(y))},
            {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
        if (!r.ok) std::printf("    gizmo.drag: %s\n", r.error.c_str());
        return r.ok;
    };
    JAGE_CHECK(drag(gx, gy) && drag(hx, hy));
    const j::Value& size = *sc.component(sc.hall, "AudioZone").find("size");
    std::printf("    size after the drag: %s, undo steps %zu -> %zu\n", j::write_line(size).c_str(), before, sc.steps());
    JAGE_CHECK(std::fabs(size.as_array()[0].as_double() - 12) < 1e-2 && size.as_array()[1].as_double() == 4 && size.as_array()[2].as_double() == 10);
    JAGE_CHECK(sc.steps() == before + 1);
    JAGE_CHECK(sc.s.run("edit.undo").ok && sc.component(sc.hall, "AudioZone").find("size")->as_array()[0].as_double() == 10);
    JAGE_CHECK(sc.s.run("tool.move").ok && pick(fx, fy) == "zone-face-x+");
}

// A behaviour's foldout header carries the check of its bit; a click sets that bit alone, one undo step, and behaviours has no row.
JAGE_TEST(audio_environment, the_bit_foldout_toggles_one_bit_in_one_undo_step) {
    Scene sc("editor-bit-foldout");
    JAGE_CHECK(sc.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(sc.hall)})}, {"primary", j::Value(sc.hall)}})).ok);
    std::unique_ptr<ed::Panel> panel = ed::make_panel("inspector");
    jage::ui::Document doc;
    const auto build = [&] {
        doc.root().clear_children();
        panel->build(sc.s, doc.root());
        doc.set_size(600, 4000);
        (void)doc.update();
    };
    build();
    jage::ui::Element* reverb = doc.root().find("foldout-check-AudioZone-Reverb");
    jage::ui::Element* filter = doc.root().find("foldout-check-AudioZone-Filter");
    JAGE_CHECK(reverb != nullptr && filter != nullptr && doc.root().find("field-AudioZone-behaviours") == nullptr);
    if (reverb == nullptr || filter == nullptr) return;
    JAGE_CHECK(reverb->checked() && !filter->checked());
    const std::size_t before = sc.steps();
    filter->set_checked(true);
    if (filter->on_change) filter->on_change(*filter);
    JAGE_CHECK(sc.component(sc.hall, "AudioZone").find("behaviours")->as_double() == 3 && sc.steps() == before + 1);
    build();
    filter = doc.root().find("foldout-check-AudioZone-Filter");
    JAGE_CHECK(filter != nullptr && filter->checked());
    JAGE_CHECK(sc.s.run("edit.undo").ok && sc.component(sc.hall, "AudioZone").find("behaviours")->as_double() == 1);
    const ed::CommandResult layout = sc.s.run("inspector.layout", obj({{"id", j::Value(sc.hall)}, {"type", j::Value("AudioZone")}}));
    JAGE_CHECK(layout.ok);
    if (!layout.ok) return;
    const j::Value* row = nullptr;
    for (const j::Value& r : layout.value.find("components")->find("AudioZone")->as_array()) if (r.find("name")->as_string() == "behaviours") row = &r;
    JAGE_CHECK(row != nullptr && row->find("kind")->as_string() == "bit_foldouts" && row->find("foldouts")->as_array().size() == 6);
    if (row != nullptr) std::printf("    layout of behaviours: %s\n", j::write_line(*row).c_str());
}

// A source's chain: each block shows its type's fields and moves by its buttons in one undo step, a prefab instance overrides one value,
// and the saved scene loads as it was, the source without a chain with it.
JAGE_TEST(audio_environment, a_sources_chain_is_ordered_undone_overridden_and_saved) {
    Scene sc("editor-source-effects");
    const char* const kType = "AudioSourceEffects";
    const std::string radio = sc.make("Radio", {2, 0, 0}, "AudioSource", R"({"clip": "00000000000000a1", "loop": true})");
    JAGE_CHECK(sc.s.run("component.add", parse(R"({"id": ")" + radio + R"(", "type": "AudioSourceEffects", "value": {"effects": [{"type": "Distortion", "drive_db": 20}, {"type": "LowPass", "cutoff_hz": 700}]}})")).ok);
    const auto type_at = [&](std::size_t i) { return sc.component(radio, kType).find("effects")->as_array()[i].find("type")->as_string(); };
    const auto set = [&](const std::string& field, j::Value v) {
        return sc.s.run("property.set", obj({{"id", j::Value(radio)}, {"type", j::Value(kType)}, {"field", j::Value(field)}, {"value", std::move(v)}})).ok;
    };
    const jage::schema::Type* t = jage::schema::find_type(kType);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    jage::ui::Document doc;
    ed::build_component_widgets(doc.root(), *t, kType, sc.component(radio, kType), nullptr, [&](const ed::FieldRef& f, const j::Value& v, bool) { JAGE_CHECK(set(f.path, v)); });
    doc.set_size(600, 4000);
    (void)doc.update();
    const auto field = [&](const char* path) { return doc.root().find(std::string("field-AudioSourceEffects-effects.") + path); };
    JAGE_CHECK(field("0.drive_db") != nullptr && field("0.cutoff_hz") == nullptr && field("1.cutoff_hz") != nullptr && field("1.drive_db") == nullptr);
    std::vector<jage::ui::Element*> down, up;
    doc.root().visit([&](jage::ui::Element& e) { if (e.text() == "Down") down.push_back(&e); if (e.text() == "Up") up.push_back(&e); });
    JAGE_CHECK(down.size() == 1 && up.size() == 1);  // the first block has no way up, the last none down
    if (down.size() != 1 || !down[0]->on_click) return;
    const std::size_t before = sc.steps();
    down[0]->on_click(*down[0]);
    JAGE_CHECK(sc.steps() == before + 1 && type_at(0) == "LowPass" && type_at(1) == "Distortion");
    JAGE_CHECK(sc.s.run("edit.undo").ok && type_at(0) == "Distortion");
    JAGE_CHECK(sc.s.run("edit.redo").ok && type_at(0) == "LowPass");

    JAGE_CHECK(sc.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(radio)})}, {"primary", j::Value(radio)}})).ok);
    JAGE_CHECK(sc.s.run("prefab.create", obj({{"name", j::Value("Radio")}})).ok);
    JAGE_CHECK(set("effects.0.cutoff_hz", j::Value(1500.0)));
    const sc::Entity* const inst = sc.s.active()->doc->find(sc::LocalId::parse(radio));
    JAGE_CHECK(inst != nullptr && inst->prefab != nullptr && inst->prefab->overrides.size() == 1 && inst->prefab->overrides[0].path == "AudioSourceEffects/effects.0.cutoff_hz");

    JAGE_CHECK(sc.s.run("scene.save").ok);
    sc.s.close_project();
    std::string error;
    JAGE_CHECK(sc.s.open_project(sc.dir, error) && sc.s.open_scene("main", error) != nullptr);
    JAGE_CHECK(!sc.s.active()->doc->find(sc::LocalId::parse(sc.ambience))->components.contains(kType));
    ed::EditMirror& m = ed::edit_mirror(sc.s);
    JAGE_CHECK(m.sync(error) && m.world() != nullptr);
    if (m.world() == nullptr) return;
    int chains = 0, sources = 0;
    jage::ecs::Query q(*m.world(), jage::ecs::QueryDesc{{jage::ecs::type_id<au::AudioSource>()}, {}, {}, {}, true});
    for (const jage::ecs::ChunkView& v : q.chunks()) {
        sources += static_cast<int>(v.count);
        const auto* fx = static_cast<const au::AudioSourceEffects*>(v.column_read(jage::ecs::type_id<au::AudioSourceEffects>()));
        for (std::uint32_t i = 0; fx != nullptr && i < v.count; ++i) {
            ++chains;
            JAGE_CHECK(fx[i].effects.size() == 2);
            if (fx[i].effects.size() != 2) continue;
            const au::SourceEffect &low = fx[i].effects[0], &dirt = fx[i].effects[1];
            JAGE_CHECK(low.type == au::SourceEffectType::LowPass && low.cutoff_hz == 1500 && dirt.type == au::SourceEffectType::Distortion && dirt.drive_db == 20);
        }
    }
    JAGE_CHECK(chains == 1 && sources == 2);
}

// The bus and snapshot pickers list the project's mixer document, read again after it changed.
JAGE_TEST(audio_environment, the_picker_lists_the_mixer_documents_buses_and_snapshots) {
    Scene sc("editor-audio-pickers");
    JAGE_CHECK(sc.s.run("audio.bus.define", obj({{"bus", j::Value("music")}})).ok);
    const std::string mixer = p::join(sc.dir, "assets/audio/main.mixer.json");
    std::string text;
    JAGE_CHECK(p::read_text(mixer, text));
    j::Value doc = parse(text);
    doc.set("snapshots", parse(R"([{"name": "indoor", "buses": [{"bus": "music", "volume_db": -6}]}])"));
    JAGE_CHECK(p::write_text(mixer, j::write(doc)));
    const auto values = [&](const char* field) {
        std::vector<std::string> out;
        const ed::CommandResult r = sc.s.run("inspector.pickers", obj({{"type", j::Value("AudioZone")}, {"field", j::Value(field)}}));
        if (!r.ok) { std::printf("    inspector.pickers %s: %s\n", field, r.error.c_str()); return out; }
        for (const j::Value& i : r.value.find("items")->as_array()) out.push_back(i.find("value")->as_string());
        std::printf("    %s (%s): %s\n", field, r.value.find("title")->as_string().c_str(), j::write_line(*r.value.find("items")).c_str());
        return out;
    };
    JAGE_CHECK((values("filter_bus") == std::vector<std::string>{"master", "music"}));
    JAGE_CHECK((values("snapshot") == std::vector<std::string>{"indoor"}));
    JAGE_CHECK((values("bus_volumes.0.bus") == std::vector<std::string>{"master", "music"}));
    JAGE_CHECK(sc.s.run("audio.bus.define", obj({{"bus", j::Value("sfx")}})).ok);
    JAGE_CHECK((values("filter_bus") == std::vector<std::string>{"master", "music", "sfx"}));
}

// audio.zone.resolve over the edit mirror and `jage audio environment --source` fold the same scene at the same point alike.
JAGE_TEST(audio_environment, zone_resolve_and_the_cli_answer_the_same_fold_json) {
    Scene sc("editor-zone-resolve");
    JAGE_CHECK(sc.s.run("scene.save").ok);
    const ed::CommandResult editor = sc.s.run("audio.zone.resolve", obj({{"x", j::Value(4.5)}, {"y", j::Value(0.0)}, {"z", j::Value(0.0)}}));
    JAGE_CHECK(editor.ok);
    if (!editor.ok) { std::printf("    audio.zone.resolve: %s\n", editor.error.c_str()); return; }
    const std::vector<std::string> args = {"audio", "environment", sc.dir, "main", "--listener", "0,0,0", "--source", "4.5,0,0"};
    const std::vector<std::string_view> views(args.begin(), args.end());
    p::ProcessResult res;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, views, res) && res.exit_code == 0);
    const j::Value cli = parse(res.stdout_text);
    const j::Value* source = cli.find("source");
    JAGE_CHECK(source != nullptr);
    if (source == nullptr) { std::printf("    cli: %s %s\n", res.stdout_text.c_str(), res.stderr_text.c_str()); return; }
    std::printf("    editor %s\n    cli    %s\n", j::write_line(editor.value).c_str(), j::write_line(*source).c_str());
    JAGE_CHECK(j::write(editor.value) == j::write(*source));
    JAGE_CHECK(editor.value.find("zones")->as_array().size() == 2 && editor.value.find("skipped")->as_array().empty());
}

// The surface table's commands: define writes and keeps what a call leaves out, list finds its groups, the picker lists its surfaces,
// remove refuses the default; audio.surface.play sounds through the audition and the overlay's events layer marks the event.
JAGE_TEST(audio_environment, surface_commands_edit_the_table_and_play_through_the_audition_into_the_events_layer) {
    Scene sc("editor-audio-surfaces");
    (void)p::create_directories(p::join(sc.dir, "assets/audio"));
    JAGE_CHECK(p::write_text(p::join(sc.dir, "assets/audio/step.soundgroup.json"), R"({"format": "jage-sound-group", "version": 1, "id": "step", "variations": [{"clip": "tone.wav"}], "max_distance": 50})"));
    const auto define = [&](j::Value args) {
        const ed::CommandResult r = sc.s.run("audio.surface.define", std::move(args));
        if (!r.ok) std::printf("    audio.surface.define: %s\n", r.error.c_str());
        return r.ok;
    };
    JAGE_CHECK(define(obj({{"surface", j::Value("stone")}, {"kind", j::Value("footstep_walk")}, {"group", j::Value("audio/step.soundgroup.json")}})));
    JAGE_CHECK(define(obj({{"surface", j::Value("stone")}, {"kind", j::Value("footstep_walk")}, {"stop", j::Value("wet")}, {"gain", j::Value(0.5)}})));
    JAGE_CHECK(define(obj({{"surface", j::Value("carpet")}, {"kind", j::Value("land")}, {"group", j::Value("audio/step.soundgroup.json")}, {"range", parse(R"({"speed": [1, 6], "volume": [0.2, 1]})")}})));
    const ed::CommandResult list = sc.s.run("audio.surface.list");
    JAGE_CHECK(list.ok && list.value.find("missing")->as_double() == 0);
    if (!list.ok) { std::printf("    audio.surface.list: %s\n", list.error.c_str()); return; }
    const j::Value& table = *list.value.find("table");
    std::printf("    table: %s\n", j::write_line(table).c_str());
    JAGE_CHECK(table.find("default")->as_string() == "stone");
    const j::Value& stone = table.find("surfaces")->as_array()[0];
    JAGE_CHECK(stone.find("footstep_walk")->find("wet")->find("gain")->as_double() == 0.5 && stone.find("footstep_walk")->find("dry")->find("group")->as_string() == "audio/step.soundgroup.json");
    const ed::CommandResult picks = sc.s.run("inspector.pickers", obj({{"type", j::Value("AudioZone")}, {"field", j::Value("surface_override")}}));
    JAGE_CHECK(picks.ok && picks.value.find("items")->as_array().size() == 2 && picks.value.find("title")->as_string() == "Select Surface");
    JAGE_CHECK(!sc.s.run("audio.surface.remove", obj({{"surface", j::Value("stone")}})).ok);
    JAGE_CHECK(!sc.s.run("audio.surface.define", obj({{"surface", j::Value("stone")}, {"kind", j::Value("tiptoe")}})).ok);
    JAGE_CHECK(sc.audition(obj({{"action", j::Value("start")}, {"position", vec({0, 1, 0})}})).ok);
    // a clip the table's load set deriving on the worker refuses a one-shot until it is made: the first plays may start nothing
    ed::CommandResult played;
    for (int k = 0; k < 120; ++k) {
        played = sc.s.run("audio.surface.play", obj({{"surface", j::Value("stone")}, {"x", j::Value(1.0)}, {"y", j::Value(0.0)}, {"z", j::Value(0.0)}}));
        if (!played.ok || played.value.find("voices")->as_double() > 0) break;
        sc.frames(1);
        p::sleep_ns(10000000);
    }
    JAGE_CHECK(played.ok && played.value.find("voices")->as_double() == 1 && played.value.find("audition")->as_bool());
    if (!played.ok) { std::printf("    audio.surface.play: %s\n", played.error.c_str()); return; }
    std::printf("    played: %s\n", j::write_line(played.value).c_str());
    const ed::CommandResult overlay = sc.s.run("audio.environment.overlay", obj({{"on", j::Value(true)}, {"layers", j::Value(j::Array{j::Value("events")})}}));
    JAGE_CHECK(overlay.ok);
    bool marked = false;
    if (overlay.ok)
        for (const j::Value& l : overlay.value.find("labels")->as_array()) marked |= l.find("layer")->as_string() == "events" && l.find("text")->as_string() == "footstep_walk stone";
    JAGE_CHECK(marked);
    JAGE_CHECK(sc.s.run("audio.surface.remove", obj({{"surface", j::Value("carpet")}})).ok);
    JAGE_CHECK(!sc.s.run("audio.surface.play", obj({{"surface", j::Value("carpet")}})).ok);
}

// audio.content.add copies the bundled surface content and impulse responses with manifest entries that carry each recording's licence and provenance.
JAGE_TEST(audio_environment, content_add_copies_the_bundled_content_with_licence_and_provenance) {
    Scene sc("editor-audio-content");
    const ed::CommandResult r = sc.s.run("audio.content.add");
    JAGE_CHECK(r.ok);
    if (!r.ok) { std::printf("    audio.content.add: %s\n", r.error.c_str()); return; }
    std::printf("    copied %zu files, %g entries\n", r.value.find("copied")->as_array().size(), r.value.find("entries")->as_double());
    JAGE_CHECK(r.value.find("copied")->as_array().size() == 115);
    JAGE_CHECK(p::exists(p::join(sc.dir, "assets/audio/main.surfacetable.json")) && p::exists(p::join(sc.dir, "assets/physics/materials/metal.physicsmaterial.json")));
    jage::assets::Database* db = sc.s.assets();
    JAGE_CHECK(db != nullptr);
    if (db == nullptr) return;
    const jage::assets::ManifestEntry* clip = db->manifest().find_path("audio/clips/metal-step-1.ogg");
    JAGE_CHECK(clip != nullptr && clip->licence == "CC0-1.0" && clip->provenance.entry.starts_with("https://") && !clip->provenance.library.empty());
    const ed::CommandResult list = sc.s.run("audio.surface.list");
    JAGE_CHECK(list.ok && list.value.find("missing")->as_double() == 0 && list.value.find("table")->find("surfaces")->as_array().size() == 8);
    const ed::CommandResult again = sc.s.run("audio.content.add");
    JAGE_CHECK(again.ok && again.value.find("copied")->as_array().empty() && again.value.find("kept")->as_array().size() == 115);
}

namespace {
// Two rooms 40 m east of the zones: Hangar (x 30 to 40) and Office (x 40 to 50), a door between them at x 40, z 4, its front to +x.
struct Rooms {
    std::string hangar, office, door;
    explicit Rooms(Scene& sc) {
        hangar = sc.make("Hangar", {35, 0, 0}, "AudioZone", R"({"shape": "Box", "size": [10, 4, 20], "blend": 0.1, "behaviours": 1, "reverb": "Hangar"})");
        JAGE_CHECK(sc.s.run("component.add", obj({{"id", j::Value(hangar)}, {"type", j::Value("AudioRoom")}})).ok);
        office = sc.make("Office", {45, 0, 0}, "AudioZone", R"({"shape": "Box", "size": [10, 4, 20], "blend": 0.1, "behaviours": 1, "reverb": "Room"})");
        JAGE_CHECK(sc.s.run("component.add", obj({{"id", j::Value(office)}, {"type", j::Value("AudioRoom")}})).ok);
        door = sc.make("Door", {40, 0, 4}, "AudioPortal", R"({"size": [1, 2]})");
        JAGE_CHECK(sc.s.run("property.set", obj({{"id", j::Value(door)}, {"type", j::Value("Transform")}, {"field", j::Value("rotation")}, {"value", vec({0, 0.70710678, 0, 0.70710678})}})).ok);
    }
};
}  // namespace

// The overlay's rooms, portals and paths layers name the rooms with their slots, the door with its openness and a test source's path.
JAGE_TEST(audio_environment, the_overlay_draws_rooms_portals_and_a_test_sources_path) {
    Scene sc("editor-audio-rooms-overlay");
    const Rooms r(sc);
    JAGE_CHECK(sc.audition(obj({{"action", j::Value("start")}, {"position", vec({45, 0, -4})}})).ok);
    JAGE_CHECK(sc.audition(obj({{"action", j::Value("source")}, {"clip", j::Value("00000000000000a1")}, {"position", vec({35, 0, -4})}, {"loop", j::Value(true)}})).ok);
    sc.frames(20);
    const ed::CommandResult on = sc.s.run("audio.environment.overlay", obj({{"on", j::Value(true)}, {"layers", j::Value(j::Array{j::Value("rooms"), j::Value("portals"), j::Value("paths")})}}));
    JAGE_CHECK(on.ok);
    if (!on.ok) { std::printf("    audio.environment.overlay: %s\n", on.error.c_str()); return; }
    std::printf("    overlay: %s\n", j::write_line(*on.value.find("labels")).c_str());
    bool hangar = false, door = false, path = false;
    for (const j::Value& l : on.value.find("labels")->as_array()) {
        const std::string text = l.find("text")->as_string();
        hangar = hangar || text.rfind("room Hangar", 0) == 0;
        door = door || text == "portal Door, open 1.00";
        path = path || text.find("1 portals") != std::string::npos;
    }
    JAGE_CHECK(hangar && door && path);
    const ed::CommandResult env = sc.s.run("audio.environment");
    JAGE_CHECK(env.ok && env.value.find("rooms") != nullptr && env.value.find("rooms")->find("rooms")->as_array().size() == 2);
}

// With the selection tool a portal's edge handle is picked; its drag sets the portal's width about its centre in one undo step.
JAGE_TEST(audio_environment, gizmo_pick_finds_a_portal_edge_handle_and_its_drag_is_one_undo_step) {
    Scene sc("editor-portal-gizmo");
    const Rooms r(sc);
    JAGE_CHECK(sc.s.run("view.camera", obj({{"x", j::Value(46.0)}, {"y", j::Value(1.0)}, {"z", j::Value(4.0)}, {"yaw", j::Value(-1.5707963)}, {"pitch", j::Value(0.0)}, {"fov", j::Value(60.0)}})).ok);
    JAGE_CHECK(sc.s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(r.door)})}, {"primary", j::Value(r.door)}})).ok);
    JAGE_CHECK(sc.s.run("tool.select").ok);
    const auto screen = [&](float x, float y, float z, float& sx, float& sy) { const float w[3] = {x, y, z}; float d = 0; JAGE_CHECK(ed::world_to_view(sc.s.camera, kW, kH, w, sx, sy, d)); };
    const auto pick = [&](float x, float y) {
        const ed::CommandResult res = sc.s.run("gizmo.pick", obj({{"x", j::Value(static_cast<double>(x))}, {"y", j::Value(static_cast<double>(y))}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
        return res.ok ? res.value.find("handle")->as_string() : "(" + res.error + ")";
    };
    // the door's local x runs along world -z: its left edge is at z 4.5, its right at z 3.5, its top at y 1
    float lx = 0, ly = 0, tx = 0, ty = 0, gx = 0, gy = 0;
    screen(40, 0, 4.5f, lx, ly);
    screen(40, 1, 4, tx, ty);
    screen(40, 0, 5.0f, gx, gy);
    std::printf("    pick at the left edge: %s, at the top: %s\n", pick(lx, ly).c_str(), pick(tx, ty).c_str());
    JAGE_CHECK(pick(lx, ly) == "portal-edge-left");
    JAGE_CHECK(pick(tx, ty) == "portal-edge-top");
    const std::size_t before = sc.steps();
    const ed::CommandResult d = sc.s.run("gizmo.drag", obj({{"x0", j::Value(static_cast<double>(lx))}, {"y0", j::Value(static_cast<double>(ly))}, {"x", j::Value(static_cast<double>(gx))}, {"y", j::Value(static_cast<double>(gy))},
        {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
    if (!d.ok) std::printf("    gizmo.drag: %s\n", d.error.c_str());
    const j::Value& size = *sc.component(r.door, "AudioPortal").find("size");
    std::printf("    size after the drag: %s, undo steps %zu -> %zu\n", j::write_line(size).c_str(), before, sc.steps());
    JAGE_CHECK(d.ok && std::fabs(size.as_array()[0].as_double() - 2) < 2e-2 && size.as_array()[1].as_double() == 2);
    JAGE_CHECK(sc.steps() == before + 1);
}

// audio.room.resolve and `jage audio environment --source` answer the same path for a source in the hangar and a listener in the office.
JAGE_TEST(audio_environment, room_resolve_and_the_cli_answer_the_same_path) {
    Scene sc("editor-room-resolve");
    const Rooms r(sc);
    JAGE_CHECK(sc.s.run("scene.save").ok);
    const ed::CommandResult editor = sc.s.run("audio.room.resolve", obj({{"source", vec({35, 0, -4})}, {"listener", vec({45, 0, -4})}}));
    JAGE_CHECK(editor.ok);
    if (!editor.ok) { std::printf("    audio.room.resolve: %s\n", editor.error.c_str()); return; }
    const std::vector<std::string> args = {"audio", "environment", sc.dir, "main", "--listener", "45,0,-4", "--source", "35,0,-4"};
    const std::vector<std::string_view> views(args.begin(), args.end());
    p::ProcessResult res;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, views, res) && res.exit_code == 0);
    const j::Value cli = parse(res.stdout_text);
    const j::Value* path = cli.find("path");
    JAGE_CHECK(path != nullptr);
    if (path == nullptr) { std::printf("    cli: %s %s\n", res.stdout_text.c_str(), res.stderr_text.c_str()); return; }
    std::printf("    editor %s\n    cli    %s\n", j::write_line(editor.value).c_str(), j::write_line(*path).c_str());
    for (const auto& [key, value] : path->as_object()) JAGE_CHECK(editor.value.find(key) != nullptr && j::write(*editor.value.find(key)) == j::write(value));
    JAGE_CHECK(editor.value.find("portals")->as_array().size() == 1 && std::fabs(editor.value.find("length")->as_double() - 2 * std::sqrt(81.25)) < 1e-3);
}

namespace {
std::string mix_text(const ed::CommandResult& answer) {
    const j::Value* rows = answer.value.find("mix");
    return rows != nullptr ? j::write_line(*rows) : std::string();
}

std::string inspector_text(jage::ui::Document& doc) {
    std::string text;
    if (const auto* box = doc.root().find("audio-inspector-mix"))
        for (std::size_t i = 0; i < box->child_count(); ++i) text += box->child(i)->text() + "\n";
    return text;
}

j::Value mcp(ed::Session& s, const char* name, const j::Value& args) {
    ed::McpServer server(s, ed::ToolSurface::Channel);
    const j::Value call = obj({{"jsonrpc", j::Value("2.0")}, {"id", j::Value(1)}, {"method", j::Value("tools/call")},
                               {"params", obj({{"name", j::Value(name)}, {"arguments", args}})}});
    const j::Value response = parse(server.handle(j::write(call)));
    const j::Value* result = response.find("result");
    const j::Value* content = result != nullptr ? result->find("content") : nullptr;
    JAGE_CHECK(content != nullptr && !content->as_array().empty() && result->find("isError") && !result->find("isError")->as_bool());
    return content != nullptr && !content->as_array().empty() ? parse(content->as_array().front().find("text")->as_string()) : j::Value();
}
}  // namespace

// A reverb zone with an effect chain document runs the chain in its slot: audio.environment shows the slot's chain and its levels.
JAGE_TEST(audio_environment, the_environment_shows_a_slots_chain_and_its_levels) {
    Scene sc("editor-audition-chain");
    const ed::CommandResult saved = sc.s.run("audio.chain.save", parse(R"({"id": "env/test-room", "effects": [{"id": "tone", "type": "eq", "bands": [{"type": "peak", "hz": 1000, "gain_db": 3, "q": 1}]}, {"id": "verb", "type": "reverb", "decay": 1.2}]})"));
    JAGE_CHECK(saved.ok && saved.value.find("asset")->as_string().size() == 16);
    if (!saved.ok) return;
    JAGE_CHECK(sc.s.run("property.set", obj({{"id", j::Value(sc.hall)}, {"type", j::Value("AudioZone")}, {"field", j::Value("chain")}, {"value", j::Value(saved.value.find("asset")->as_string())}})).ok);
    JAGE_CHECK(sc.audition(obj({{"action", j::Value("start")}, {"position", vec({0, 0, 0})}})).ok);
    JAGE_CHECK(sc.s.run("audio.effect.define", parse(R"({"bus":"master","effect":"limit","type":"compressor"})")).ok);
    std::string chain;
    std::vector<std::string> levels;
    for (int i = 0; i < 200 && levels.size() != 2; ++i) {
        sc.frames(1);
        const ed::CommandResult env = sc.s.run("audio.environment");
        if (!env.ok) continue;
        for (const j::Value& slot : env.value.find("slots")->as_array()) {
            if (slot.find("owner")->as_string() != "zone" || slot.find("chain") == nullptr) continue;
            chain = slot.find("chain")->as_string();
            levels.clear();
            for (const j::Value& l : slot.find("levels")->as_array()) levels.push_back(l.find("id")->as_string());
        }
        if (levels.size() != 2) p::sleep_ns(1'000'000);
    }
    std::printf("    slot chain %s with %zu levels\n", chain.c_str(), levels.size());
    JAGE_CHECK(chain == "env/test-room" && levels == (std::vector<std::string>{"tone", "verb"}));
    sc.frames(5);
    const auto overlay = sc.s.run("audio.environment.overlay", parse(R"({"on":true,"layers":["mix"]})"));
    const std::string mix = mix_text(overlay);
    JAGE_CHECK(overlay.ok && mix.find("env/test-room") != std::string::npos && mix.find("  tone ") < mix.find("  verb ") && mix.find("  verb ") != std::string::npos);
    JAGE_CHECK(mix.find("master") != std::string::npos && mix.find("limit") != std::string::npos && mix.find("dB") != std::string::npos);
    const auto inspector = ed::make_panel("inspector");
    jage::ui::Document doc;
    inspector->build(sc.s, doc.root());
    const std::string shown = inspector_text(doc);
    JAGE_CHECK(shown.find("env/test-room") != std::string::npos && shown.find("limit") != std::string::npos && shown.find("dB") != std::string::npos);
}

JAGE_TEST(audio_environment, a_placed_listener_follows_edits_and_mirror_rebuilds_until_removed) {
    Scene sc("editor-placed-ears");
    const std::string id = sc.make("Ears", {4.5, 0, 0}, "AudioListener", R"({"volume":0.4})");
    const std::size_t before = sc.steps();
    const auto start = sc.audition(obj({{"action", j::Value("start")}, {"listener_id", j::Value(id)}}));
    JAGE_CHECK(start.ok && start.value.find("listener_id") != nullptr && start.value.find("listener_id")->as_string() == id);
    sc.frames(2);
    JAGE_CHECK(!sc.s.playing() && sc.steps() == before && sc.weights().size() == 2);
    JAGE_CHECK(au::engine().listener().position.x == 4.5f && au::engine().listener().volume == 0.4f);
    JAGE_CHECK(!sc.s.run("audio.audition", obj({{"action", j::Value("listener")}, {"listener_id", j::Value(sc.hall)}})).ok);
    JAGE_CHECK(!sc.s.run("audio.audition", parse(R"({"action":"listener","listener_id":"primary","follow_camera":true})")).ok);
    JAGE_CHECK(sc.s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec({1, 0, 0})}})).ok);
    sc.frames(1);
    JAGE_CHECK(au::engine().listener().position.x == 1 && sc.weights().size() == 1);
    JAGE_CHECK(sc.s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("Transform")}, {"field", j::Value("rotation")}, {"value", vec({0, 1, 0, 0})}})).ok);
    (void)sc.make("Different selection", {0, 0, 0}, "", "");
    sc.frames(1);
    JAGE_CHECK(sc.running() && au::engine().listener().rotation.y == 1 && au::engine().listener().position.x == 1);
    JAGE_CHECK(sc.s.run("component.remove", obj({{"id", j::Value(id)}, {"type", j::Value("AudioListener")}})).ok);
    sc.frames(1);
    JAGE_CHECK(!sc.running() && !sc.s.playing());
    JAGE_CHECK(!sc.s.run("audio.audition", obj({{"action", j::Value("start")}, {"listener_id", j::Value(id)}})).ok && !sc.running());
}

JAGE_TEST(audio_environment, inspector_and_audio_panel_drive_the_listener_and_overlay_without_a_scene_edit) {
    Scene sc("editor-audition-controls");
    (void)sc.make("Ears", {0, 0, 0}, "AudioListener", R"({"volume":0.25})");
    const auto inspector = ed::make_panel("inspector");
    const auto audio = ed::make_panel("audio");
    jage::ui::Document doc;
    const auto click = [&](ed::Panel& panel, const char* name) {
        doc.root().clear_children();
        panel.build(sc.s, doc.root());
        auto* button = doc.root().find(name);
        JAGE_CHECK(button != nullptr && button->on_click);
        if (button != nullptr && button->on_click) button->on_click(*button);
        sc.frames(1);
    };
    const std::size_t before = sc.steps();
    click(*inspector, "audio-hear-listener");
    JAGE_CHECK(sc.running() && au::engine().listener().volume == 0.25f && sc.weights().size() == 1);
    click(*audio, "audio-hear-camera");
    sc.s.camera.x = 2;
    sc.frames(1);
    JAGE_CHECK(sc.running() && au::engine().listener().position.x == 2 && au::engine().listener().volume == 1);
    click(*audio, "audio-place-listener");
    const auto pose = au::engine().listener().position;
    sc.s.camera.x = 3;
    sc.frames(1);
    JAGE_CHECK(sc.running() && au::engine().listener().position.x == pose.x && pose.z < sc.s.camera.z);
    float x = 0, y = 0, depth = 0;
    const float at[] = {pose.x, pose.y, pose.z};
    JAGE_CHECK(ed::world_to_view(sc.s.camera, kW, kH, at, x, y, depth));
    const auto drag = sc.s.run("gizmo.drag", obj({{"handle", j::Value("audition-listener")}, {"x0", j::Value(static_cast<double>(x))}, {"y0", j::Value(static_cast<double>(y))},
                                                {"x", j::Value(static_cast<double>(x + 24))}, {"y", j::Value(static_cast<double>(y))}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}}));
    sc.frames(1);
    JAGE_CHECK(drag.ok && au::engine().listener().position.x > pose.x);
    click(*inspector, "audio-toggle-overlay");
    const auto overlay = sc.s.run("audio.environment.overlay");
    JAGE_CHECK(overlay.ok && overlay.value.find("on")->as_bool() && !mix_text(overlay).empty());
    click(*audio, "audio-end-audition");
    JAGE_CHECK(!sc.running() && !sc.s.playing() && sc.steps() == before);
}

JAGE_TEST(audio_environment, live_mix_follows_the_listener_across_rooms_even_when_the_zone_count_stays_the_same) {
    Scene sc("editor-live-mix");
    const Rooms rooms(sc);
    JAGE_CHECK(sc.audition(parse(R"({"action":"start","position":[45,0,0]})")).ok);
    sc.frames(3);
    const auto audio = ed::make_panel("audio");
    const auto inspector = ed::make_panel("inspector");
    jage::ui::Document meters, doc;
    audio->build(sc.s, meters.root());
    inspector->build(sc.s, doc.root());
    const auto overlay = sc.s.run("audio.environment.overlay", parse(R"({"on":true})"));
    const std::string mix = mix_text(overlay);
    JAGE_CHECK(overlay.ok && mix.find("Zone Office 1.00") != std::string::npos && mix.find("Room Office") != std::string::npos);
    JAGE_CHECK(mix.find("Portal Door") != std::string::npos && mix.find("gain 1.00") != std::string::npos && mix.find("return") != std::string::npos);
    JAGE_CHECK(overlay.value.find("in_view")->as_double() > 0 && inspector_text(doc).find("Zone Office 1.00") != std::string::npos);
    JAGE_CHECK(sc.s.run("property.set", obj({{"id", j::Value(rooms.door)}, {"type", j::Value("AudioPortal")}, {"field", j::Value("open")}, {"value", j::Value(0.0)}})).ok);
    sc.frames(2);
    const auto closed = mix_text(sc.s.run("audio.environment.overlay"));
    JAGE_CHECK(closed.find("gain 0.06") != std::string::npos && closed.find("1200.00 Hz") != std::string::npos);
    JAGE_CHECK(sc.audition(parse(R"({"action":"listener","position":[35,0,0]})")).ok);
    sc.frames(2);
    inspector->tick(sc.s, doc.root(), 0.016f);
    audio->tick(sc.s, meters.root(), 0.016f);
    const auto* row = meters.root().find("audio-env-zone-0");
    const auto* label = row ? row->child(0) : nullptr;
    JAGE_CHECK(label != nullptr && label->text() == "Hangar");
    JAGE_CHECK(inspector_text(doc).find("Zone Hangar 1.00") != std::string::npos && inspector_text(doc).find("Zone Office") == std::string::npos);
    JAGE_CHECK(sc.audition(parse(R"({"action":"listener","position":[4.5,0,0]})")).ok);
    sc.frames(2);
    const auto env = sc.s.run("audio.environment");
    JAGE_CHECK(mix_text(env).find("Zone Hall 0.50") != std::string::npos && mix_text(env).find("Zone Booth 0.50") != std::string::npos);
    JAGE_CHECK(mix_text(sc.s.run("audio.environment.overlay")) == mix_text(env));
    JAGE_CHECK(j::write(mcp(sc.s, "audio.environment", obj({}))) == j::write(env.value));
    const auto off = sc.s.run("audio.environment.overlay", parse(R"({"on":false})"));
    JAGE_CHECK(off.ok && off.value.find("mix") && off.value.find("mix")->as_array().empty());
}

JAGE_TEST(audio_environment, the_mix_layer_has_the_same_offscreen_cli_and_mcp_draw_list) {
    Scene sc("editor-mix-twins");
    JAGE_CHECK(sc.s.run("scene.save").ok);
    const std::string_view args[] = {"edit", "audio.environment.overlay", "--project", sc.dir, "--scene", "main", "on=true", R"(layers=["mix"])"};
    p::ProcessResult res;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, res) && res.exit_code == 0);
    j::Value cli = parse(res.stdout_text);
    j::Value channel = mcp(sc.s, "audio.environment.overlay", parse(R"({"on":true,"layers":["mix"]})"));
    JAGE_CHECK(cli.find("mix") != nullptr && channel.find("mix") != nullptr);
    if (!cli.find("mix") || !channel.find("mix")) return;
    cli.set("draw_ms", j::Value(0));
    channel.set("draw_ms", j::Value(0));
    JAGE_CHECK(j::write(cli) == j::write(channel));
}

JAGE_TEST(audio_environment, cli_and_mcp_start_on_the_same_placed_listener) {
    Scene sc("editor-placed-twins");
    const auto id = sc.make("Boom", {1, 0, 0}, "AudioListener", R"({"volume":0.5})");
    JAGE_CHECK(sc.s.run("scene.save").ok);
    const std::string target = "listener_id=" + id;
    const std::string_view args[] = {"edit", "audio.audition", "--project", sc.dir, "--scene", "main", "action=start", target};
    const std::pair<std::string, std::string> device[] = {{"JAGE_AUDIO_DEVICE", "offline"}};
    p::ProcessResult res;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, JAGE_CLI_BINARY, args, res, {}, device) && res.exit_code == 0);
    j::Value cli = parse(res.stdout_text);
    j::Value channel = mcp(sc.s, "audio.audition", obj({{"action", j::Value("start")}, {"listener_id", j::Value(id)}}));
    JAGE_CHECK(cli.find("listener_id") && channel.find("listener_id") && cli.find("listener_id")->as_string() == id);
    if (!cli.find("listener_id") || !channel.find("listener_id")) return;
    cli.set("physics_sync_ms", j::Value(0));
    channel.set("physics_sync_ms", j::Value(0));
    JAGE_CHECK(j::write(cli) == j::write(channel) && !sc.s.playing());
}
