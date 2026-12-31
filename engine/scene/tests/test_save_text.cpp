#include <cstdio>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/world.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"

namespace sc = jage::scene;
namespace p = jage::platform;
namespace j = jage::core::json;

struct Lantern { float glow = 1; bool shadows = true; };
JAGE_COMPONENT(Lantern, 1) { JAGE_FIELD(glow); JAGE_FIELD(shadows); }
// version 1 held the level in another unit, one of the new to eight
struct Meter { float level = 3; float limit = 10; };
JAGE_COMPONENT(Meter, 2) { JAGE_FIELD(level); JAGE_FIELD(limit); }
JAGE_MIGRATION(Meter, 1)(j::Value& v) {
    const j::Value* old = v.find("level");
    v.set("level", j::Value((old != nullptr ? old->as_double() : 1.0) * 8));
}
struct Stair { float height = 0; float width = 2; };
JAGE_STRUCT(Stair, 1) { JAGE_FIELD(height); JAGE_FIELD(width); }
struct Stairs { jage::schema::Buffer<Stair> steps; Stair top; };
JAGE_COMPONENT(Stairs, 1) { JAGE_FIELD(steps); JAGE_FIELD(top); }
struct Shade { jage::schema::StringId id{}; int level = 1, weight = 7; };
JAGE_STRUCT(Shade, 1) { JAGE_FIELD(id); JAGE_FIELD(level); JAGE_FIELD(weight); }
struct Palette { jage::schema::Buffer<Shade> shades; int count = 0; };
JAGE_COMPONENT(Palette, 1) { JAGE_FIELD(shades).keyed("id"); JAGE_FIELD(count); }

namespace {
using Files = std::map<std::string, std::string>;  // a document's folder, by name

const sc::LocalId kLamp{1}, kBulb{2}, kPost{3}, kSteps{4}, kCopy{5}, kNew{6};
std::string file_of(sc::LocalId id) { return "objects/" + id.str() + ".json"; }

j::Value parsed(std::string_view text) {
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(text, v, e));
    return v;
}
std::string spelled(const j::Value& v) { return j::write(v) + "\n"; }

// A document of `kind` as an engine without Lantern.shadows, Meter's version 2, Stairs.top, Stair.width and Shade.weight wrote it.
Files old_files(std::string_view kind) {
    std::string head = "{\"format\":\"jage-scene\",\"version\":" + std::to_string(sc::kSceneFormatVersion) + ",\"name\":\"level\",\"kind\":\"" + std::string(kind) + "\"";
    if (kind == "world") head += R"(,"grid":{"origin":[0.0,0.0],"cell":64.0,"count":[1,1],"key":"{x:03}_{z:03}"},"layers":[])";
    Files out;
    out[kind == "chunk" ? "chunk.json" : "scene.json"] = spelled(parsed(head + R"(,"singletons":{"Lantern":{"glow":0.5}},"objects":["aaaaab","aaaaad","aaaaae","aaaaaf"],"next_id":6})"));
    out[file_of(kLamp)] = spelled(parsed(R"({"id":"aaaaab","stable":"a0d10000000000b1","name":"Lamp","components":{"Lantern":{"glow":5.0}},"children":[
        {"id":"aaaaac","stable":"a0d10000000000b2","name":"Bulb","components":{"Lantern":{"glow":2.0},"Meter":{"level":1.0}},"children":[]}]})"));
    out[file_of(kPost)] = spelled(parsed(R"({"id":"aaaaad","stable":"a0d10000000000b3","name":"Post","components":{"Lantern":{"glow":3.0},"Meter":{"level":1.0}},"children":[]})"));
    // on one line, without a line's end and with a member no format declares
    out[file_of(kSteps)] = R"({"note":"kept","id":"aaaaae","stable":"a0d10000000000b4","name":"Steps","components":{"Stairs":{"steps":[{"height":1.0},{"height":2.0},{"height":3.0}]}},"children":[]})";
    out[file_of(kCopy)] = spelled(parsed(R"({"id":"aaaaaf","stable":"a0d10000000000b5","name":"Copy","prefab":{"path":"prefabs/post","overrides":{"Lantern/glow":4.0,"Palette/shades":[{"id":"a","level":2}]}},"components":{},"children":[]})"));
    return out;
}

bool write_files(const std::string& folder, const Files& files) {
    bool ok = p::create_directories(p::join(folder, "objects"));
    for (const auto& [name, text] : files) ok = p::write_text(p::join(folder, name), text) && ok;
    return ok;
}
Files read_files(const std::string& folder) {
    Files out;
    for (const char* name : {"scene.json", "chunk.json"})
        if (std::string text; p::exists(p::join(folder, name)) && p::read_text(p::join(folder, name), text)) out[name] = text;
    std::vector<p::FileInfo> objects;
    JAGE_CHECK(p::list_directory(p::join(folder, "objects"), objects));
    for (const p::FileInfo& f : objects) JAGE_CHECK(p::read_text(p::join(folder, "objects/" + f.name), out["objects/" + f.name]));
    return out;
}
// Whether both are the same; else what differs is printed under `what`.
bool same_files(std::string_view what, const Files& is, const Files& want) {
    if (is == want) return true;
    std::printf("    %s\n", std::string(what).c_str());
    for (const auto& [name, text] : want) {
        const auto at = is.find(name);
        if (at == is.end()) std::printf("      %s is missing\n", name.c_str());
        else if (at->second != text) std::printf("      %s is\n%s      and not\n%s", name.c_str(), at->second.c_str(), text.c_str());
    }
    for (const auto& [name, text] : is) if (!want.contains(name)) std::printf("      %s is there: %s", name.c_str(), text.c_str());
    return false;
}

void edit(Files& files, const std::string& name, const std::function<void(j::Value&)>& change) {
    j::Value v = parsed(files[name]);
    change(v);
    files[name] = spelled(v);
}
j::Value& part(j::Value& object, std::string_view type) { return *object.find("components")->find(type); }
j::Value& child(j::Value& object) { return object.find("children")->as_array().front(); }
void list_roots(Files& files, const std::string& scene, std::initializer_list<sc::LocalId> roots, int next_id = 6) {
    edit(files, scene, [&](j::Value& v) {
        j::Array ids;
        for (const sc::LocalId id : roots) ids.emplace_back(id.str());
        v.set("objects", j::Value(std::move(ids)));
        v.set("next_id", j::Value(std::int64_t{next_id}));
    });
}

struct Case {
    const char* what;
    sc::Command command;
    std::function<void(Files&)> change;  // what of the folder may differ after it
};

std::vector<Case> cases(const std::string& scene) {
    const auto made = [](sc::LocalId parent) { sc::Command c = sc::cmd_create("New", parent, 0xFFFFFFFFu, kNew); c.stable = 0xa0d10000000000b6ull; return c; };
    const char* const fresh = R"({"id":"aaaaag","stable":"a0d10000000000b6","name":"New","components":{},"children":[]})";
    const auto lamp_glow = [](Files& f) { edit(f, file_of(kLamp), [](j::Value& v) { part(v, "Lantern").set("glow", j::Value(9.0)); }); };
    std::vector<Case> out;
    out.push_back({"a value of a component", sc::cmd_set_property(kLamp, "Lantern", "glow", j::Value(9.0)), lamp_glow});
    out.push_back({"a whole component", sc::cmd_set_component(kLamp, "Lantern", parsed(R"({"glow":9.0})")), lamp_glow});
    out.push_back({"a value it has already", sc::cmd_set_property(kLamp, "Lantern", "glow", j::Value(5.0)), [](Files&) {}});
    out.push_back({"a new field to the value it has without the file", sc::cmd_set_property(kLamp, "Lantern", "shadows", j::Value(true)), [](Files&) {}});
    out.push_back({"a new field", sc::cmd_set_property(kLamp, "Lantern", "shadows", j::Value(false)), [](Files& f) { edit(f, file_of(kLamp), [](j::Value& v) { part(v, "Lantern").set("shadows", j::Value(false)); }); }});
    out.push_back({"a value of a component of an older version", sc::cmd_set_property(kBulb, "Meter", "level", j::Value(4.0)),
                   [](Files& f) { edit(f, file_of(kLamp), [](j::Value& v) { child(v).find("components")->set("Meter", parsed(R"({"$v":2,"level":4.0,"limit":10.0})")); }); }});
    out.push_back({"a component added", sc::cmd_set_component(kLamp, "Meter", parsed(R"({"level":2.0,"limit":5.0})")),
                   [](Files& f) { edit(f, file_of(kLamp), [](j::Value& v) { v.find("components")->set("Meter", parsed(R"({"$v":2,"level":2.0,"limit":5.0})")); }); }});
    out.push_back({"a component removed", sc::cmd_remove_component(kPost, "Lantern"), [](Files& f) { edit(f, file_of(kPost), [](j::Value& v) { (void)v.find("components")->erase("Lantern"); }); }});
    out.push_back({"the order of the components", sc::cmd_reorder_components(kPost, {"Meter", "Lantern"}), [](Files& f) {
                       edit(f, file_of(kPost), [](j::Value& v) {
                           (void)v.erase("children");
                           v.set("component_order", parsed(R"(["Meter","Lantern"])"));
                           v.set("children", j::Value(j::Array{}));
                       });
                   }});
    out.push_back({"a name", sc::cmd_rename(kPost, "Pole"), [](Files& f) { edit(f, file_of(kPost), [](j::Value& v) { v.set("name", j::Value("Pole")); }); }});
    out.push_back({"a value in a list", sc::cmd_set_property(kSteps, "Stairs", "steps.1.height", j::Value(7.0)),
                   [](Files& f) { edit(f, file_of(kSteps), [](j::Value& v) { part(v, "Stairs").find("steps")->as_array()[1].set("height", j::Value(7.0)); }); }});
    out.push_back({"a list without its second entry", sc::cmd_set_property(kSteps, "Stairs", "steps", parsed(R"([{"height":1.0},{"height":3.0}])")),
                   [](Files& f) { edit(f, file_of(kSteps), [](j::Value& v) { j::Array& steps = part(v, "Stairs").find("steps")->as_array(); steps.erase(steps.begin() + 1); }); }});
    out.push_back({"an override", sc::cmd_set_override(kCopy, "Lantern/glow", j::Value(6.0)), [](Files& f) { edit(f, file_of(kCopy), [](j::Value& v) { v.find("prefab")->find("overrides")->set("Lantern/glow", j::Value(6.0)); }); }});
    out.push_back({"an override more", sc::cmd_set_override(kCopy, "Meter/level", j::Value(6.0)), [](Files& f) {
                       edit(f, file_of(kCopy), [](j::Value& v) { v.find("prefab")->set("overrides", parsed(R"({"Lantern/glow":4.0,"Meter/level":6.0,"Palette/shades":[{"id":"a","level":2}]})")); });
                   }});
    out.push_back({"an override less", sc::cmd_clear_override(kCopy, "Lantern/glow"), [](Files& f) { edit(f, file_of(kCopy), [](j::Value& v) { (void)v.find("prefab")->find("overrides")->erase("Lantern/glow"); }); }});
    out.push_back({"an override of a keyed list", sc::cmd_set_override(kCopy, "Palette/shades", parsed(R"([{"id":"a","level":5}])")),
                   [](Files& f) { edit(f, file_of(kCopy), [](j::Value& v) { v.find("prefab")->find("overrides")->find("Palette/shades")->as_array()[0].set("level", j::Value(5)); }); }});
    out.push_back({"a singleton", sc::cmd_set_singleton("Lantern", parsed(R"({"glow":0.7})")), [scene](Files& f) { edit(f, scene, [](j::Value& v) { v.find("singletons")->find("Lantern")->set("glow", j::Value(0.7)); }); }});
    out.push_back({"a singleton to what it is already", sc::cmd_set_singleton("Lantern", parsed(R"({"glow":0.5,"shadows":true})")), [](Files&) {}});
    out.push_back({"an object added", made({}), [scene, fresh](Files& f) { f[file_of(kNew)] = spelled(parsed(fresh)); list_roots(f, scene, {kLamp, kPost, kSteps, kCopy, kNew}, 7); }});
    out.push_back({"a child added", made(kPost), [scene, fresh](Files& f) {
                       edit(f, file_of(kPost), [&](j::Value& v) { v.find("children")->as_array().push_back(parsed(fresh)); });
                       list_roots(f, scene, {kLamp, kPost, kSteps, kCopy}, 7);
                   }});
    out.push_back({"an object removed", sc::cmd_destroy(kPost), [scene](Files& f) { f.erase(file_of(kPost)); list_roots(f, scene, {kLamp, kSteps, kCopy}); }});
    out.push_back({"a child removed", sc::cmd_destroy(kBulb), [](Files& f) { edit(f, file_of(kLamp), [](j::Value& v) { v.find("children")->as_array().clear(); }); }});
    out.push_back({"a child moved to the top", sc::cmd_reparent(kBulb, {}, 4), [scene](Files& f) {
                       j::Value bulb;
                       edit(f, file_of(kLamp), [&](j::Value& v) { bulb = child(v); v.find("children")->as_array().clear(); });
                       f[file_of(kBulb)] = spelled(bulb);
                       list_roots(f, scene, {kLamp, kPost, kSteps, kCopy, kBulb});
                   }});
    out.push_back({"a child moved below another object", sc::cmd_reparent(kBulb, kPost, 0), [](Files& f) {
                       j::Value bulb;
                       edit(f, file_of(kLamp), [&](j::Value& v) { bulb = child(v); v.find("children")->as_array().clear(); });
                       edit(f, file_of(kPost), [&](j::Value& v) { v.find("children")->as_array().push_back(bulb); });
                   }});
    out.push_back({"an object moved below another", sc::cmd_reparent(kSteps, kLamp, 0), [scene](Files& f) {
                       const j::Value steps = parsed(f[file_of(kSteps)]);
                       f.erase(file_of(kSteps));
                       edit(f, file_of(kLamp), [&](j::Value& v) { j::Array& children = v.find("children")->as_array(); children.insert(children.begin(), steps); });
                       list_roots(f, scene, {kLamp, kPost, kCopy});
                   }});
    out.push_back({"two objects at once", sc::cmd_batch({sc::cmd_set_property(kLamp, "Lantern", "glow", j::Value(9.0)), sc::cmd_rename(kSteps, "Flight")}), [lamp_glow](Files& f) {
                       lamp_glow(f);
                       edit(f, file_of(kSteps), [](j::Value& v) { v.set("name", j::Value("Flight")); });
                   }});
    return out;
}

// Loads `before`, applies the command and writes: a command's save, or the list of files the editor writes.
void check_cases(std::string_view kind, bool listed) {
    const Files before = old_files(kind);
    for (const Case& c : cases(kind == "chunk" ? "chunk.json" : "scene.json")) {
        Files want = before;
        c.change(want);
        const jage::test::TempDir tmp("save-text", false);
        const std::string& folder = tmp.path();
        sc::Document d;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(write_files(folder, before) && d.load(folder, issues) && issues.empty());
        const sc::OlderForms older = d.older_forms();
        const sc::Result r = sc::apply(d, c.command);
        if (!r.ok) std::printf("    %s: %s\n", c.what, r.reason.c_str());
        JAGE_CHECK(r.ok);
        if (listed) {
            std::vector<sc::FileChange> changes;
            JAGE_CHECK(d.changed_files(folder, d.files(), older, changes, issues));
            for (const sc::FileChange& f : changes) {
                const auto was = before.find(f.name);
                JAGE_CHECK(f.before == (was != before.end() ? sc::file_hash(was->second) : 0));
                JAGE_CHECK(f.removed ? p::remove_file(p::join(folder, f.name)) : p::write_text(p::join(folder, f.name), f.text));
            }
        } else {
            JAGE_CHECK(d.save(folder, issues, false));
        }
        JAGE_CHECK(same_files(std::string(kind) + ", " + c.what, read_files(folder), want));
        sc::Document again;
        JAGE_CHECK(again.load(folder, issues) && again.content_hash() == d.content_hash());
    }
}
}  // namespace

// Bug: the save of a command wrote the defaults of newer fields into every object of the scene
JAGE_TEST(document, a_command_on_one_object_leaves_the_text_of_every_other_one) { check_cases("scene", false); }
JAGE_TEST(document, a_command_on_one_object_of_a_prefab_a_world_or_a_cell_leaves_the_text_of_every_other_one) {
    for (const char* kind : {"prefab", "world", "chunk"}) check_cases(kind, false);
}
// Bug: the list of files the editor writes had those defaults in the children of the edited object
JAGE_TEST(document, the_files_the_editor_writes_differ_in_the_edited_values_alone) { check_cases("scene", true); }

JAGE_TEST(document, an_object_without_an_id_of_its_own_gets_one_in_its_file_alone) {
    Files files = old_files("scene");
    edit(files, file_of(kPost), [](j::Value& v) { (void)v.erase("stable"); });
    const jage::test::TempDir tmp("save-text-stable", false);
    sc::Document d;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(write_files(tmp.path(), files) && d.load(tmp.path(), issues) && d.find(kPost) != nullptr && d.save(tmp.path(), issues, false));
    if (d.find(kPost) == nullptr) return;
    Files want = old_files("scene");
    edit(want, file_of(kPost), [&](j::Value& v) { v.set("stable", j::Value(sc::stable_ref_text(d.find(kPost)->stable))); });
    JAGE_CHECK(same_files("a derived id", read_files(tmp.path()), want));
}

// A scene of an older format is written whole: its files have to be of one format.
JAGE_TEST(document, a_save_of_an_older_scene_format_writes_every_object_in_todays_form) {
    Files files = old_files("scene");
    edit(files, "scene.json", [](j::Value& v) { v.set("version", j::Value(std::int64_t{sc::kSceneFormatVersion - 1})); });
    const jage::test::TempDir tmp("save-text-format", false);
    sc::Document d;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(write_files(tmp.path(), files) && d.load(tmp.path(), issues) && d.save(tmp.path(), issues, false));
    const Files now = read_files(tmp.path());
    JAGE_CHECK(parsed(now.at("scene.json")).find("version")->as_int() == sc::kSceneFormatVersion);
    for (const sc::LocalId id : d.roots()) JAGE_CHECK(now.at(file_of(id)) == spelled(d.entity_json(id)));
    JAGE_CHECK(now.at(file_of(kLamp)).find("\"shadows\"") != std::string::npos);
}

// Bug: saving all open scenes wrote the defaults of newer fields into the ones nobody had edited
JAGE_TEST(world, a_save_of_all_open_scenes_writes_the_edited_value_alone) {
    const Files before = old_files("scene");
    const jage::test::TempDir first("save-text-first", false), second("save-text-second", false);
    sc::EditWorld w;
    std::vector<sc::Issue> issues;
    for (const std::string& folder : {first.path(), second.path()}) {
        auto d = std::make_unique<sc::Document>();
        JAGE_CHECK(write_files(folder, before) && d->load(folder, issues));
        (void)w.open(std::move(d));
    }
    w.set_active(0);
    JAGE_CHECK(w.apply(sc::cmd_set_property(kLamp, "Lantern", "glow", j::Value(9.0))).ok && w.save_all(issues));
    Files want = before;
    edit(want, file_of(kLamp), [](j::Value& v) { part(v, "Lantern").set("glow", j::Value(9.0)); });
    JAGE_CHECK(same_files("the edited scene", read_files(first.path()), want));
    JAGE_CHECK(same_files("the other scene", read_files(second.path()), before));
}
