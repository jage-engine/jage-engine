#include <algorithm>
#include <cmath>

#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/editor/entity_menu.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/object_why.hpp"
#include "why_frame.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/ui_authoring.hpp"
#include "jage/navigation/navigation.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"

namespace {
namespace ed = jage::editor;
namespace sc = jage::scene;
namespace p = jage::platform;
namespace au = jage::audio;
using jage::core::json::Object;
using jage::core::json::Array;
using jage::core::json::Value;

std::string field(const Value& v, std::string_view key) {
    const auto* f = v.find(key);
    return f ? f->as_string() : std::string();
}

struct Case {
    jage::test::TempDir dir;
    ed::Session s;
    sc::LocalId id;
    explicit Case(const char* tag, bool sound = false) : dir(tag, false) {
        s.autosave_enabled = false;
        std::string error;
        JAGE_CHECK(sc::Project::create(dir.path(), "Questions", error));
        if (sound) {
            au::EngineDesc desc;
            desc.device = "offline";
            JAGE_CHECK(au::engine().running() || au::engine().start(desc, error));
            jage::assets::AudioClip clip;
            clip.channels = 1;
            clip.sample_rate = 48000;
            clip.samples.resize(4800);
            for (std::size_t i = 0; i < clip.samples.size(); ++i) clip.samples[i] = 0.1f * std::sin(static_cast<float>(i) * 0.06f);
            JAGE_CHECK(p::write_file(p::join(dir.path(), "assets/tone.wav"), jage::assets::encode_wav(clip)));
            JAGE_CHECK(p::write_text(p::join(dir.path(), "assets.manifest.json"), R"({"version":1,"default_licence":"proprietary","entries":[{"id":"00000000000000a1","path":"tone.wav","licence":"proprietary"}]})"));
        }
        JAGE_CHECK(s.open_project(dir.path(), error) && s.open_scene("main", error));
        id = make("Crate");
    }
    ~Case() { s.shutdown(); }
    sc::LocalId make(const char* name, sc::LocalId parent = {}) {
        Object params{{"name", Value(name)}, {"transform", Value(true)}};
        if (parent.valid()) params.emplace_back("parent", Value(parent.str()));
        JAGE_CHECK(s.run("entity.create", Value(std::move(params))).ok);
        return s.primary();
    }
    void add(const char* type, Object fields = {}, sc::LocalId target = {}) {
        JAGE_CHECK(s.run("component.add", Value(Object{{"id", Value((target.valid() ? target : id).str())}, {"type", Value(type)}, {"value", Value(std::move(fields))}})).ok);
    }
    Value ask(const char* question, Object args = {}) {
        args.emplace_back("id", Value(id.str()));
        args.emplace_back("question", Value(question));
        auto r = s.run("object.why", Value(std::move(args)));
        JAGE_CHECK(r.ok && field(r.value, "id") == id.str());
        return r.value;
    }
    Value check(const char* question, const char* cause, Object args = {}) {
        const auto result = ask(question, std::move(args));
        const auto* rows = result.find("findings");
        JAGE_CHECK(rows && !rows->as_array().empty());
        if (!rows || rows->as_array().empty()) return {};
        const auto& row = rows->as_array().front();
        JAGE_CHECK(field(row, "id") == cause && !field(row, "field").empty() && field(result, "summary") == field(row, "summary"));
        return row;
    }
    void cure(const char* question, const char* cause, Object args = {}) {
        const auto row = check(question, cause, args);
        const auto* params = row.find("params");
        JAGE_CHECK(params && !field(row, "command").empty());
        if (!params) return;
        const auto before = s.active()->doc->content_hash();
        JAGE_CHECK(s.run(field(row, "command"), *params).ok);
        const auto fixed = ask(question, args);
        if (const auto* rows = fixed.find("findings"))
            for (const auto& issue : rows->as_array()) JAGE_CHECK(field(issue, "id") != cause);
        JAGE_CHECK(s.run("edit.undo").ok && before == s.active()->doc->content_hash());
        (void)check(question, cause, std::move(args));
        if (std::string_view(question) == "sound") {
            JAGE_CHECK(s.run("edit.redo").ok);
            hear();
        }
    }
    void hear() {
        auto& mixer = au::engine();
        mixer.trace_parameters(true);
        (void)mixer.take_parameter_trace();
        play();
        bool audible = false, observed = false;
        for (int i = 0; i < 400 && !(audible && observed); ++i) {
            s.tick(1.0f / 60);
            for (const auto& block : mixer.take_parameter_trace()) if (block.rms > 1e-4f) audible = true;
            if (audible) observed = field(ask("sound"), "state") == "ok";
            if (!observed) p::sleep_ns(1'000'000);
        }
        mixer.trace_parameters(false);
        JAGE_CHECK(audible && observed);
        JAGE_CHECK(s.run("play.stop").ok);
    }
    void play() { JAGE_CHECK(s.run("play.start").ok && s.playing()); }
    void body() { add("Collider"); add("RigidBody"); }
};

JAGE_TEST(object_why, question_is_available_in_the_menu_palette_inspector_and_mcp) {
    Case c("why-menu");
    ed::EntityMenu menu;
    menu.id = c.id;
    auto items = ed::entity_menu_items(c.s, menu);
    const auto it = std::ranges::find_if(items, [](const auto& m) { return m.name == "why"; });
    JAGE_CHECK(it != items.end() && it->run);
    if (it != items.end() && it->run) it->run();
    const auto* command = ed::find_editor_command("object.why");
    JAGE_CHECK(command && command->title == "Why?");
    auto inspector = ed::make_panel("inspector");
    jage::ui::Document doc;
    inspector->build(c.s, doc.root());
    JAGE_CHECK(doc.find("inspector-why") && doc.find("why-visible") && doc.find("why-click"));
    ed::McpServer mcp(c.s, ed::ToolSurface::Channel);
    const auto reply = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"object.why","arguments":{"question":"collide"}}})");
    JAGE_CHECK(reply.contains("collider.missing"));
    JAGE_CHECK(!c.s.run("object.why", Value(Object{{"question", Value("other")}})).ok);
    JAGE_CHECK(!c.s.run("object.why", Value(Object{{"id", Value("missing")}})).ok);
}

JAGE_TEST(object_why, hidden_eye) {
    Case c("why-eye");
    c.add("CsgCombine");
    JAGE_CHECK(c.s.run("view.hide", Value(Object{{"id", Value(c.id.str())}, {"on", Value(true)}})).ok);
    (void)c.check("visible", "view.hidden");
}
JAGE_TEST(object_why, switched_off_object) {
    Case c("why-off");
    c.add("CsgCombine");
    c.add("Enabled", {{"value", Value(false)}});
    (void)c.check("visible", "object.off");
}
JAGE_TEST(object_why, switched_off_parent) {
    Case c("why-parent");
    c.add("Enabled", {{"value", Value(false)}});
    c.id = c.make("Wheel", c.id);
    c.add("CsgCombine");
    JAGE_CHECK(field(c.check("visible", "parent.off"), "summary").contains("Crate"));
}
JAGE_TEST(object_why, a_frame_never_waits_for_a_picture) {
    Case c("why-frame");
    c.add("CsgCombine");
    const auto before = jage::core::frame_load_waits().count;
    c.s.frame_loop = true;
    const jage::core::FrameThread frame("Why test");
    const auto result = c.ask("visible");
    c.s.frame_loop = false;
    JAGE_CHECK(field(result, "state") == "pending" && jage::core::frame_load_waits().count == before);
}
JAGE_TEST(object_why, no_mesh) {
    Case c("why-empty");
    c.add("MeshRenderer");
    (void)c.check("visible", "mesh.missing");
}
JAGE_TEST(object_why, empty_object_gets_a_renderer_in_one_step) {
    Case c("why-renderer");
    c.cure("visible", "mesh.none");
}
JAGE_TEST(object_why, zero_scale) {
    Case c("why-zero");
    c.add("CsgCombine");
    c.add("Transform", {{"scale", Value(Array{Value(0), Value(1), Value(1)})}});
    (void)c.check("visible", "transform.scale");
}
JAGE_TEST(object_why, all_causes_in_order) {
    Case c("why-order");
    c.add("Enabled", {{"value", Value(false)}});
    auto answer = c.ask("visible");
    const auto* rows = answer.find("findings");
    JAGE_CHECK(rows && rows->as_array().size() == 2 && field(rows->as_array().front(), "id") == "object.off" && field(rows->as_array().back(), "id") == "mesh.none");
}
JAGE_TEST(object_why, stopped_play) {
    Case c("why-play");
    c.body();
    (void)c.check("move", "play.stopped");
}
JAGE_TEST(object_why, no_body) {
    Case c("why-body");
    c.add("Collider");
    c.play();
    (void)c.check("move", "body.missing");
}
JAGE_TEST(object_why, fixed_body_reads_the_play_world) {
    Case c("why-fixed");
    c.body();
    c.play();
    auto* body = c.s.world()->get<jage::physics::RigidBody>(c.s.play_entity(c.id));
    JAGE_CHECK(body);
    if (!body) return;
    body->motion = jage::physics::MotionType::Static;
    (void)c.check("move", "body.static");
    body->motion = jage::physics::MotionType::Dynamic;
    body->linear_velocity.x = 2;
    JAGE_CHECK(field(c.ask("move"), "state") == "ok");
}
JAGE_TEST(object_why, sleeping_body) {
    Case c("why-sleep");
    c.body();
    c.play();
    auto* body = c.s.world()->get<jage::physics::RigidBody>(c.s.play_entity(c.id));
    JAGE_CHECK(body);
    if (body) { body->sleeping = true; (void)c.check("move", "body.asleep"); }
}
JAGE_TEST(object_why, locked_axes) {
    Case c("why-axes");
    auto goal = c.make("Anchor");
    c.body();
    c.add("TransformConstraint", {{"kind", Value("Position")}, {"axes", Value(7)},
        {"sources", Value(Array{Value(Object{{"entity", Value(goal.str())}, {"weight", Value(1.0)}})})}});
    c.play();
    (void)c.check("move", "body.axes");
}
JAGE_TEST(object_why, failed_script_names_the_component) {
    Case c("why-script");
    c.body();
    c.play();
    c.s.log(jage::core::Severity::Error, "scripting", "Wheel RigidBody driver failed");
    JAGE_CHECK(!jage::core::json::write_line(c.ask("move")).contains("script.failed"));
    c.s.log(jage::core::Severity::Error, "scripting", "Crate RigidBody driver failed");
    (void)c.check("move", "script.failed");
}
JAGE_TEST(object_why, uncompiled_script) {
    Case c("why-compile");
    c.body();
    c.s.play_not_started("script build did not compile");
    (void)c.check("move", "script.compile");
}
JAGE_TEST(object_why, no_path) {
    Case c("why-path");
    c.add("NavAgent");
    c.play();
    auto* agent = c.s.world()->get<jage::navigation::NavAgent>(c.s.play_entity(c.id));
    JAGE_CHECK(agent);
    if (agent) { agent->state = jage::navigation::NavAgentState::NoPath; (void)c.check("move", "navigation.path"); }
}
JAGE_TEST(object_why, missing_collider) {
    Case c("why-shape");
    c.cure("collide", "collider.missing");
}
JAGE_TEST(object_why, no_triangles) {
    Case c("why-triangles");
    c.add("Collider", {{"shape", Value("Mesh")}, {"mesh", Value("")}});
    c.cure("collide", "collider.triangles");
}
JAGE_TEST(object_why, trigger_warns_and_undo_restores_it) {
    Case c("why-trigger");
    c.add("Collider", {{"trigger", Value(true)}});
    JAGE_CHECK(field(c.check("collide", "collider.trigger"), "summary").contains("events"));
    c.cure("collide", "collider.trigger");
}
JAGE_TEST(object_why, the_trigger_edit_stops_a_falling_body_and_undo_lets_it_through) {
    Case c("why-impact");
    c.add("Collider", {{"trigger", Value(true)}});
    const auto weight = c.make("Weight");
    c.add("Transform", {{"position", Value(Array{0, 2, 0})}}, weight);
    c.add("Collider", {}, weight);
    c.add("RigidBody", {}, weight);
    const auto drop = [&] {
        c.play();
        for (int i = 0; i < 60; ++i) JAGE_CHECK(c.s.run("play.step").ok);
        const auto body = jage::physics::body_state(*c.s.world(), c.s.play_entity(weight));
        JAGE_CHECK(body.exists && c.s.run("play.stop").ok);
        return body.position.y;
    };
    const auto row = c.check("collide", "collider.trigger");
    const auto* params = row.find("params");
    if (!params) return;
    JAGE_CHECK(c.s.run(field(row, "command"), *params).ok && drop() > 0.8f);
    JAGE_CHECK(c.s.run("edit.undo").ok && drop() < 0);
}
JAGE_TEST(object_why, other_side_of_layer_pair) {
    Case c("why-layer");
    c.add("Collider", {{"layer", Value(3)}});
    const auto other = c.make("Floor");
    c.add("Collider", {{"collides_with", Value(1)}}, other);
    c.cure("collide", "collider.layers", {{"other", Value(other.str())}});
}
JAGE_TEST(object_why, no_listener) {
    Case c("why-listener", true);
    c.add("AudioSource", {{"clip", Value("00000000000000a1")}, {"loop", Value(true)}, {"play_on_awake", Value(true)}});
    c.cure("sound", "sound.listener");
}
JAGE_TEST(object_why, too_far_for_linear_rolloff) {
    Case c("why-distance", true);
    const auto ear = c.make("Ear");
    c.add("AudioListener", {}, ear);
    c.add("Transform", {{"position", Value(Array{0, 0, 20})}}, ear);
    c.add("AudioSource", {{"clip", Value("00000000000000a1")}, {"loop", Value(true)}, {"play_on_awake", Value(true)}, {"rolloff", Value("Linear")}, {"spatial_blend", Value(1)}, {"max_distance", Value(5)}});
    c.cure("sound", "sound.distance");
}
JAGE_TEST(object_why, zero_volume) {
    Case c("why-volume", true);
    c.add("AudioListener");
    c.add("AudioSource", {{"clip", Value("00000000000000a1")}, {"loop", Value(true)}, {"play_on_awake", Value(true)}, {"volume", Value(0.0)}});
    c.cure("sound", "sound.volume");
}
JAGE_TEST(object_why, silent_bus) {
    Case c("why-bus", true);
    c.add("AudioListener");
    au::BusDesc desc;
    desc.id = "quiet";
    auto& engine = au::engine();
    const auto bus = engine.define_bus(desc);
    engine.set_bus_mute(bus, true);
    c.add("AudioSource", {{"clip", Value("00000000000000a1")}, {"loop", Value(true)}, {"play_on_awake", Value(true)}, {"bus", Value("quiet")}});
    c.cure("sound", "sound.bus");
}
JAGE_TEST(object_why, missing_clip) {
    Case c("why-clip");
    c.add("AudioListener");
    c.add("AudioSource");
    (void)c.check("sound", "sound.clip");
}

void button_case(const char* tag, const std::string& issue) {
    if (!jage::test::require_native_backend("the Game View pointer")) return;
    Case c(tag);
    const auto made = c.s.run("ui.new");
    JAGE_CHECK(made.ok);
    if (!made.ok) return;
    c.id = c.s.primary();
    std::string error;
    JAGE_CHECK(ed::game_view(c.s).render_now(error));
    const auto handle = ed::ui_document_of(c.s, c.id);
    auto* doc = jage::scripting::bindings::ui_document(handle);
    auto* button = doc ? doc->find("start") : nullptr;
    JAGE_CHECK(button);
    if (!button) return;
    if (issue == "click.disabled") button->set_enabled(false);
    if (issue == "click.pointer") button->set_picking(false);
    if (issue == "click.covered") {
        auto& cover = ed::add_child(doc->root(), "Button", "Cover", "", "Cover");
        cover.set_inline_style("position: absolute; left: 0; top: 0; width: 100%; height: 100%;");
        (void)doc->update();
    }
    Object args{{"element", Value("start")}};
    if (!issue.empty()) (void)c.check("click", issue.c_str(), args);
    else JAGE_CHECK(field(c.ask("click", args), "state") == "ok");
}
void waiting_for_draw(bool pipeline) {
    Case c(pipeline ? "why-program" : "why-loading");
    c.add("CsgCombine");
    const auto& doc = *c.s.active()->doc;
    ed::WhyQuery question{c.s, doc, *doc.find(c.id), "visible", {}, "scene", nullptr, {}, {}, {}};
    ed::CameraEvidence frame;
    frame.decision = pipeline ? jage::renderer::Renderer::CameraDecision::Submitted : jage::renderer::Renderer::CameraDecision::Waiting;
    frame.pipeline = pipeline;
    ed::explain_camera(question, frame);
    JAGE_CHECK(question.findings.size() == 1 && field(question.findings.front(), "state") == "pending" &&
               field(question.findings.front(), "id") == (pipeline ? "pipeline.loading" : "mesh.loading"));
    question.findings.clear();
    frame.decision = jage::renderer::Renderer::CameraDecision::Submitted;
    frame.pipeline = false;
    frame.pixels = frame.silhouette = 12;
    frame.x = 2;
    frame.y = 3;
    ed::explain_camera(question, frame);
    JAGE_CHECK(question.findings.empty() && question.observed.contains("12 pixels") && question.observed.contains("(2, 3)"));
}
JAGE_TEST(object_why, mesh_still_loading) { waiting_for_draw(false); }
JAGE_TEST(object_why, pipeline_still_loading) { waiting_for_draw(true); }
JAGE_TEST(object_why, document_is_switched_off) {
    Case c("why-document");
    c.add("UiDocument", {{"visible", Value(false)}});
    (void)c.check("click", "click.off");
}
JAGE_TEST(object_why, disabled_button) { button_case("why-disabled", "click.disabled"); }
JAGE_TEST(object_why, pointer_ignored) { button_case("why-ignore", "click.pointer"); }
JAGE_TEST(object_why, covered_button) { button_case("why-cover", "click.covered"); }
JAGE_TEST(object_why, button_receives_pointer) { button_case("why-ok", ""); }
}  // namespace
