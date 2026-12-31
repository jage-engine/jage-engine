#if !defined(_WIN32)
#include <unistd.h>
#endif
#include <algorithm>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/project_json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/diff.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/world.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/git.hpp"
#include "jage/test/test.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace sc = jage::scene;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace s = jage::schema;

struct Position { float x = 0, y = 0, z = 0; };
JAGE_COMPONENT(Position, 1) { JAGE_FIELD(x); JAGE_FIELD(y); JAGE_FIELD(z); }
struct Follow { s::EntityRef target{}; float distance = 1; };
JAGE_COMPONENT(Follow, 1) { JAGE_FIELD(target); JAGE_FIELD(distance); }

namespace {
jage::test::TempDir temp_dir(const char* tag) { return jage::test::TempDir(std::string("scene2-") + tag, false); }
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
bool git(const std::string& repo, std::initializer_list<std::string_view> args, std::string* out = nullptr) {
    std::vector<std::string_view> a(args);
    p::ProcessResult res;
    (void)p::set_env("LC_ALL", "C");  // git translates CONFLICT under a German locale
    const bool ok = p::run_process(p::ProgramClass::Toolchain, "git", a, res, repo) && res.exit_code == 0;
    if (out != nullptr) *out = res.stdout_text + res.stderr_text;
    return ok;
}
}  // namespace

struct NamedSetting { s::StringId id{}; int level = 1, weight = 7; s::EntityRef target{}; };
JAGE_STRUCT(NamedSetting, 1) { JAGE_FIELD(id); JAGE_FIELD(level); JAGE_FIELD(weight); JAGE_FIELD(target); }
struct NumberedSetting { int code = 0, level = 1; };
JAGE_STRUCT(NumberedSetting, 1) { JAGE_FIELD(code); JAGE_FIELD(level); }
struct SettingsList { s::Buffer<NamedSetting> entries; s::Buffer<NumberedSetting> slots; int count = 0; };
JAGE_COMPONENT(SettingsList, 1) { JAGE_FIELD(entries).keyed("id"); JAGE_FIELD(slots).keyed("code"); JAGE_FIELD(count); }

namespace {
j::Value setting(const char* id, int level, int weight = 7) {
    return j::Object{{"id", id}, {"level", level}, {"weight", weight}, {"target", ""}};
}
const j::Array& entries_of(const sc::Entity& e) { return e.components.at("SettingsList").find("entries")->as_array(); }
}

JAGE_TEST(prefab_keyed, an_instance_keeps_one_entry_and_follows_the_others) {
    sc::Document base, scene;
    base.set_prefab(true);
    auto& root = base.create("Base", {});
    root.components["SettingsList"] = obj({{"entries", j::Array{setting("a.b[/]%", 3, 42), setting("b", 4)}}});
    sc::UndoStack edits(scene);
    const auto a = edits.apply(sc::cmd_instantiate_prefab("First", "base", {})).created;
    const auto b = edits.apply(sc::cmd_instantiate_prefab("Second", "base", {})).created;
    const sc::PrefabLoader load = [&](std::string_view path) { return path == "base" ? &base : nullptr; };
    const std::string member = "SettingsList/entries[a%2Eb%5B%2F%5D%25.level]";
    const auto initial = scene.content_hash();
    JAGE_CHECK(edits.apply(sc::cmd_batch({sc::cmd_set_override(a, member, 8), sc::cmd_set_override(b, "SettingsList/entries[c]", setting("c", 9))})).ok);
    JAGE_CHECK(edits.undo().ok && scene.content_hash() == initial && edits.redo().ok);
    std::vector<sc::Issue> issues;
    sc::Document out;
    JAGE_CHECK(sc::expand_prefabs(scene, load, out, issues) && issues.empty());
    if (!issues.empty()) return;
    JAGE_CHECK(entries_of(*out.find(a))[0].find("level")->as_int() == 8 && entries_of(*out.find(a))[0].find("weight")->as_int() == 42);
    JAGE_CHECK(entries_of(*out.find(b)).size() == 3 && entries_of(*out.find(b))[2].find("level")->as_int() == 9);
    JAGE_CHECK(sc::apply(base, sc::cmd_set_property(root.id, "SettingsList", "entries[b.level]", 12)).ok);
    JAGE_CHECK(sc::apply(base, sc::cmd_set_property(root.id, "SettingsList", "entries[a%2Eb%5B%2F%5D%25]", {})).ok);
    sc::Document changed;
    JAGE_CHECK(sc::expand_prefabs(scene, load, changed, issues) && issues.empty());
    const auto& left = entries_of(*changed.find(a));
    const auto& right = entries_of(*changed.find(b));
    JAGE_CHECK(left.size() == 2 && left[0].find("level")->as_int() == 8 && left[0].find("weight")->as_int() == 7);
    JAGE_CHECK(left[1].find("level")->as_int() == 12 && right[0].find("level")->as_int() == 12 && right[1].find("level")->as_int() == 9);
    JAGE_CHECK(edits.apply(sc::cmd_clear_override(a, member)).ok && edits.undo().ok && edits.redo().ok);
    JAGE_CHECK(edits.apply(sc::cmd_set_override(b, "SettingsList/entries[b]", {})).ok && edits.undo().ok && edits.redo().ok);
    const auto dir = temp_dir("keyed");
    sc::Document disk, expanded;
    JAGE_CHECK(scene.save(dir.path(), issues) && disk.load(dir.path(), issues));
    JAGE_CHECK(sc::expand_prefabs(disk, load, expanded, issues) && issues.empty());
    JAGE_CHECK(entries_of(*expanded.find(a)).size() == 1 && entries_of(*expanded.find(a))[0].find("id")->as_string() == "b");
    JAGE_CHECK(entries_of(*expanded.find(b)).size() == 1 && entries_of(*expanded.find(b))[0].find("id")->as_string() == "c");
}

// A prefab and a chunk stand in the space of the world that holds them, whatever their own file says
JAGE_TEST(prefab, an_expanded_scene_or_world_names_the_space_of_its_document) {
    const auto stepped = [](const sc::Document& d, std::vector<sc::Issue>& issues) {
        sc::Document out;
        sc::PrefabExpansion run(d, sc::PrefabLoader{}, out, issues);
        while (!run.step()) {}
        return out;
    };
    for (const sc::DocumentKind kind : {sc::DocumentKind::Scene, sc::DocumentKind::World, sc::DocumentKind::Prefab, sc::DocumentKind::Chunk}) {
        std::vector<sc::Issue> issues;
        sc::Document unsaid, whole;
        unsaid.set_kind(kind);
        (void)unsaid.create("Quay", {});
        JAGE_CHECK(sc::expand_prefabs(unsaid, sc::PrefabLoader{}, whole, issues) && !whole.names_space() && !stepped(unsaid, issues).names_space());
        const bool hands_on = kind == sc::DocumentKind::Scene || kind == sc::DocumentKind::World;
        for (const sc::WorldSpace space : {sc::WorldSpace::Local, sc::WorldSpace::Flat, sc::WorldSpace::Geodetic}) {
            sc::Document d;
            d.set_kind(kind);
            d.set_space(space);
            (void)d.create("Quay", {});
            JAGE_CHECK(sc::expand_prefabs(d, sc::PrefabLoader{}, whole, issues) && whole.names_space() == hands_on && whole.space() == (hands_on ? space : sc::WorldSpace::Local));
            const sc::Document by_step = stepped(d, issues);
            JAGE_CHECK(by_step.names_space() == hands_on && by_step.space() == whole.space() && issues.empty());
        }
    }
}

JAGE_TEST(prefab_keyed, a_nested_instance_in_a_variant_layers_its_own_keys) {
    sc::Document inner, outer, variant, scene, expanded;
    inner.set_prefab(true);
    outer.set_prefab(true);
    variant.set_prefab(true);
    auto& leaf = inner.create("Leaf", {});
    leaf.components["SettingsList"] = obj({{"entries", j::Array{setting("base", 2)}}});
    auto& parent = outer.create("Parent", {});
    auto& nested = outer.create("Nested", parent.id);
    nested.prefab = std::make_unique<sc::PrefabInstance>();
    nested.prefab->path = "inner";
    nested.prefab->overrides.push_back({"SettingsList/entries[local.level]", 3});
    auto& root = variant.create("Variant", {});
    root.prefab = std::make_unique<sc::PrefabInstance>();
    root.prefab->path = "outer";
    root.prefab->overrides.push_back({nested.id.str() + "/SettingsList/entries[base.level]", 6});
    const auto id = sc::apply(scene, sc::cmd_instantiate_prefab("Instance", "variant", {})).created;
    const sc::PrefabLoader load = [&](std::string_view path) -> const sc::Document* {
        return path == "inner" ? &inner : path == "outer" ? &outer : path == "variant" ? &variant : nullptr;
    };
    std::vector<sc::Issue> issues;
    JAGE_CHECK(sc::expand_prefabs(scene, load, expanded, issues) && issues.empty());
    const auto& children = expanded.find(id)->children;
    JAGE_CHECK(children.size() == 1);
    if (children.empty()) return;
    const auto& a = entries_of(*expanded.find(children.front()));
    JAGE_CHECK(a.size() == 2 && a[0].find("level")->as_int() == 6 && a[1].find("level")->as_int() == 3);
}

JAGE_TEST(prefab_keyed, unpacking_a_variant_folds_a_member_into_its_whole_entry) {
    sc::Document base, variant, scene, unpacked, out;
    base.set_prefab(true);
    variant.set_prefab(true);
    base.create("Base", {}).components["SettingsList"] = obj({{"entries", j::Array{}}});
    const auto root = sc::apply(variant, sc::cmd_instantiate_prefab("Variant", "base", {})).created;
    auto whole = setting("a", 3, 42);
    whole.set("unknown", 29);
    JAGE_CHECK(sc::apply(variant, sc::cmd_set_override(root, "SettingsList/entries[a]", whole)).ok);
    const auto id = sc::apply(scene, sc::cmd_instantiate_prefab("Instance", "variant", {})).created;
    sc::UndoStack edits(scene);
    JAGE_CHECK(edits.apply(sc::cmd_set_override(id, "SettingsList/entries[a.level]", 13)).ok);
    const sc::PrefabLoader load = [&](std::string_view path) { return path == "variant" ? &variant : &base; };
    std::vector<sc::Issue> issues;
    JAGE_CHECK(sc::unpack_prefab_instance(scene, id, load, false, unpacked, issues) && issues.empty());
    JAGE_CHECK(unpacked.find(id)->prefab->overrides.size() == 1);
    JAGE_CHECK(sc::expand_prefabs(unpacked, load, out, issues) && issues.empty());
    const auto& row = entries_of(*out.find(id)).front();
    JAGE_CHECK(row.find("level")->as_int() == 13 && row.find("weight")->as_int() == 42);
    JAGE_CHECK(row.find("unknown") != nullptr && row.find("unknown")->as_int() == 29);
    JAGE_CHECK(edits.apply(sc::cmd_set_override(id, "SettingsList/entries[a]", {})).ok);
    const auto& overrides = scene.find(id)->prefab->overrides;
    JAGE_CHECK(overrides.size() == 1 && overrides[0].value.is_null());
    JAGE_CHECK(edits.undo().ok && overrides.size() == 1 && overrides[0].value.as_int() == 13 && edits.redo().ok);
}

JAGE_TEST(prefab_keyed, numeric_order_is_canonical_and_duplicates_drop_only_the_list_on_load) {
    sc::Document doc;
    const auto id = doc.create("Row", {}).id;
    const auto slot = [](int code) { return obj({{"code", code}, {"level", 4}}); };
    const auto write = [&](const j::Array& a) {
        return sc::apply(doc, sc::cmd_set_component(id, "SettingsList", obj({{"slots", a}, {"count", 11}})));
    };
    JAGE_CHECK(write({slot(10), slot(-2), slot(3)}).ok);
    const auto first = j::write(doc.entity_json(id));
    JAGE_CHECK(write({slot(3), slot(10), slot(-2)}).ok && j::write(doc.entity_json(id)) == first);
    auto& component = doc.find(id)->components.at("SettingsList");
    const auto& sorted = component.find("slots")->as_array();
    JAGE_CHECK(sorted.size() == 3 && sorted[0].find("code")->as_int() == -2 && sorted[1].find("code")->as_int() == 3);
    const auto bad = write({slot(3), slot(4), slot(3)});
    JAGE_CHECK(!bad.ok && bad.reason.contains("slots[0]") && bad.reason.contains("slots[2]") && bad.reason.contains("code = 3"));
    JAGE_CHECK(first == j::write(doc.entity_json(id)));
    sc::Document placed;
    const auto instance = sc::apply(placed, sc::cmd_instantiate_prefab("Instance", "base", {})).created;
    JAGE_CHECK(!sc::apply(placed, sc::cmd_set_override(instance, "SettingsList/slots", j::Array{slot(3), slot(3)})).ok);
    sc::UndoStack edits(doc);
    JAGE_CHECK(edits.apply(sc::cmd_set_property(id, "SettingsList", "slots[-7.level]", 8)).ok);
    JAGE_CHECK(component.find("slots")->as_array().front().find("code")->as_int() == -7);
    JAGE_CHECK(edits.undo().ok && first == j::write(doc.entity_json(id)) && edits.redo().ok);
    JAGE_CHECK(!edits.apply(sc::cmd_set_property(id, "SettingsList", "slots[03]", slot(3))).ok);
    JAGE_CHECK(!edits.apply(sc::cmd_set_property(id, "SettingsList", "slots[4]", slot(3))).ok);
    component.set("slots", j::Array{slot(3), slot(4), slot(3)});
    component.set("entries", j::Array{setting("held", 7)});
    const auto dir = temp_dir("duplicate");
    std::vector<sc::Issue> issues;
    sc::Document disk;
    JAGE_CHECK(doc.save(dir.path(), issues));
    std::string warning;
    void* user = nullptr;
    const auto sink = jage::core::diagnostic_sink(&user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* data) {
        if (d.message.find("same key") != std::string_view::npos) *static_cast<std::string*>(data) = d.message;
    }, &warning);
    const bool opened = disk.load(dir.path(), issues);
    jage::core::set_diagnostic_sink(sink, user);
    JAGE_CHECK(opened && issues.empty() && warning.contains("slots[0]") && warning.contains("slots[2]"));
    const auto& kept = disk.find(id)->components.at("SettingsList");
    JAGE_CHECK(kept.find("count")->as_int() == 11 && kept.find("slots")->as_array().empty() && kept.find("entries")->as_array().size() == 1);
}

JAGE_TEST(prefab_keyed, unknown_data_and_references_follow_the_key) {
    const auto* type = s::find_type("SettingsList");
    auto previous = setting("a.b", 1);
    previous.set("extra", 12);
    auto next = setting("a.b", 9);
    JAGE_CHECK(s::carry_unknown_field(*type, "entries[a%2Eb]", previous, next).empty());
    JAGE_CHECK(next.find("extra") != nullptr && next.find("extra")->as_int() == 12);
    auto before = obj({{"entries", j::Array{previous, setting("c", 2)}}});
    auto after = obj({{"entries", j::Array{setting("0", 3), setting("a.b", 4)}}});
    JAGE_CHECK(s::carry_unknown(*type, before, after).empty());
    const auto& a = after.find("entries")->as_array();
    JAGE_CHECK(a[0].find("extra") == nullptr && a[1].find("extra") != nullptr && a[1].find("extra")->as_int() == 12);
    auto ref = setting("a.b", 4);
    ref.set("target", "00000001");
    std::string seen;
    sc::visit_override_entity_refs(*type, "entries[a%2Eb]", ref, [&](std::string_view path, j::Value& v) { seen = path; v = "00000002"; });
    JAGE_CHECK(seen == "entries[a%2Eb.target]" && ref.find("target")->as_string() == "00000002");
    sc::visit_override_entity_refs(*type, seen, *ref.find("target"), [](std::string_view, j::Value& v) { v = "00000003"; });
    JAGE_CHECK(ref.find("target")->as_string() == "00000003");
    std::string cs, md;
    s::docs_csharp(cs);
    s::docs_components(md);
    JAGE_CHECK(cs.contains("[Jage.Keyed(\"id\")]") && md.contains("keyed by id"));
}

JAGE_TEST(prefab_keyed, an_older_and_a_newer_file_keep_their_undeclared_members_on_edit) {
    for (const int version : {1, 2}) {
        sc::Document source, loaded, saved;
        auto& root = source.create("Values", {});
        auto cell = setting("new.key", 1);
        cell.set("extra", version * 11);
        if (version > 1) cell.set("$v", version);
        root.components["SettingsList"] = obj({{"entries", j::Array{cell}}});
        const auto instance = sc::apply(source, sc::cmd_instantiate_prefab("One", "base", {})).created;
        const std::string path = "SettingsList/entries[new%2Ekey.extra]";
        JAGE_CHECK(sc::apply(source, sc::cmd_put_override(instance, path, 37)).ok);
        const auto dir = temp_dir("versions");
        std::vector<sc::Issue> issues;
        JAGE_CHECK(source.save(dir.path(), issues) && loaded.load(dir.path(), issues));
        JAGE_CHECK(!sc::take_unknown_fields(issues).empty());
        JAGE_CHECK(sc::apply(loaded, sc::cmd_set_property(root.id, "SettingsList", "entries[new%2Ekey.level]", 8)).ok);
        const auto copy = temp_dir("preserved");
        JAGE_CHECK(loaded.save(copy.path(), issues) && saved.load(copy.path(), issues));
        const auto& row = entries_of(*saved.find(root.id)).front();
        JAGE_CHECK(row.find("level")->as_int() == 8 && row.find("extra") != nullptr && row.find("extra")->as_int() == version * 11);
        const auto& overrides = saved.find(instance)->prefab->overrides;
        JAGE_CHECK(overrides.size() == 1 && overrides[0].path == path && overrides[0].value.as_int() == 37);
    }
}

JAGE_TEST(prefab_keyed, a_positional_list_and_override_keep_their_bytes) {
    for (bool prefab : {false, true}) {
        sc::Document source, loaded;
        source.set_prefab(prefab);
        const auto id = source.create("Ladder", {}).id;
        j::Array rungs{obj({{"height", 6.0}}), obj({{"height", 1.0}})};
        JAGE_CHECK(sc::apply(source, sc::cmd_set_component(id, "Ladder", obj({{"rungs", rungs}}))).ok);
        const auto instance = sc::apply(source, sc::cmd_instantiate_prefab("Placed", "prefabs/ladder", {})).created;
        JAGE_CHECK(sc::apply(source, sc::cmd_set_override(instance, "Ladder/rungs.1.height", 8.0)).ok);
        const auto dir = temp_dir("positional");
        std::vector<sc::Issue> issues;
        JAGE_CHECK(source.save(dir.path(), issues) && loaded.load(dir.path(), issues) && issues.empty());
        const auto copy = temp_dir("copy");
        JAGE_CHECK(loaded.save(copy.path(), issues));
        std::string original, saved;
        JAGE_CHECK(p::read_text(dir.child("scene.json"), original) && p::read_text(copy.child("scene.json"), saved) && original == saved);
        for (auto object : {id, instance}) {
            const auto part = "objects/" + object.str() + ".json";
            std::string was, now;
            JAGE_CHECK(p::read_text(dir.child(part), was) && p::read_text(copy.child(part), now) && was == now);
        }
        const auto& a = loaded.find(id)->components.at("Ladder").find("rungs")->as_array();
        JAGE_CHECK(a.size() == 2 && a[0].find("height")->as_double() == 6.0 && a[1].find("height")->as_double() == 1.0);
    }
}

JAGE_TEST(prefab, instances_expand_with_overrides_and_remapped_references) {
    // the prefab: a lamp whose Follow points at its own child
    sc::Document prefab;
    prefab.set_name("lamp");
    prefab.set_prefab(true);
    sc::Entity& base = prefab.create("LampBase", {});
    base.components["Position"] = obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"z", j::Value(0.0)}});
    sc::Entity& head = prefab.create("Head", base.id);
    head.components["Position"] = obj({{"x", j::Value(0.0)}, {"y", j::Value(2.0)}, {"z", j::Value(0.0)}});
    base.components["Follow"] = obj({{"target", j::Value(head.id.str())}, {"distance", j::Value(1.0)}});
    // the scene: two instances, one with overrides
    sc::Document scene;
    sc::UndoStack undo(scene);
    const sc::LocalId a = undo.apply(sc::cmd_instantiate_prefab("LampA", "prefabs/lamp", {})).created;
    const sc::LocalId b = undo.apply(sc::cmd_instantiate_prefab("LampB", "prefabs/lamp", {})).created;
    sc::Command taken = sc::cmd_instantiate_prefab("Again", "prefabs/lamp", {});
    taken.target = a;
    JAGE_CHECK(!undo.apply(taken).ok && scene.entity_count() == 2 && scene.find(a)->name == "LampA");  // an id in use is refused, as a create refuses it
    JAGE_CHECK(undo.apply(sc::cmd_set_component(b, "Position", obj({{"x", j::Value(5.0)}}))).ok);  // the instance's own transform
    JAGE_CHECK(undo.apply(sc::cmd_set_override(b, head.id.str() + "/Position/y", j::Value(3.5))).ok);
    JAGE_CHECK(undo.apply(sc::cmd_set_override(b, "Follow/distance", j::Value(9.0))).ok);
    JAGE_CHECK(!undo.apply(sc::cmd_set_override(a, "nope", j::Value(1))).ok == false);  // any path is stored; resolution is checked on expansion
    const sc::PrefabLoader loader = [&](std::string_view path) -> const sc::Document* { return path == "prefabs/lamp" ? &prefab : nullptr; };
    sc::Document out;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(sc::expand_prefabs(scene, loader, out, issues));
    JAGE_CHECK(out.entity_count() == 4);
    const sc::Entity* ea = out.find(a);
    const sc::Entity* eb = out.find(b);
    JAGE_CHECK(ea != nullptr && eb != nullptr && ea->children.size() == 1 && eb->children.size() == 1 && ea->prefab == nullptr);
    // the base components merged under the instance; references point at the instance's own child
    JAGE_CHECK(ea->components.contains("Follow") && ea->components.at("Follow").find("target")->as_string() == ea->children[0].str());
    JAGE_CHECK(eb->components.at("Follow").find("target")->as_string() == eb->children[0].str() && eb->components.at("Follow").find("distance")->as_double() == 9.0);
    JAGE_CHECK(eb->components.at("Position").find("x")->as_double() == 5.0);  // the instance transform wins
    JAGE_CHECK(out.find(eb->children[0])->components.at("Position").find("y")->as_double() == 3.5 && out.find(ea->children[0])->components.at("Position").find("y")->as_double() == 2.0);
    JAGE_CHECK(ea->stable == scene.find(a)->stable);  // the instance keeps its stable id
    bool unresolved = false;
    for (const sc::Issue& i : issues) if (i.field == "nope") unresolved = true;
    JAGE_CHECK(unresolved);
    // a missing prefab leaves a placeholder and an issue
    const sc::LocalId c = undo.apply(sc::cmd_instantiate_prefab("Ghost", "prefabs/none", {})).created;
    issues.clear();
    JAGE_CHECK(!sc::expand_prefabs(scene, loader, out, issues) && out.find(c) != nullptr && !issues.empty());
    // no loader at all: every prefab is missing, an issue per instance instead of std::bad_function_call
    issues.clear();
    sc::Document none;
    JAGE_CHECK(!sc::expand_prefabs(scene, sc::PrefabLoader{}, none, issues) && none.find(a) != nullptr && none.find(c) != nullptr);
    std::size_t missing = 0;
    for (const sc::Issue& i : issues) if (i.message == "prefab not found, placeholder kept") ++missing;
    JAGE_CHECK(missing == 3);
}

// Every component of the reference: past the version it had when stored edits began to name theirs, it is in the list in prefab.cpp.
JAGE_TEST(prefab, a_component_that_rises_names_the_version_of_what_named_none) {
    const std::map<std::string, std::uint32_t> then{
        {"AnimatorLayerState", 2}, {"AnimatorState", 3}, {"Camera", 2}, {"CapsuleMotion", 2}, {"Collider", 2}, {"CrowdMember", 2}, {"Light", 2}, {"MeshRenderer", 3},
        {"NavAgent", 2}, {"NavModifier", 2}, {"NavPath", 2}, {"NetConnection", 3}, {"NetDisconnectRequest", 3}, {"NetProtocolVersion", 2}, {"NetSendSettings", 3}, {"Particle", 2},
        {"ParticleEmitter", 2}, {"SceneOrigin", 2}, {"TransformConstraint", 2}, {"TweenClock", 2}, {"TweenSettings", 2}, {"WorldOrigin", 2}, {"ZoneLinger", 2}};
    std::string page, name;
    JAGE_CHECK(p::read_text(JAGE_COMPONENTS_PAGE, page));
    std::size_t read = 0;
    for (std::size_t at = 0; at < page.size();) {
        const std::size_t end = std::min(page.find('\n', at), page.size());
        const std::string line = page.substr(at, end - at);
        at = end + 1;
        if (line.starts_with("#")) name = line.substr(line.find(' ') + 1);
        if (!line.starts_with("Version ") || name.empty()) continue;
        jage::schema::Type t;
        t.name = name;
        t.version = static_cast<std::uint32_t>(std::stoul(line.substr(8)));
        const auto was = then.find(name);
        const std::uint32_t wanted = was != then.end() ? was->second : 1;
        if (sc::unnamed_version(t) != wanted) std::printf("    %s is at version %u and was at %u: add {\"%s\", %u} to kRisen in engine/scene/src/prefab.cpp\n", name.c_str(), t.version, wanted, name.c_str(), wanted);
        JAGE_CHECK(sc::unnamed_version(t) == wanted);
        ++read;
        name.clear();
    }
    JAGE_CHECK(read > 300);
    jage::schema::Type games;
    games.name = "AGamesOwn";
    games.version = 5;
    JAGE_CHECK(sc::unnamed_version(games) == 5);
}

// Bug: a prefab's part took the id of a deleted object, so a field that still named that object pointed at the part.
JAGE_TEST(prefab, an_expansion_gives_no_part_the_id_a_deleted_object_had) {
    sc::Document prefab;
    prefab.set_prefab(true);
    const sc::LocalId root = prefab.create("Marker", {}).id;
    prefab.create("Lamp", root);
    sc::Document scene;
    scene.create("Pointer", {}).prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{"prefabs/marker", {}});
    const sc::LocalId rock = scene.create("Rock", {}).id;
    JAGE_CHECK(scene.destroy(rock));
    const sc::PrefabLoader loader = [&](std::string_view) { return &prefab; };
    sc::Document whole, stepped;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(sc::expand_prefabs(scene, loader, whole, issues) && whole.find_name("Lamp") != nullptr && whole.find(rock) == nullptr);
    sc::PrefabExpansion steps(scene, loader, stepped, issues);
    while (!steps.step()) {}
    JAGE_CHECK(stepped.find_name("Lamp") != nullptr && stepped.find(rock) == nullptr && issues.empty());
}

// Bug: with an object once deleted in a prefab, a migration did not find what an override names in a prefab nested in it, and the project's update was refused.
JAGE_TEST(prefab, the_sources_of_a_prefab_hold_every_object_an_override_names) {
    const jage::test::TempDir root_dir = temp_dir("prefab-sources");
    std::string error;
    JAGE_CHECK(sc::Project::create(root_dir.path(), "demo", error));
    const j::Value position = obj({{"x", j::Value(0.0)}, {"y", j::Value(4.0)}, {"z", j::Value(0.0)}});
    const auto save = [&](const sc::Document& d, const char* at) { std::vector<sc::Issue> issues; return d.save(p::join(root_dir.path(), at), issues) && issues.empty(); };
    sc::Document boat, pair;
    boat.set_prefab(true);
    const sc::LocalId hull = boat.create("Boat", {}).id;
    boat.create("Mast", hull).components["Position"] = position;
    pair.set_prefab(true);
    const sc::LocalId top = pair.create("Pair", {}).id;
    pair.create("Nested", top).prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{"prefabs/boat", {}});
    JAGE_CHECK(pair.destroy(pair.create("Gone", top).id) && save(boat, "prefabs/boat") && save(pair, "prefabs/pair"));
    sc::Project project;
    JAGE_CHECK(project.open(root_dir.path(), error));
    sc::PrefabCache cache;
    sc::PrefabSources sources(project);
    int named = 0;
    for (std::uint32_t id = 1; id <= 12; ++id) {
        sc::Document scene, expanded;
        scene.create("Two", {}).prefab = std::make_unique<sc::PrefabInstance>(sc::PrefabInstance{"prefabs/pair", {sc::Override{sc::LocalId{id}.str() + "/Position/y", j::Value(7.0)}}});
        std::vector<sc::Issue> issues;
        const bool resolves = sc::expand_prefabs(scene, sc::project_prefab_loader(project, cache), expanded, issues) && issues.empty();
        JAGE_CHECK(sources.visit("prefabs/pair", sc::LocalId{id}, [](const sc::PrefabSource&) { return true; }) == resolves);
        if (resolves) ++named;
    }
    JAGE_CHECK(named == 3);
}

JAGE_TEST(prefab, a_variant_expands_its_base_and_an_instance_keeps_its_own_children) {
    sc::Document base;
    base.set_prefab(true);
    sc::Entity& br = base.create("Boat", {});
    br.components["Position"] = obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"z", j::Value(0.0)}});
    sc::Entity& mast = base.create("Mast", br.id);
    mast.components["Position"] = obj({{"x", j::Value(0.0)}, {"y", j::Value(4.0)}, {"z", j::Value(0.0)}});
    // the variant: its root is an instance of the base with an override, plus a flag of its own
    sc::Document variant;
    variant.set_prefab(true);
    sc::Entity& vr = variant.create("RedBoat", {});
    vr.prefab = std::make_unique<sc::PrefabInstance>();
    vr.prefab->path = "prefabs/boat";
    vr.prefab->overrides.push_back(sc::Override{mast.id.str() + "/Position/y", j::Value(6.0)});
    sc::Entity& flag = variant.create("Flag", vr.id);
    flag.components["Position"] = obj({{"x", j::Value(1.0)}, {"y", j::Value(0.0)}, {"z", j::Value(0.0)}});
    // the scene: an instance of the variant with an object added under it
    sc::Document scene;
    sc::Entity& inst = scene.create("Ship", {});
    inst.prefab = std::make_unique<sc::PrefabInstance>();
    inst.prefab->path = "prefabs/redboat";
    sc::Entity& lantern = scene.create("Lantern", inst.id);
    lantern.components["Position"] = obj({{"x", j::Value(0.0)}, {"y", j::Value(1.0)}, {"z", j::Value(0.0)}});
    const sc::PrefabLoader loader = [&](std::string_view path) -> const sc::Document* { return path == "prefabs/boat" ? &base : path == "prefabs/redboat" ? &variant : nullptr; };
    sc::Document out;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(sc::expand_prefabs(scene, loader, out, issues) && issues.empty());
    JAGE_CHECK(out.entity_count() == 4);  // Ship (the base root merged), Mast, Flag, Lantern
    const sc::Entity* ship = out.find(inst.id);
    JAGE_CHECK(ship != nullptr && ship->components.contains("Position") && ship->children.size() == 3);
    const sc::Entity* m = out.find_name("Mast");
    JAGE_CHECK(m != nullptr && m->parent == inst.id && m->components.at("Position").find("y")->as_double() == 6.0);
    JAGE_CHECK(out.find_name("Flag") != nullptr && out.find_name("Flag")->parent == inst.id);
    JAGE_CHECK(out.find(lantern.id) != nullptr && out.find(lantern.id)->parent == inst.id && ship->children.back() == lantern.id);
    // in parts: a missing prefab, a sibling and a child of a child as well, the same entities in the same order
    sc::Entity& lost = scene.create("Lost", {});
    lost.prefab = std::make_unique<sc::PrefabInstance>();
    lost.prefab->path = "prefabs/none";
    (void)scene.create("Never", lost.id);
    (void)scene.create("Wick", lantern.id);
    (void)scene.create("Buoy", {});
    sc::Document whole, parts;
    std::vector<sc::Issue> of_whole, of_parts;
    const bool ok = sc::expand_prefabs(scene, loader, whole, of_whole);
    sc::PrefabExpansion expansion(scene, loader, parts, of_parts);
    std::size_t steps = 1;
    while (!expansion.step()) ++steps;
    JAGE_CHECK(!ok && !expansion.ok() && steps == 5 && expansion.done() == steps && of_whole.size() == 1 && of_parts.size() == 1 && of_parts[0].text() == of_whole[0].text());
    JAGE_CHECK(parts.content_hash() == whole.content_hash() && parts.all() == whole.all() && parts.roots() == whole.roots());
    for (const sc::LocalId id : whole.all()) JAGE_CHECK(parts.find(id) != nullptr && parts.find(id)->name == whole.find(id)->name && parts.find(id)->children == whole.find(id)->children);
}

JAGE_TEST(world, multi_scene_ledger_move_and_cross_scene_errors) {
    sc::EditWorld w;
    auto d1 = std::make_unique<sc::Document>(), d2 = std::make_unique<sc::Document>();
    d1->set_name("one"); d2->set_name("two");
    const std::size_t s1 = w.open(std::move(d1)), s2 = w.open(std::move(d2));
    w.set_active(s1);
    const sc::LocalId hero = w.apply(sc::cmd_create("Hero", {})).created;
    const sc::LocalId cam = w.apply(sc::cmd_create("Camera", {})).created;
    JAGE_CHECK(w.apply(sc::cmd_set_component(cam, "Follow", obj({{"target", j::Value(hero.str())}, {"distance", j::Value(4.0)}}))).ok);
    const std::uint64_t stable = w.scene(s1).find(hero)->stable;
    JAGE_CHECK(w.owner_of(stable) == s1 && w.cross_references().empty());
    const sc::Result r = w.move_entity(stable, s2);
    JAGE_CHECK(r.ok && w.owner_of(stable) == s2 && w.scene(s1).find(hero) == nullptr && w.scene(s2).entity_count() == 1);
    // the camera's reference now crosses scenes: an error with resolved names, never nulled
    const std::vector<sc::CrossReference> xr = w.cross_references();
    JAGE_CHECK(xr.size() == 1 && xr[0].scene == "one" && xr[0].entity == "Camera" && xr[0].component == "Follow" && xr[0].field == "target" && xr[0].target_scene == "two");
    JAGE_CHECK(w.scene(s1).find(cam)->components.at("Follow").find("target")->as_string() == hero.str());
    JAGE_CHECK(!w.move_entity(stable, s2).ok && !w.move_entity(12345, s1).ok);
    // save each scene to its own directory
    const jage::test::TempDir a_dir = temp_dir("w1"), b_dir = temp_dir("w2");
    const std::string& a = a_dir.path();
    const std::string& b = b_dir.path();
    std::vector<sc::Issue> issues;
    JAGE_CHECK(w.scene(s1).save(a, issues) && w.scene(s2).save(b, issues) && p::exists(p::join(b, "objects")) && !p::exists(p::join(a, "objects/" + hero.str() + ".json")));
    (void)p::remove_directory(a); (void)p::remove_directory(b);
}

JAGE_TEST(diff, a_scene_ref_starting_with_a_dash_is_refused_before_git) {
    const jage::test::GitIsolation isolated;
    const jage::test::TempDir dir = temp_dir("invalid-scene-ref");
    sc::Document doc;
    for (const char* ref : {"-x", "--name-only"}) {
        std::string error;
        JAGE_CHECK(!sc::load_from_git(dir.path(), ref, "scenes/level", doc, error));
        JAGE_CHECK(error.starts_with("invalid scene ref") && error.find(ref) != std::string::npos);
    }
}

JAGE_TEST(diff, semantic_changes_with_names_and_real_git_merges) {
    const jage::test::GitIsolation isolated;
    const jage::test::TempDir repo_dir = temp_dir("git");
    const std::string& repo = repo_dir.path();
    JAGE_CHECK(p::create_directories(repo));
    JAGE_CHECK(git(repo, {"init", "-q", "-b", "main"}) && git(repo, {"config", "user.email", "test@jage"}) && git(repo, {"config", "user.name", "jage test"}));
    sc::Document d;
    d.set_name("level");
    sc::Entity& tree = d.create("Tree", {});
    tree.components["Position"] = obj({{"x", j::Value(1.0)}, {"y", j::Value(0.0)}, {"z", j::Value(0.0)}});
    sc::Entity& rock = d.create("Rock", {});
    rock.components["Position"] = obj({{"x", j::Value(2.0)}, {"y", j::Value(0.0)}, {"z", j::Value(0.0)}});
    std::vector<sc::Issue> issues;
    JAGE_CHECK(d.save(p::join(repo, "scenes/level"), issues));
    JAGE_CHECK(git(repo, {"add", "."}) && git(repo, {"commit", "-q", "-m", "base"}));
    // branch a moves the tree, branch b moves the rock: different object files merge without conflict
    JAGE_CHECK(git(repo, {"checkout", "-q", "-b", "a"}));
    JAGE_CHECK(sc::apply(d, sc::cmd_set_property(tree.id, "Position", "x", j::Value(10.0))).ok && d.save(p::join(repo, "scenes/level"), issues));
    JAGE_CHECK(git(repo, {"commit", "-q", "-am", "move tree"}));
    JAGE_CHECK(git(repo, {"checkout", "-q", "main"}) && git(repo, {"checkout", "-q", "-b", "b"}));
    sc::Document db;
    JAGE_CHECK(db.load(p::join(repo, "scenes/level"), issues));
    JAGE_CHECK(sc::apply(db, sc::cmd_set_property(rock.id, "Position", "x", j::Value(20.0))).ok && db.save(p::join(repo, "scenes/level"), issues));
    JAGE_CHECK(git(repo, {"commit", "-q", "-am", "move rock"}));
    std::string out;
    JAGE_CHECK(git(repo, {"merge", "-q", "a", "-m", "merge a"}, &out));
    sc::Document merged;
    JAGE_CHECK(merged.load(p::join(repo, "scenes/level"), issues) && merged.find(tree.id)->components.at("Position").find("x")->as_double() == 10.0 && merged.find(rock.id)->components.at("Position").find("x")->as_double() == 20.0);
    // the semantic diff between main and the merge names the entities and properties
    sc::Document base, head;
    std::string error;
    JAGE_CHECK(sc::load_from_git(repo, "main", "scenes/level", base, error) && sc::load_from_git(repo, "b", "scenes/level", head, error));
    const std::vector<sc::Change> changes = sc::diff(base, head);
    JAGE_CHECK(changes.size() == 2);
    const std::string text = sc::format_diff(changes);
    JAGE_CHECK(text.find("Tree Position.x: 1") != std::string::npos && text.find("Rock Position.x: 2") != std::string::npos && text.find("-> 20") != std::string::npos);
    // branch c edits the same field as a: a visible conflict
    JAGE_CHECK(git(repo, {"checkout", "-q", "main"}) && git(repo, {"checkout", "-q", "-b", "c"}));
    sc::Document dc;
    JAGE_CHECK(dc.load(p::join(repo, "scenes/level"), issues));
    JAGE_CHECK(sc::apply(dc, sc::cmd_set_property(tree.id, "Position", "x", j::Value(-7.0))).ok && dc.save(p::join(repo, "scenes/level"), issues));
    JAGE_CHECK(git(repo, {"commit", "-q", "-am", "move tree elsewhere"}));
    JAGE_CHECK(!git(repo, {"merge", "a", "-m", "merge a"}, &out) && out.find("CONFLICT") != std::string::npos);
    JAGE_CHECK(git(repo, {"merge", "--abort"}));
    // other change kinds
    sc::Document before, after;
    sc::Entity& e1 = before.create("Thing", {});
    e1.components["Position"] = obj({{"x", j::Value(0.0)}, {"y", j::Value(0.0)}, {"z", j::Value(0.0)}});
    sc::Entity& e2 = after.create("Renamed", {}, e1.id, e1.stable);
    e2.components["Follow"] = obj({{"target", j::Value("")}, {"distance", j::Value(1.0)}});
    (void)after.create("New", {});
    before.singletons()["Env"] = obj({{"sun", j::Value(1.0)}});
    after.singletons()["Env"] = obj({{"sun", j::Value(2.0)}});
    const std::vector<sc::Change> kinds = sc::diff(before, after);
    int renamed = 0, added = 0, cadd = 0, crem = 0, single = 0;
    for (const sc::Change& c : kinds) { if (c.kind == sc::Change::Renamed) ++renamed; if (c.kind == sc::Change::EntityAdded) ++added; if (c.kind == sc::Change::ComponentAdded) ++cadd; if (c.kind == sc::Change::ComponentRemoved) ++crem; if (c.kind == sc::Change::SingletonChanged) ++single; }
    JAGE_CHECK(renamed == 1 && added == 1 && cadd == 1 && crem == 1 && single == 1);
    (void)p::remove_directory(repo);
}

// A project.json from elsewhere whose document path climbs out of the project does not open, and names the entry.
JAGE_TEST(project, a_document_path_that_climbs_out_of_the_project_does_not_open) {
    const jage::test::TempDir root_dir = temp_dir("leaving-doc");
    const std::string root = p::join(root_dir.path(), "game");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "demo", error));
    std::string text;
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), text));
    const std::size_t at = text.find("\"scenes/main\"");
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    text.replace(at, 13, "\"../outside\"");
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), text));
    sc::Project project;
    JAGE_CHECK(!project.open(root, error) && error.find("main") != std::string::npos && error.find("climbs out") != std::string::npos);
}

namespace {
sc::Project made_project(const std::string& root) {
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "demo", error));
    sc::Project project;
    JAGE_CHECK(project.open(root, error));
    return project;
}
}  // namespace

// Scene names fold to a folder inside the project, and a fixed child is checked below the project at the moment it is asked for.
JAGE_TEST(project, scene_names_fold_inside_the_project_and_a_fixed_child_through_a_link_out_is_refused) {
    const jage::test::TempDir root_dir = temp_dir("scene-paths");
    const std::string root = p::join(root_dir.path(), "game");
    sc::Project project = made_project(root);
    std::string rel, full, error;
    JAGE_CHECK(project.scene_relative("main", rel, error) && rel == "scenes/main");
    JAGE_CHECK(project.scene_relative("loose", rel, error) && rel == "scenes/loose");
    JAGE_CHECK(!project.scene_relative("../../x", rel, error) && error.find("climbs out") != std::string::npos);
    JAGE_CHECK(project.scene_path("main", "hlod", full, error) && full == p::join(project.resolved_root()->resolved(), "scenes/main/hlod"));
    const std::string outside = p::join(root_dir.path(), "outside");
    JAGE_CHECK(p::create_directories(outside) && p::create_directory_link(outside, p::join(root, "scenes/main/hlod")));
    JAGE_CHECK(!project.scene_path("main", "hlod", full, error) && full.empty() && error.find("outside its root") != std::string::npos);
    JAGE_CHECK(!project.add_document("../../x", "scene", false, false, &error) && error.find("climbs out") != std::string::npos && project.document("../../x") == nullptr);
    // a name open would refuse is refused here too, so every project add_document leaves opens again
    for (const std::string_view bad : {"a/../b", "../assets/x", "./a", "a//b", "a/"}) JAGE_CHECK(!project.add_document(bad, "scene", false, false, &error) && project.document(bad) == nullptr);
    JAGE_CHECK(!project.add_document("w/x", "world", false, false, &error) && error.find("no folder name") != std::string::npos);
    JAGE_CHECK(project.add_document("levels/one", "scene") && project.add_document("crate", "prefab") && project.add_document("w", "world") && project.save(error));
    sc::Project again;
    JAGE_CHECK(again.open(root, error) && again.document("levels/one") != nullptr && again.document("levels/one")->path == "scenes/levels/one");
}

// An object file linked out is skipped on load and replaced on save, its target unchanged; a path in objects is skipped.
JAGE_TEST(project, a_bounded_load_skips_an_object_link_out_and_a_bounded_save_replaces_it) {
    const jage::test::TempDir root_dir = temp_dir("object-link");
    const std::string root = p::join(root_dir.path(), "game");
    sc::Project project = made_project(root);
    sc::Document d;
    d.set_name("main");
    sc::Entity& hero = d.create("Hero", {});
    std::vector<sc::Issue> issues;
    std::string error;
    JAGE_CHECK(project.save_document("main", d, issues, error));
    const std::string hero_file = hero.id.str() + ".json";
    const std::string objects = p::join(root, "scenes/main/objects");
    // a folder link (a junction on Windows, no privilege needed) in the object's place is skipped the same way
    {
        const std::string away = p::join(root_dir.path(), "away");
        JAGE_CHECK(p::create_directories(away) && p::remove_file(p::join(objects, hero_file)) && p::create_directory_link(away, p::join(objects, hero_file)));
        sc::Document linked;
        issues.clear();
        JAGE_CHECK(project.load_document("main", linked, issues, error) && linked.entity_count() == 0);
        bool skipped = false;
        for (const sc::Issue& i : issues) skipped = skipped || (i.message.find("object skipped") != std::string::npos && i.message.find("outside its root") != std::string::npos);
        JAGE_CHECK(skipped);
        JAGE_CHECK(p::remove_file(p::join(objects, hero_file)) || p::remove_directory(p::join(objects, hero_file)));
        JAGE_CHECK(project.save_document("main", d, issues, error) && p::exists(p::join(objects, hero_file)) && !p::is_link(p::join(objects, hero_file)));
    }
    // A file link needs a privilege on Windows, so the file link case runs on POSIX only; the hero's file stays for the path case.
#if !defined(_WIN32)
    const std::string outside = p::join(root_dir.path(), "outside.json");
    std::string text;
    JAGE_CHECK(p::read_text(p::join(objects, hero_file), text) && p::write_text(outside, text));
    JAGE_CHECK(p::remove_file(p::join(objects, hero_file)));
    JAGE_CHECK(::symlink(outside.c_str(), p::join(objects, hero_file).c_str()) == 0);
    sc::Document back;
    JAGE_CHECK(project.load_document("main", back, issues, error) && back.entity_count() == 0);
    bool skipped = false;
    for (const sc::Issue& i : issues) skipped = skipped || (i.message.find("object skipped") != std::string::npos && i.message.find("outside its root") != std::string::npos);
    JAGE_CHECK(skipped);
    JAGE_CHECK(project.save_document("main", d, issues, error) && !p::is_link(p::join(objects, hero_file)));
    std::string after;
    JAGE_CHECK(p::read_text(outside, after) && after == text);
#endif
    // scene.json naming a path among its objects
    std::string scene_text;
    JAGE_CHECK(p::read_text(p::join(root, "scenes/main/scene.json"), scene_text));
    const std::size_t at = scene_text.find("\"" + hero.id.str() + "\"");
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    scene_text.replace(at, hero.id.str().size() + 2, "\"../../../outside\"");
    JAGE_CHECK(p::write_text(p::join(root, "scenes/main/scene.json"), scene_text));
    sc::Document named;
    issues.clear();
    JAGE_CHECK(project.load_document("main", named, issues, error));
    bool path_skipped = false;
    for (const sc::Issue& i : issues) path_skipped = path_skipped || i.message.find("an object name that is a path") != std::string::npos;
    JAGE_CHECK(path_skipped && named.entity_count() == 1);
}

// cache/ is its own root: RootMissing until it is made through the project root; a cache link out is named.
JAGE_TEST(project, the_cache_root_missing_at_open_answers_root_missing_until_it_is_made_and_a_cache_link_out_is_named) {
    const jage::test::TempDir root_dir = temp_dir("cache-root");
    const std::string root = p::join(root_dir.path(), "game");
    (void)made_project(root);
    JAGE_CHECK(p::remove_directory(p::join(root, "cache")));
    sc::Project project;
    std::string error, full, target;
    JAGE_CHECK(project.open(root, error) && !project.cache_outside(target));
    p::PathRefusal why = p::PathRefusal::None;
    JAGE_CHECK(!project.cache_root()->inside("journal.log", full, error, p::FolderItself::Refused, &why) && why == p::PathRefusal::RootMissing);
    JAGE_CHECK(project.resolved_root()->inside("cache", full, error) && p::create_directories(full));
    JAGE_CHECK(project.cache_root()->inside("journal.log", full, error) && full == p::join(project.resolved_root()->resolved(), "cache/journal.log"));
    // a cache folder on another disk, as manual 28 allows
    const std::string away = p::join(root_dir.path(), "cache-away");
    JAGE_CHECK(p::create_directories(away) && p::remove_directory(p::join(root, "cache")) && p::create_directory_link(away, p::join(root, "cache")));
    sc::Project linked;
    JAGE_CHECK(linked.open(root, error) && linked.cache_outside(target) && target == p::resolved_path(away));
    JAGE_CHECK(linked.cache_root()->inside("journal.log", full, error) && full == p::join(p::resolved_path(away), "journal.log"));
    // another drive at the link's target, then at the project's own path: no place in the cache is given out
    JAGE_CHECK(linked.drives().places.size() == 2 && linked.cache_file("journal.log", full, error));
    for (const std::string& place : {target, std::string(linked.folder())}) {
        p::detail::set_volume(place, "another");
        JAGE_CHECK(!linked.cache_file("journal.log", full, error) && error.find(place + " lies on another drive") != std::string::npos);
        p::detail::set_volume({}, {});
        JAGE_CHECK(linked.cache_file("journal.log", full, error));
    }
}

// A project opened through a link to its folder reads and writes below the folder's resolved spelling.
JAGE_TEST(project, a_project_opened_through_a_link_loads_and_saves_below_its_resolved_folder) {
    const jage::test::TempDir root_dir = temp_dir("root-link");
    const std::string root = p::join(root_dir.path(), "game");
    (void)made_project(root);
    const std::string link = p::join(root_dir.path(), "game-link");
    JAGE_CHECK(p::create_directory_link(root, link));
    sc::Project project;
    std::string error;
    JAGE_CHECK(project.open(link, error) && project.folder() == p::normalize(link) && project.resolved_root()->resolved() == p::resolved_path(root));
    sc::Document d;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(project.load_document("main", d, issues, error) && d.directory() == p::join(p::resolved_path(root), "scenes/main"));
    (void)d.create("Hero", {});
    JAGE_CHECK(d.save());
    sc::Document again;
    JAGE_CHECK(project.load_document("main", again, issues, error) && again.entity_count() == 1);
}

JAGE_TEST(project, a_saved_project_keeps_the_dependencies_the_cli_wrote) {
    const jage::test::TempDir root_dir = temp_dir("project-dependencies");
    const std::string root = p::join(root_dir.path(), "game");
    std::string error, text;
    JAGE_CHECK(sc::Project::create(root, "Game", error));
    sc::Project opened;
    JAGE_CHECK(opened.open(root, error));
    j::Value doc;
    j::ParseError parse_error;
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), text) && j::parse(text, doc, parse_error));
    j::Value rows;
    JAGE_CHECK(j::parse(R"([{"name":"kit","path":"../kit","prefix":"kitbase"}])", rows, parse_error));
    jage::core::set_project_dependencies(doc, rows);
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), j::write(doc) + "\n"));
    opened.settings() = j::Value(j::Object{{"default_licence", j::Value("MIT")}});
    JAGE_CHECK(opened.save(error));
    j::Value saved;
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), text) && j::parse(text, saved, parse_error));
    const j::Value* kept = saved.find("dependencies");
    JAGE_CHECK(kept != nullptr && j::write(*kept) == j::write(rows));
    const auto& members = saved.as_object();
    const auto at = [&](std::string_view key) { return std::ranges::find(members, std::string(key), &j::Object::value_type::first) - members.begin(); };
    JAGE_CHECK(at("dependencies") + 1 == at("settings"));
    sc::Project reopened;
    JAGE_CHECK(reopened.open(root, error) && reopened.unknown_keys().empty());
}

// A release build writes the public half of the project's key while the editor holds the project: the editor's save keeps it, a second key
// does not replace it, and a project made from this one starts without it.
JAGE_TEST(project, a_project_keeps_its_first_release_key_and_a_copy_with_a_new_id_has_none) {
    const jage::test::TempDir root_dir = temp_dir("project-release-key");
    const std::string root = p::join(root_dir.path(), "game"), first(64, 'a'), later(64, 'b');
    std::string error, text;
    JAGE_CHECK(sc::Project::create(root, "Game", error));
    sc::Project editor, build;
    JAGE_CHECK(editor.open(root, error) && build.open(root, error) && build.release_key().empty());
    JAGE_CHECK(build.give_id(error) && build.give_release_key(first, error) && build.release_key() == first);
    editor.settings() = j::Value(j::Object{{"default_licence", j::Value("MIT")}});
    JAGE_CHECK(editor.save(error) && editor.give_release_key(later, error) && editor.release_key() == first);
    sc::Project reopened;
    JAGE_CHECK(reopened.open(root, error) && reopened.release_key() == first && reopened.unknown_keys().empty() && !reopened.settings().as_object().empty());
    JAGE_CHECK(reopened.give_id(error, true) && reopened.release_key().empty() && p::read_text(p::join(root, "project.json"), text) && text.find("release_key") == std::string::npos);
}

// The prefab cache keeps a refusal with its class and reason, and a miss with its reason; the file outside is never read.
JAGE_TEST(prefab, the_prefab_cache_keeps_a_refusal_with_its_class_and_a_miss_with_its_reason) {
    const jage::test::TempDir root_dir = temp_dir("prefab-cache");
    const std::string root = p::join(root_dir.path(), "game");
    sc::Project project = made_project(root);
    sc::PrefabCache cache;
    JAGE_CHECK(cache.get(project, "../outside/crate") == nullptr && cache.refusal("../outside/crate") == p::PathRefusal::Climbs && cache.issue("../outside/crate").find("climbs out") != std::string::npos);
    JAGE_CHECK(cache.get(project, "prefabs/none") == nullptr && cache.refusal("prefabs/none") == p::PathRefusal::None && !cache.issue("prefabs/none").empty());
    sc::Document prefab;
    prefab.set_prefab(true);
    (void)prefab.create("Crate", {});
    std::vector<sc::Issue> issues;
    std::string error;
    JAGE_CHECK(project.add_document("crate", "prefab") && project.save_document("crate", prefab, issues, error));
    const sc::Document* got = cache.get(project, "prefabs/crate");
    JAGE_CHECK(got != nullptr && got->entity_count() == 1 && cache.get(project, "prefabs/crate") == got);
    // a scene that names the refused path expands to its placeholder with the reason
    sc::Document scene;
    sc::Entity& e = scene.create("Box", {});
    e.prefab = std::make_unique<sc::PrefabInstance>();
    e.prefab->path = "../outside/crate";
    sc::Document out;
    issues.clear();
    JAGE_CHECK(!sc::expand_prefabs(scene, sc::project_prefab_loader(project, cache), out, issues, cache) && issues.size() == 1 && issues[0].message.find("prefab refused, placeholder kept: path") == 0);
}

// A document name that does not fold to itself and an absolute document path do not open; an absolute prefab path climbs.
JAGE_TEST(project, a_document_name_that_does_not_fold_to_itself_and_an_absolute_path_do_not_open) {
    const jage::test::TempDir root_dir = temp_dir("leaving-name");
    const std::string root = p::join(root_dir.path(), "game");
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "demo", error));
    std::string text, original;
    JAGE_CHECK(p::read_text(p::join(root, "project.json"), original));
    text = original;
    const std::size_t at = text.find("\"name\": \"main\"");
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    text.replace(at, 14, "\"name\": \"../../x\"");
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), text));
    sc::Project project;
    JAGE_CHECK(!project.open(root, error) && error.find("../../x") != std::string::npos && error.find("climbs out") != std::string::npos);
    text = original;
    const std::size_t path_at = text.find("\"scenes/main\"");
    text.replace(path_at, 13, "\"" + root_dir.path() + "/elsewhere\"");
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), text));
    JAGE_CHECK(!project.open(root, error) && error.find("is absolute") != std::string::npos);
    text = original;
    text.replace(text.find("\"name\": \"main\""), 14, "\"name\": \"a/b\"");
    text.replace(text.find("\"kind\": \"scene\""), 15, "\"kind\": \"world\"");
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), text) && !project.open(root, error) && error.find("a/b") != std::string::npos && error.find("no folder name") != std::string::npos);
    JAGE_CHECK(p::write_text(p::join(root, "project.json"), original) && project.open(root, error));
    sc::PrefabCache cache;
    JAGE_CHECK(cache.get(project, root_dir.path() + "/crate") == nullptr && cache.refusal(root_dir.path() + "/crate") == p::PathRefusal::Climbs);
}

// directory_digest leaves out a link its listing marks, so a link to a file outside never changes a chunk's digest.
JAGE_TEST(project, a_folder_digest_leaves_a_link_out_unread) {
    const jage::test::TempDir root_dir = temp_dir("digest-link");
    const std::string folder = p::join(root_dir.path(), "chunk");
    JAGE_CHECK(p::create_directories(p::join(folder, "objects")) && p::write_text(p::join(folder, "chunk.json"), "{}") && p::write_text(p::join(root_dir.path(), "outside.json"), "secret"));
    const jage::core::Sha256 before = sc::directory_digest(folder);
#if !defined(_WIN32)
    JAGE_CHECK(::symlink(p::join(root_dir.path(), "outside.json").c_str(), p::join(folder, "objects/aaaaab.json").c_str()) == 0);
    JAGE_CHECK(sc::directory_digest(folder) == before);
#endif
    JAGE_CHECK(p::create_directories(p::join(root_dir.path(), "away")) && p::write_text(p::join(root_dir.path(), "away/x.json"), "secret"));
    JAGE_CHECK(p::create_directory_link(p::join(root_dir.path(), "away"), p::join(folder, "hlod")) && sc::directory_digest(folder) == before);
}

// directory_digest with the project root counts a link the root accepts under its listed name, so an edit of its target changes the digest.
JAGE_TEST(project, a_folder_digest_counts_a_link_inside_the_project_and_sees_its_target_change) {
    const jage::test::TempDir root_dir = temp_dir("digest-link-inside"), away_dir = temp_dir("digest-link-inside-away");
    const std::string folder = p::join(root_dir.path(), "chunk"), shared = p::join(root_dir.path(), "shared");
    JAGE_CHECK(p::create_directories(p::join(folder, "objects")) && p::write_text(p::join(folder, "chunk.json"), "{}") && p::create_directories(shared) && p::create_directories(away_dir.path()));
    const p::ResolvedRoot root(root_dir.path());
    jage::core::Sha256 last = sc::directory_digest(folder, &root);
    const auto changed = [&] { const jage::core::Sha256 now = sc::directory_digest(folder, &root); const bool differs = !(now == last); last = now; return differs; };
#if !defined(_WIN32)
    JAGE_CHECK(p::write_text(p::join(shared, "aaaaab.json"), "one") && ::symlink(p::join(shared, "aaaaab.json").c_str(), p::join(folder, "objects/aaaaab.json").c_str()) == 0);
    JAGE_CHECK(changed());
    JAGE_CHECK(p::write_text(p::join(shared, "aaaaab.json"), "two") && changed());
#endif
    JAGE_CHECK(p::create_directories(p::join(shared, "cells")) && p::write_text(p::join(shared, "cells/x.json"), "x") && p::create_directory_link(p::join(shared, "cells"), p::join(folder, "hlod")));
    JAGE_CHECK(changed());
    JAGE_CHECK(p::write_text(p::join(shared, "cells/x.json"), "y") && changed());
    // without the root no link counts; with it a link out stays out and a link back to the folder is not descended again
    const jage::core::Sha256 bare = sc::directory_digest(folder);
    JAGE_CHECK(p::write_text(p::join(shared, "cells/x.json"), "z") && sc::directory_digest(folder) == bare && changed());
    JAGE_CHECK(p::write_text(p::join(away_dir.path(), "x.json"), "secret") && p::create_directory_link(away_dir.path(), p::join(folder, "far")) && !changed());
    JAGE_CHECK(p::create_directory_link(folder, p::join(folder, "objects/loop")) && !changed());
    JAGE_CHECK(p::create_directory_link(root_dir.path(), p::join(folder, "up")) && !changed());
    // a second link to the same folder counts again under its own name; a ring a -> b -> a ends where it began
    JAGE_CHECK(p::create_directory_link(p::join(shared, "cells"), p::join(folder, "hlod-again")) && changed());
    JAGE_CHECK(p::create_directories(p::join(shared, "a")) && p::create_directories(p::join(shared, "b")) && p::write_text(p::join(shared, "a/a.json"), "a") && p::write_text(p::join(shared, "b/b.json"), "b"));
    JAGE_CHECK(p::create_directory_link(p::join(shared, "b"), p::join(shared, "a/to-b")) && p::create_directory_link(p::join(shared, "a"), p::join(shared, "b/to-a")));
    JAGE_CHECK(p::create_directory_link(p::join(shared, "a"), p::join(folder, "ring")) && changed());
    JAGE_CHECK(p::write_text(p::join(shared, "b/b.json"), "b2") && changed());
}

JAGE_TEST(project, registry_and_ecs_instantiation) {
    const jage::test::TempDir root_dir = temp_dir("project");
    const std::string& root = root_dir.path();
    std::string error;
    JAGE_CHECK(sc::Project::create(root, "demo", error));
    sc::Project project;
    JAGE_CHECK(project.open(root, error) && project.name() == "demo" && project.document("main") != nullptr && project.document("main")->boot && project.profiles().size() == 3);
    JAGE_CHECK(p::exists(p::join(root, "scenes/main/scene.json")) && p::exists(p::join(root, ".gitignore")));
    (void)project.add_document("lamp", "prefab");
    JAGE_CHECK(project.save(error) && scene_dir(project, "lamp") == p::join(p::resolved_path(root), "prefabs/lamp"));
    // a scene with hierarchy and references instantiates into an ECS world
    sc::Document d;
    sc::Entity& hero = d.create("Hero", {});
    hero.components["Position"] = obj({{"x", j::Value(3.0)}, {"y", j::Value(0.0)}, {"z", j::Value(0.0)}});
    sc::Entity& cam = d.create("Camera", hero.id);
    cam.components["Follow"] = obj({{"target", j::Value(hero.id.str())}, {"distance", j::Value(2.5)}});
    jage::ecs::World world;
    const sc::Instantiated inst = sc::instantiate(d, world);
    JAGE_CHECK(inst.issues.empty() && inst.entities.size() == 2 && world.entity_count() == 2);
    const jage::ecs::Entity h = inst.entities.at(hero.id), c = inst.entities.at(cam.id);
    JAGE_CHECK(world.get_read<Position>(h) != nullptr && world.get_read<Position>(h)->x == 3.0f);
    JAGE_CHECK(world.get_read<Follow>(c) != nullptr && world.get_read<Follow>(c)->target.id == h.id() && world.get_read<Follow>(c)->distance == 2.5f);
    JAGE_CHECK(jage::ecs::parent_of(world, c) == h);
    (void)p::remove_directory(root);
}

// A command-line save, and a creation over an existing project, while another writer holds the project lock: refused naming it, project.json unchanged.
JAGE_TEST(project, a_save_or_a_creation_while_another_writer_holds_the_project_lock_is_refused) {
    const jage::test::TempDir dir("scene-project-lock", false);
    const std::string game = jage::platform::join(dir.path(), "game");
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    const std::string lock_file = jage::platform::join(game, "cache/packages/write.lock");
    JAGE_CHECK(jage::platform::create_directories(jage::platform::join(game, "cache/packages")));
    jage::platform::FileLock other;
    JAGE_CHECK(other.acquire(lock_file) && other.write_note("jage package add, process 4242"));
    std::string before;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(game, "project.json"), before));
    jage::scene::Project p;
    JAGE_CHECK(p.open(game, error));
    p.settings().set("marker", jage::core::json::Value("written by the second writer"));
    error.clear();
    JAGE_CHECK(!p.save(error) && error.find("jage package add, process 4242") != std::string::npos);
    error.clear();
    JAGE_CHECK(!jage::scene::Project::create(game, "Other", error) && error.find("jage package add, process 4242") != std::string::npos);
    std::string after;
    JAGE_CHECK(jage::platform::read_text(jage::platform::join(game, "project.json"), after) && after == before);
    other.release();
    JAGE_CHECK(p.save(error) && jage::platform::read_text(jage::platform::join(game, "project.json"), after) && after.find("written by the second writer") != std::string::npos);
}

namespace {
// A built game's files by path, folders from their names: the mount a pack that opens adds parts to.
struct GrowingTree final : p::MountedTree {
    std::map<std::string, std::string, std::less<>> files;
    bool read(std::string_view r, std::vector<std::uint8_t>& out) const override {
        const auto it = files.find(r);
        if (it == files.end()) return false;
        out.assign(it->second.begin(), it->second.end());
        return true;
    }
    bool stat(std::string_view r, p::FileInfo& out) const override {
        out = p::FileInfo{};
        out.name = std::string(p::file_name(r));
        if (const auto it = files.find(r); it != files.end()) { out.size = it->second.size(); return true; }
        const std::string prefix = r.empty() ? std::string() : std::string(r) + "/";
        for (const auto& f : files) if (f.first.starts_with(prefix)) { out.directory = true; return true; }
        return false;
    }
    bool list(std::string_view r, std::vector<p::FileInfo>& out) const override {
        out.clear();
        const std::string prefix = r.empty() ? std::string() : std::string(r) + "/";
        for (const auto& f : files) {
            if (!f.first.starts_with(prefix)) continue;
            const std::string rest = f.first.substr(prefix.size());
            const std::size_t slash = rest.find('/');
            p::FileInfo fi;
            fi.name = rest.substr(0, slash);
            fi.directory = slash != std::string::npos;
            if (out.empty() || out.back().name != fi.name) out.push_back(std::move(fi));
        }
        return true;
    }
};
}  // namespace

// Acceptance (manual 28, "Sealed parts"): a built game's project answers the documents of a sealed part once the mount grows; a part naming a document twice is refused alone.
JAGE_TEST(project, a_built_projects_sealed_documents_answer_once_the_mount_grows) {
    const jage::test::TempDir base = temp_dir("sealed-documents");
    const std::string root = p::normalize(p::join(base.path(), "built"));
    auto tree = std::make_shared<GrowingTree>();
    tree->files["project.json"] = R"({"version": 1, "name": "demo", "documents": [{"name": "main", "kind": "scene", "path": "scenes/main", "boot": true}]})";
    p::mount(root, tree);
    {
        sc::Project project;
        std::string error;
        JAGE_CHECK(project.open(root, error));
        JAGE_CHECK(project.document("main") != nullptr && project.document("intro") == nullptr && !project.loadable("intro"));
        tree->files["sealed/story/project.json"] = R"({"documents": [{"name": "intro", "kind": "scene", "path": "scenes/intro"}, {"name": "door", "kind": "prefab", "path": "prefabs/door"}]})";
        tree->files["sealed/twice/project.json"] = R"({"documents": [{"name": "main", "kind": "scene", "path": "scenes/other"}]})";
        tree->grew();
        const sc::DocumentEntry* intro = project.document("intro");
        std::printf("    after the growth: intro %s, door %s, documents() %zu\n", intro != nullptr ? intro->path.c_str() : "(none)", project.document_by_path("prefabs/door") != nullptr ? "found" : "missing", project.documents().size());
        JAGE_CHECK(intro != nullptr && intro->path == "scenes/intro" && project.loadable("intro") && project.document_by_path("prefabs/door") != nullptr);
        JAGE_CHECK(project.document("main") != nullptr && project.document("main")->path == "scenes/main" && project.document_by_path("scenes/other") == nullptr);
        const sc::Project copy = project;
        JAGE_CHECK(copy.document("intro") == intro);  // a copy shares the parts read, so an entry handed out stays valid
    }
    p::unmount(root);
    // a writable project's sealed/ is no part
    const std::string project_dir = p::join(base.path(), "project");
    std::string error;
    JAGE_CHECK(sc::Project::create(project_dir, "demo", error));
    JAGE_CHECK(p::create_directories(p::join(project_dir, "sealed/story")) && p::write_text(p::join(project_dir, "sealed/story/project.json"), R"({"documents": [{"name": "intro", "kind": "scene", "path": "scenes/intro"}]})"));
    sc::Project writable;
    JAGE_CHECK(writable.open(project_dir, error) && writable.document("intro") == nullptr);
}

// Bug: a save from a copy forgot the file's counter, and an object made and deleted left its id to the next one with the references to it
JAGE_TEST(document, a_deleted_objects_id_goes_to_no_new_one_while_the_file_or_a_reference_has_it) {
    const jage::test::TempDir dir("scene-given-ids", false);
    const std::string folder = p::join(dir.path(), "scenes/ids");
    std::vector<sc::Issue> issues;
    sc::Document made;
    const sc::LocalId first = made.create("First", {}).id, second = made.create("Second", {}).id;
    JAGE_CHECK(made.save(folder, issues));
    // the last object of the file is deleted: the save from the copy keeps the counter too
    sc::Document doc;
    JAGE_CHECK(doc.load(folder, issues) && issues.empty() && doc.destroy(second));
    const sc::Document kept = doc.copy();
    std::printf("    counter %u, of the copy %u\n", doc.saved_next_id(), kept.saved_next_id());
    JAGE_CHECK(doc.saved_next_id() == second.value + 1 && kept.saved_next_id() == second.value + 1);
    // made and deleted since: nothing names it, so the file does not change
    const sc::LocalId third = doc.create("Third", {}).id;
    JAGE_CHECK(doc.destroy(third) && doc.saved_next_id() == third.value);
    const sc::LocalId fourth = doc.create("Fourth", {}).id;
    doc.find(first)->components["Follow"] = obj({{"target", j::Value(fourth.str())}, {"distance", j::Value(1.0)}});
    JAGE_CHECK(fourth.value == third.value + 1 && doc.destroy(fourth) && doc.save(folder, issues));
    sc::Document again;
    JAGE_CHECK(again.load(folder, issues));
    const sc::LocalId next = again.create("New", {}).id;
    std::printf("    First follows %s, the new object is %s\n", fourth.str().c_str(), next.str().c_str());
    JAGE_CHECK(next != fourth && next.value == fourth.value + 1);
}

// Bug: past 2^30 the six characters of an id lose its upper bits, so two objects got one file name and nothing said so
JAGE_TEST(document, an_id_past_the_last_one_is_refused_and_new_objects_get_free_ones) {
    const jage::test::TempDir dir("scene-last-id", false);
    const std::string folder = p::join(dir.path(), "scenes/far");
    std::vector<sc::Issue> issues;
    std::string text;
    sc::Document doc;
    const sc::LocalId last{sc::kLastLocalId};
    JAGE_CHECK(sc::LocalId::parse(last.str()) == last);
    (void)doc.create("First", {});
    (void)doc.create("Last", {}, last);
    // the counter is at its end: the next ones are the lowest free, each a file of its own
    const sc::LocalId a = doc.next_id(), b = doc.free_id(a);
    JAGE_CHECK(a.value == 2 && b.value == 3 && doc.create("Free", {}).id == a && doc.create("Free too", {}).id == b);
    const sc::Result far = sc::apply(doc, sc::cmd_create("Past", {}, 0xFFFFFFFFu, sc::LocalId{sc::kLastLocalId + 6}));
    std::printf("    %s\n", far.reason.c_str());
    JAGE_CHECK(!far.ok && far.reason.find("lies past the last one") != std::string::npos && doc.entity_count() == 4);
    JAGE_CHECK(doc.save(folder, issues) && issues.empty());
    sc::Document again;
    JAGE_CHECK(again.load(folder, issues) && issues.empty() && again.entity_count() == 4 && again.next_id().value == 4);
    // a file whose counter lies past the end is named, and its objects are read
    const std::string file = p::join(folder, "scene.json");
    JAGE_CHECK(p::read_text(file, text));
    const std::string was = "\"next_id\": " + std::to_string(sc::kLastLocalId + 1);
    const std::size_t at = text.find(was);
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    JAGE_CHECK(p::write_text(file, text.replace(at, was.size(), "\"next_id\": 5000000000")));
    sc::Document past;
    JAGE_CHECK(past.load(folder, issues) && issues.size() == 1 && past.entity_count() == 4 && past.next_id().value == 4);
    if (issues.empty()) return;
    std::printf("    %s\n", issues.front().text().c_str());
    JAGE_CHECK(issues.front().file == file && issues.front().field == "next_id");
}
