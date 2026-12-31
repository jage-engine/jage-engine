#include <string>
#include <string_view>

#include "jage/assets/assets.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace {
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
using j::Value;
using j::Object;
using Text = std::string_view;

constexpr Text path = "shots/ramp.sequence.json";

std::string bytes(Text root, Text file = "assets/shots/ramp.sequence.json") {
    std::string out;
    (void)p::read_text(p::join(root, file), out);
    return out;
}

bool project(const std::string& root) {
    std::string error;
    return jage::scene::Project::create(root, "demo", error);
}

Value args(Text text) {
    Value value;
    j::ParseError error;
    JAGE_CHECK(j::parse(text, value, error));
    value.set("path", path);
    return value;
}

bool call(ed::McpServer& server, Text name, const Value& params) {
    const Value rpc(Object{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"},
                           {"params", Object{{"name", name}, {"arguments", params}}}});
    const auto reply = server.handle(j::write(rpc));
    return reply.find(R"("isError":false)") != std::string::npos;
}

struct Step { Text command, params; };
constexpr Step edits[] = {
    {"sequence.new", R"({"duration_ns":100,"frame_rate":30})"},
    {"sequence.set", R"({"value":{"time":"unscaled","duration_ns":200}})"},
    {"sequence.binding.add", R"({"value":{"name":"panel","kind":"scene"}})"},
    {"sequence.binding.set", R"({"name":"panel","value":{"kind":"runtime"}})"},
    {"sequence.track.add", R"({"value":{"id":7,"type":"property","target":"panel","path":"Transform.position.x"}})"},
    {"sequence.track.set", R"({"track":7,"value":{"after":"restore"}})"},
    {"sequence.key.set", R"({"track":7,"value":{"t":8,"v":1}})"},
    {"sequence.keys.set", R"({"track":7,"keys":[{"t":9,"v":2},{"t":8,"v":3}]})"},
    {"sequence.undo", "{}"},
    {"sequence.redo", "{}"},
    {"sequence.key.remove", R"({"track":7,"t":8})"},
    {"sequence.track.add", R"({"value":{"id":12,"type":"subtitle"}})"},
    {"sequence.track.move", R"({"track":12,"index":0})"},
    {"sequence.clip.add", R"({"track":12,"value":{"start_ns":10,"end_ns":40,"term":"launch"}})"},
    {"sequence.clip.split", R"({"track":12,"index":0,"t":30})"},
    {"sequence.clip.set", R"({"track":12,"index":1,"value":{"term":"lift"}})"},
    {"sequence.clip.remove", R"({"track":12,"index":0})"},
    {"sequence.marker.add", R"({"value":{"t":30,"name":"rise"}})"},
    {"sequence.marker.remove", R"({"index":0})"},
    {"sequence.track.remove", R"({"track":7})"},
    {"sequence.binding.remove", R"({"name":"panel"})"},
    {"sequence.validate", "{}"},
    {"sequence.get", "{}"},
};

bool start(ed::Session& s, const std::string& root) {
    s.autosave_enabled = false;
    std::string error;
    return project(root) && s.open_project(root, error) && s.open_scene("main", error) != nullptr;
}

void replay(Text log, const std::string& root, const std::string& expected) {
    JAGE_CHECK(project(root));
    p::ProcessResult result;
    const Text cmd[] = {"edit", "replay", log, "--project", root, "--scene", "main"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cmd, result));
    JAGE_CHECK(bytes(root) == expected);
    for (Text query : {"sequence.get", "sequence.validate"}) {
        const Text inspect[] = {"edit", query, "--project", root, "path=shots/ramp.sequence.json"};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, inspect, result));
    }
}
}  // namespace

JAGE_TEST(sequencer, document_commands_share_one_checked_edit_path_and_replay) {
    const jage::test::TempDir first("sequence-edit", false), second("sequence-mcp", false), third("sequence-cli", false);
    const auto log = p::join(first.path(), "cache/sequence.log");
    ed::Session s;
    JAGE_CHECK(start(s, first.path()));
    s.set_command_log(log);
    std::string one, many;
    for (const auto& step : edits) {
        const auto result = s.run(step.command, args(step.params));
        JAGE_CHECK(result.ok);
        if (!result.ok) return;
        const auto text = bytes(first.path());
        if (step.command == "sequence.key.set") one = text;
        if (step.command == "sequence.keys.set") {
            many = text;
            JAGE_CHECK(many.find(R"("t":8,"v":3)") != std::string::npos && many.find(R"("t":9,"v":2)") != std::string::npos);
        }
        if (step.command == "sequence.undo") JAGE_CHECK(text == one);
        if (step.command == "sequence.redo") JAGE_CHECK(text == many);
        if (step.command == "sequence.track.move") JAGE_CHECK(text.find(R"("order":0)") != std::string::npos);
        if (step.command == "sequence.get") JAGE_CHECK(result.value.find("document") != nullptr);
    }
    const auto saved = bytes(first.path());
    JAGE_CHECK(saved.find(R"("start_ns":30,"term":"lift")") != std::string::npos && saved.find("panel") == std::string::npos);
    s.set_command_log("");
    ed::Session other;
    JAGE_CHECK(start(other, second.path()));
    ed::McpServer server(other);
    for (const auto& step : edits) JAGE_CHECK(call(server, step.command, args(step.params)));
    JAGE_CHECK(bytes(second.path()) == saved);
    replay(log, third.path(), saved);
}

JAGE_TEST(sequencer, invalid_edits_and_stale_undo_preserve_external_bytes) {
    const jage::test::TempDir root("sequence-invalid", false);
    ed::Session s;
    JAGE_CHECK(start(s, root.path()));
    JAGE_CHECK(!s.run("sequence.new", Object{{"path", "../bad.sequence.json"}}).ok);
    JAGE_CHECK(!s.run("sequence.new", Object{{"path", "other.json"}}).ok);
    for (const auto& step : edits) {
        const auto result = s.run(step.command, args(step.params));
        JAGE_CHECK(result.ok);
        if (!result.ok) return;
        if (step.command == "sequence.key.set") break;
    }
    const auto before = bytes(root.path());
    JAGE_CHECK(!s.run("sequence.new", args("{}")).ok);
    JAGE_CHECK(!s.run("sequence.binding.remove", args(R"({"name":"panel"})")).ok);
    JAGE_CHECK(!s.run("sequence.key.remove", args(R"({"track":42,"t":0})")).ok);
    JAGE_CHECK(!s.run("sequence.keys.set", args(R"({"track":7,"keys":[{"t":10,"v":9},{"t":201,"v":1}]})")).ok);
    JAGE_CHECK(!s.run("sequence.track.set", args(R"({"track":7,"value":{"target":"no"}})")).ok);
    JAGE_CHECK(bytes(root.path()) == before);
    JAGE_CHECK(p::write_text(p::join(root.path(), "assets/shots/ramp.sequence.json"), before + " "));
    JAGE_CHECK(!s.run("sequence.undo", args("{}")).ok && bytes(root.path()) == before + " ");
}

JAGE_TEST(sequencer, capture_reads_a_scene_property_at_the_playhead) {
    const jage::test::TempDir root("sequence-capture", false);
    ed::Session s;
    JAGE_CHECK(start(s, root.path()));
    const auto entity = s.run("entity.create", Object{{"name", "panel"}});
    if (!entity.ok || !entity.value.find("created")) { JAGE_CHECK(false); return; }
    const auto id = *entity.value.find("created");
    JAGE_CHECK(s.run("component.add", Object{{"id", id}, {"type", "Transform"}, {"value", Object{{"position", j::Array{5, 6, 7}}}}}).ok);
    for (const auto& step : edits) {
        const auto result = s.run(step.command, args(step.params));
        JAGE_CHECK(result.ok);
        if (!result.ok) return;
        if (step.command == "sequence.track.add") break;
    }
    const Value capture(Object{{"path", path}, {"id", id}, {"track", 7}, {"t", 20}});
    JAGE_CHECK(s.run("sequence.key.capture", capture).ok);
    JAGE_CHECK(bytes(root.path()).find(R"("t":20,"v":5)") != std::string::npos);
    ed::McpServer server(s);
    JAGE_CHECK(call(server, "sequence.key.capture", capture));
    JAGE_CHECK(!s.run("sequence.key.capture", args(R"({"id":"absent","track":7,"t":3})")).ok);
}

JAGE_TEST(sequencer, a_shot_and_its_stable_director_binding_undo_as_one_edit) {
    const jage::test::TempDir first("sequence-camera", false), second("sequence-camera-replay", false);
    const auto log = p::join(first.path(), "cache/shot.log");
    ed::Session s;
    JAGE_CHECK(start(s, first.path()));
    s.set_command_log(log);
    const auto host = s.run("entity.create", Object{{"name", "Director"}});
    const auto panel = s.run("entity.create", Object{{"name", "Panel"}});
    if (!host.value.find("created") || !panel.value.find("created")) { JAGE_CHECK(false); return; }
    const auto director = *host.value.find("created");
    const auto target = *panel.value.find("created");
    JAGE_CHECK(s.run("sequence.new", args(R"({"duration_ns":100})")).ok);
    JAGE_CHECK(s.run("sequence.binding.add", args(R"({"value":{"name":"panel","kind":"scene"}})")).ok);
    const Value bind(Object{{"path", path}, {"name", "panel"}, {"director", director}, {"id", target}});
    const auto linked = s.run("sequence.director.bind", bind);
    jage::test::check(linked.ok, linked.error);
    if (!linked.ok) return;
    auto& doc = *s.active()->doc;
    const auto* actor = doc.find_name("Panel");
    const auto* holder = doc.find_name("Director");
    if (!actor || !holder || !holder->components.contains("SequenceDirector")) { JAGE_CHECK(false); return; }
    const auto& component = holder->components.at("SequenceDirector");
    JAGE_CHECK(j::write(component).find(jage::scene::stable_ref_text(actor->stable)) != std::string::npos);
    JAGE_CHECK(s.run("edit.undo").ok && !doc.find_name("Director")->components.contains("SequenceDirector"));
    JAGE_CHECK(s.run("edit.redo").ok);
    const auto before = bytes(first.path());
    const auto scene_objects = [&] {
        auto header = doc.scene_json();
        header.erase("next_id");
        auto text = j::write(header);
        const auto roots = doc.roots();
        for (auto id : roots) text += j::write(doc.entity_json(id));
        return text;
    };
    const auto prior_objects = scene_objects();
    const auto undo_count = s.active()->undo->undo_count();
    s.camera.x = 11;
    s.camera.fov = 43;
    const Value shot(Object{{"path", path}, {"name", "Ramp"}, {"director", director}, {"track", 6}, {"t", 10}, {"end_ns", 90}});
    const auto created = s.run("sequence.shot.from_view", shot);
    jage::test::check(created.ok, created.error);
    if (!created.ok) return;
    const auto* camera = doc.find_name("Ramp");
    if (!camera || !camera->components.contains("VirtualCamera") || !camera->components.contains("Transform")) { JAGE_CHECK(false); return; }
    const auto* fov = camera->components.at("VirtualCamera").find("fov");
    const auto* position = camera->components.at("Transform").find("position");
    JAGE_CHECK(fov && fov->as_double() == 43 && position && !position->as_array().empty() && position->as_array()[0].as_double() == 11);
    const auto saved = bytes(first.path());
    const auto final_hash = doc.content_hash();
    JAGE_CHECK(saved.find(R"("camera":"Ramp")") != std::string::npos && bytes(first.path()) != before);
    JAGE_CHECK(!s.run("sequence.shot.from_view", shot).ok && doc.content_hash() == final_hash);
    JAGE_CHECK(s.active()->undo->undo_count() == undo_count + 1);
    const auto undone = s.run("sequence.undo", args("{}"));
    jage::test::check(undone.ok, undone.error);
    JAGE_CHECK(s.active()->undo->undo_count() == undo_count);
    JAGE_CHECK(scene_objects() == prior_objects && doc.find_name("Ramp") == nullptr);
    JAGE_CHECK(bytes(first.path()) == before);
    JAGE_CHECK(s.run("sequence.redo", args("{}")).ok && doc.content_hash() == final_hash && bytes(first.path()) == saved);
    const auto id = created.value.find("created");
    if (!id) { JAGE_CHECK(false); return; }
    const auto object = "scenes/main/objects/" + id->as_string() + ".json";
    JAGE_CHECK(s.run("scene.save").ok);
    s.set_command_log("");
    replay(log, second.path(), saved);
    JAGE_CHECK(!bytes(first.path(), object).empty() && bytes(second.path(), object) == bytes(first.path(), object));
    ed::McpServer server(s);
    JAGE_CHECK(call(server, "sequence.director.bind", bind));
    auto another = shot;
    another.set("name", "Orbit");
    JAGE_CHECK(call(server, "sequence.shot.from_view", another) && doc.find_name("Orbit"));
}


JAGE_TEST(sequencer, project_only_history_refuses_to_turn_another_document) {
    const jage::test::TempDir root("sequence-history", false);
    ed::Session s;
    std::string error;
    JAGE_CHECK(project(root.path()) && s.open_project(root.path(), error));
    const auto file = args("{}");
    const Value other(Object{{"path", "other.sequence.json"}});
    JAGE_CHECK(s.run("sequence.new", file).ok);
    JAGE_CHECK(s.run("sequence.new", other).ok);
    const auto empty = bytes(root.path());
    JAGE_CHECK(s.run("sequence.set", args(R"({"value":{"duration_ns":80}})")).ok);
    JAGE_CHECK(!s.run("sequence.undo", other).ok);
    JAGE_CHECK(bytes(root.path()) != empty);
    JAGE_CHECK(s.run("sequence.undo", file).ok && bytes(root.path()) == empty);
}

JAGE_TEST(sequencer, spawn_bindings_validate_the_registered_prefab_and_keep_the_manifest_id) {
    const jage::test::TempDir root("jage-sequence-spawn", false);
    ed::Session s;
    JAGE_CHECK(start(s, root.path()));
    std::string error;
    JAGE_CHECK(s.project()->add_document("landing", "prefab") && s.project()->save(error));
    const auto file = p::join(root.path(), "assets/landing.prefab");
    JAGE_CHECK(p::write_text(file, R"({"prefab":"missing"})"));
    s.assets()->scan();
    const auto asset = s.assets()->find_path("landing.prefab");
    JAGE_CHECK(asset != nullptr);
    if (!asset) return;
    const auto id = asset->id.str();
    const Value spawn(Object{{"path", path}, {"value", Object{{"name", "ramp"}, {"kind", "spawn"}, {"prefab", id}}}});
    JAGE_CHECK(s.run("sequence.new", args("{}")).ok);
    const auto before = bytes(root.path());
    const auto refused = s.run("sequence.binding.add", spawn);
    JAGE_CHECK(!refused.ok && refused.error.find("landing.prefab") != std::string::npos && bytes(root.path()) == before);
    JAGE_CHECK(p::write_text(file, R"({"prefab":"landing"})"));
    ed::McpServer mcp(s);
    JAGE_CHECK(call(mcp, "sequence.binding.add", spawn));
    JAGE_CHECK(bytes(root.path()).find(id) != std::string::npos);
    JAGE_CHECK(s.run("sequence.validate", args("{}")).ok);
    JAGE_CHECK(p::write_text(file, R"({"prefab":"main"})"));
    JAGE_CHECK(!call(mcp, "sequence.validate", args("{}")));
}

JAGE_TEST(sequencer, a_known_issue_admits_unrelated_edits_and_refuses_new_issues) {
    const jage::test::TempDir root("jage-sequence-known-issue", false);
    ed::Session s;
    JAGE_CHECK(start(s, root.path()));
    std::string error;
    JAGE_CHECK(s.project()->add_document("landing", "prefab") && s.project()->save(error));
    const auto file = p::join(root.path(), "assets/landing.prefab");
    JAGE_CHECK(p::write_text(file, R"({"prefab":"landing"})"));
    s.assets()->scan();
    const auto asset = s.assets()->find_path("landing.prefab");
    JAGE_CHECK(asset != nullptr);
    if (!asset) return;
    const Value spawn(Object{{"path", path}, {"value", Object{{"name", "ramp"}, {"kind", "spawn"}, {"prefab", asset->id.str()}}}});
    JAGE_CHECK(s.run("sequence.new", args(R"({"duration_ns":100})")).ok);
    JAGE_CHECK(s.run("sequence.binding.add", spawn).ok);
    JAGE_CHECK(p::write_text(file, R"({"prefab":"main"})"));
    JAGE_CHECK(!s.run("sequence.validate", args("{}")).ok);
    JAGE_CHECK(s.run("sequence.marker.add", args(R"({"value":{"t":30,"name":"rise"}})")).ok);
    JAGE_CHECK(bytes(root.path()).find("rise") != std::string::npos);
    const auto before = bytes(root.path());
    const auto refused = s.run("sequence.track.add", args(R"({"value":{"id":4,"type":"transform","target":"nobody"}})"));
    JAGE_CHECK(!refused.ok && refused.error.find("nobody") != std::string::npos && bytes(root.path()) == before);
}

JAGE_TEST(sequencer, validate_names_a_mirrored_clip_on_a_rig_whose_avatar_pairs_no_sides) {
    const jage::test::TempDir root("jage-sequence-mirror", false);
    ed::Session s;
    JAGE_CHECK(start(s, root.path()));
    const auto avatar = p::join(root.path(), "assets/legs.avatar.json");
    const auto write = [&](Text map) {
        return p::write_text(avatar, std::string(R"({"format":"jage-avatar","name":"Legs","profile":"humanoid",
            "bones":[{"name":"Hips"},{"name":"LeftUpperLeg","parent":0,"t":[1,0,0]},{"name":"RightUpperLeg","parent":0,"t":[-1,0,0]}],
            "map":[)") + std::string(map) + "]}");
    };
    JAGE_CHECK(write(R"({"slot":"Hips","bone":"Hips"})"));
    s.assets()->scan();
    const auto record = s.assets()->find_path("legs.avatar.json");
    JAGE_CHECK(record != nullptr);
    if (!record) return;
    const auto id = record->id.str();
    const auto hero = s.run("entity.create", Object{{"name", "Hero"}});
    const auto host = s.run("entity.create", Object{{"name", "Director"}});
    if (!hero.value.find("created") || !host.value.find("created")) { JAGE_CHECK(false); return; }
    const auto actor = *hero.value.find("created");
    JAGE_CHECK(s.run("component.add", Object{{"id", actor}, {"type", "Animator"}, {"value", Object{{"avatar", id}}}}).ok);
    JAGE_CHECK(s.run("sequence.new", args(R"({"duration_ns":100})")).ok);
    JAGE_CHECK(s.run("sequence.binding.add", args(R"({"value":{"name":"hero","kind":"scene"}})")).ok);
    const Value bind(Object{{"path", path}, {"name", "hero"}, {"director", *host.value.find("created")}, {"id", actor}});
    JAGE_CHECK(s.run("sequence.director.bind", bind).ok);
    const Value clip(Object{{"start_ns", 0}, {"end_ns", 10}, {"clip", id}, {"mirror", true}});
    const Value track(Object{{"path", path}, {"value", Object{{"id", 1}, {"type", "animation"}, {"target", "hero"}, {"clips", j::Array{clip}}}}});
    JAGE_CHECK(s.run("sequence.track.add", track).ok);
    const auto refused = s.run("sequence.validate", args("{}"));
    JAGE_CHECK(!refused.ok && refused.error.find("pairs left and right") != std::string::npos);
    JAGE_CHECK(write(R"({"slot":"Hips","bone":"Hips"},{"slot":"LeftUpperLeg","bone":"LeftUpperLeg"},{"slot":"RightUpperLeg","bone":"RightUpperLeg"})"));
    const auto passed = s.run("sequence.validate", args("{}"));
    jage::test::check(passed.ok, passed.error);
}
