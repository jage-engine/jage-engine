#include <atomic>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "thread_reads.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/gizmo.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/entity_menu.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/panels.hpp"
#include "jage/ui/document.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/physics/joints.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/components.hpp"
#include "jage/test/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/streaming/convert.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/sha256.hpp"
#include "jage/geo/geo.hpp"
#include "jage/platform/time.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/test/timing.hpp"
#include "jage/test/test.hpp"
#include "streamed_world.hpp"
#include "held_flush.hpp"

struct PrefabRow { jage::schema::StringId name{}; int size = 0; };
JAGE_STRUCT(PrefabRow, 1) { JAGE_FIELD(name); JAGE_FIELD(size); }
struct PrefabBank { jage::schema::Buffer<PrefabRow> rows; };
JAGE_COMPONENT(PrefabBank, 1) { b.internal(); JAGE_FIELD(rows).keyed("name"); }

// version 1 counted the time in tenths
struct PrefabDialPart { float time = 1; };
JAGE_STRUCT(PrefabDialPart, 2) { JAGE_FIELD(time); }
JAGE_MIGRATION(PrefabDialPart, 1)(jage::core::json::Value& v) {
    if (const auto* old = v.find("time")) v.set("time", jage::core::json::Value(old->as_double() * 10));
}
struct PrefabDial { PrefabDialPart part{}; };
JAGE_COMPONENT(PrefabDial, 1) { b.internal(); JAGE_FIELD(part); }

namespace {
namespace ed = jage::editor;
namespace sc = jage::scene;
namespace st = jage::streaming;
namespace r = jage::renderer;
namespace j = jage::core::json;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) {
    j::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

j::Value vec3(double x, double y, double z) {
    return j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)});
}

j::Value transform_val(double x, double y, double z) {
    return obj({
        {"position", vec3(x, y, z)},
        {"rotation", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0), j::Value(1.0)})},
        {"scale", vec3(1.0, 1.0, 1.0)},
    });
}

j::Value light_val(double intensity, double range = 10.0) {
    return obj({
        {"$v", j::Value(static_cast<std::int64_t>(2))},
        {"kind", j::Value("Point")},
        {"intensity", j::Value(intensity)},
        {"range", j::Value(range)},
        {"color", j::Value(j::Array{j::Value(1.0), j::Value(0.9), j::Value(0.8), j::Value(1.0)})},
    });
}

sc::LocalId created_id(const ed::CommandResult& r) {
    if (!r.ok) return {};
    if (const j::Value* v = r.value.find("created")) return sc::LocalId::parse(v->as_string());
    if (const j::Value* v = r.value.find("id")) return sc::LocalId::parse(v->as_string());
    return {};
}

struct PrefabProject {
    jage::platform::ScopedTempDir dir;
    ed::Session s;
    bool ok = false;

    explicit PrefabProject(std::string_view tag) : dir(tag) {
        s.autosave_enabled = false;
        std::string err;
        ok = sc::Project::create(dir.path(), "prefab-test", err) && s.open_project(dir.path(), err) && s.open_scene("main", err) != nullptr;
    }

    sc::LocalId add_lit_entity(std::string_view name, double x, double y, double z, double intensity, sc::LocalId parent = {}) {
        j::Object create_p{{"name", j::Value(std::string(name))}};
        if (parent.valid()) create_p.emplace_back("parent", j::Value(parent.str()));
        const ed::CommandResult cr = s.run("entity.create", j::Value(std::move(create_p)));
        if (!cr.ok) return {};
        const sc::LocalId id = created_id(cr);
        (void)s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}, {"value", transform_val(x, y, z)}}));
        (void)s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Light")}, {"value", light_val(intensity)}}));
        return id;
    }
};

double light_intensity_in_world(const jage::ecs::World& w, std::uint64_t stable_id) {
    double found = -1.0;
    jage::ecs::Query q(const_cast<jage::ecs::World&>(w), jage::ecs::QueryDesc{{jage::ecs::type_id<r::Light>(), jage::ecs::type_id<jage::ecs::StableId>()}, {}, {}, {}, true});
    for (const jage::ecs::ChunkView& v : q.chunks()) {
        const auto lights = v.get_read<r::Light>();
        const auto ids = v.get_read<jage::ecs::StableId>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (ids[i].value == stable_id) found = static_cast<double>(lights[i].intensity);
        }
    }
    return found;
}

bool near(double a, double b, double eps = 1e-3) { return std::fabs(a - b) <= eps; }

}  // namespace

JAGE_TEST(prefabs, keyed_rows_edit_apply_and_revert_without_freezing_their_neighbours) {
    PrefabProject f("pf-entries");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto a = f.add_lit_entity("Bank", 0, 0, 0, 50);
    const auto row = [](const char* name, int size) { return obj({{"name", name}, {"size", size}}); };
    const j::Array initial{row("a.b", 1), row("b", 2)};
    JAGE_CHECK(f.s.apply(sc::cmd_set_component(a, "PrefabBank", obj({{"rows", initial}}))).ok);
    f.s.select({a}, a);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", "Bank"}})).ok);
    const auto b = created_id(f.s.run("prefab.instantiate", obj({{"name", "Other"}, {"path", "prefabs/Bank"}})));
    const auto entity = [&](sc::LocalId id) { return f.s.active()->doc->find(id); };
    const auto edit = [&](sc::LocalId id, const std::string& field, const j::Value& v) {
        return f.s.run("property.set", obj({{"id", id.str()}, {"type", "PrefabBank"}, {"field", field}, {"value", v}})).ok;
    };
    const auto value = [&](sc::LocalId id, std::size_t i) {
        const auto all = ed::prefab_effective_root_components(f.s, *entity(id));
        const auto& rows = all.at("PrefabBank").find("rows")->as_array();
        return i < rows.size() ? rows[i].find("size")->as_int() : -1;
    };
    const auto draw = [&](jage::ui::Document& ui) {
        std::map<std::string, j::Value> base;
        const auto all = ed::prefab_effective_root_components(f.s, *entity(a), &base);
        ed::build_component_widgets(ui.root(), *jage::schema::find_type("PrefabBank"), "PrefabBank", all.at("PrefabBank"), &base.at("PrefabBank"),
            [&](const ed::FieldRef& field, const j::Value& v, bool) { JAGE_CHECK(edit(a, field.path, v)); });
    };
    jage::ui::Document ui;
    draw(ui);
    auto* number = ui.root().find("field-PrefabBank-rows[a%2Eb.size]");
    JAGE_CHECK(number != nullptr);
    if (number == nullptr) return;
    jage::ui::Element* input = nullptr;
    number->visit([&](jage::ui::Element& el) { if (el.type() == "TextField") input = &el; });
    JAGE_CHECK(input != nullptr);
    if (input == nullptr) return;
    input->set_text("10");
    input->on_change(*input);
    JAGE_CHECK(value(a, 0) == 10 && value(b, 0) == 1);
    JAGE_CHECK(f.s.run("edit.undo").ok && value(a, 0) == 1 && f.s.run("edit.redo").ok && value(a, 0) == 10);
    jage::ui::Document marked;
    draw(marked);
    JAGE_CHECK(marked.root().find("field-PrefabBank-rows[a%2Eb.size]")->has_class("jage-field--override"));
    JAGE_CHECK(!marked.root().find("field-PrefabBank-rows[b.size]")->has_class("jage-field--override"));
    JAGE_CHECK(edit(b, "rows", j::Array{row("b", 9), row("a.b", 1)}));
    const auto& ov = entity(b)->prefab->overrides;
    JAGE_CHECK(ov.size() == 1 && ov.front().path == "PrefabBank/rows[b]");
    JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", b.str()}, {"path", "PrefabBank/rows[b]"}})).ok);
    JAGE_CHECK(value(a, 0) == 10 && value(a, 1) == 9);
    JAGE_CHECK(f.s.run("edit.undo").ok && value(a, 1) == 2 && f.s.run("edit.redo").ok && value(a, 1) == 9);
    auto* remove = marked.root().find("remove-PrefabBank-rows[b]");
    JAGE_CHECK(remove != nullptr);
    if (remove == nullptr) return;
    remove->on_click(*remove);
    JAGE_CHECK(value(a, 1) == -1 && ed::prefab_instance_overrides(f.s, *entity(a)).size() == 2);
    JAGE_CHECK(f.s.run("edit.undo").ok && value(a, 1) == 9 && f.s.run("edit.redo").ok && value(a, 1) == -1);
    JAGE_CHECK(f.s.run("prefab.revert", obj({{"id", a.str()}, {"path", "PrefabBank/rows[b]"}})).ok && value(a, 1) == 9);
    const j::Array ids{a.str(), b.str()};
    JAGE_CHECK(f.s.run("property.set", obj({{"ids", ids}, {"type", "PrefabBank"}, {"field", "rows[c.size]"}, {"value", 8}})).ok);
    JAGE_CHECK(value(a, 2) == 8 && value(b, 2) == 8);
    JAGE_CHECK(f.s.run("edit.undo").ok && value(a, 2) == -1 && value(b, 2) == -1 && f.s.run("edit.redo").ok);
    JAGE_CHECK(f.s.run("prefab.revert", obj({{"ids", ids}, {"component", "PrefabBank"}, {"field", "rows[c]"}})).ok);
    JAGE_CHECK(value(a, 2) == -1 && value(b, 2) == -1 && value(a, 0) == 10);
    JAGE_CHECK(f.s.run("edit.undo").ok && value(a, 2) == 8 && value(b, 2) == 8 && f.s.run("edit.redo").ok);
    JAGE_CHECK(f.s.run("play.start").ok);
    if (!f.s.playing()) return;
    JAGE_CHECK(edit(a, "rows[b.size]", 77));
    JAGE_CHECK(f.s.play_document()->find(a)->components.at("PrefabBank").find("rows")->as_array()[1].find("size")->as_int() == 77);
    JAGE_CHECK(f.s.run("play.stop").ok && value(a, 1) == 9);
    JAGE_CHECK(edit(b, "rows[a%2Eb]", {}));
    JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", b.str()}, {"path", "PrefabBank/rows[a%2Eb]"}})).ok);
    JAGE_CHECK(value(a, 0) == 10 && value(b, 0) == 9);
    jage::ui::Document retained;
    draw(retained);
    auto* own = retained.root().find("field-PrefabBank-rows[a%2Eb.size]");
    JAGE_CHECK(own != nullptr && own->has_class("jage-field--override"));
}

JAGE_TEST(prefabs, create_from_single_and_multi_selection_with_two_file_undo) {
    PrefabProject f("pf-create");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    // Single entity becomes a prefab instance in the same step keeping its id, stable id and pose.
    const sc::LocalId lamp = f.add_lit_entity("Lamp", 5.0, 2.0, -3.0, 120.0);
    JAGE_CHECK(lamp.valid());
    const std::uint64_t lamp_stable = f.s.active()->doc->find(lamp)->stable;
    f.s.select({lamp}, lamp);

    const ed::CommandResult cr = f.s.run("prefab.create", obj({{"name", j::Value("Lamp")}}));
    JAGE_CHECK(cr.ok);
    if (!cr.ok) return;
    JAGE_CHECK(cr.value.find("path")->as_string() == "prefabs/Lamp");
    JAGE_CHECK(f.s.project()->document("Lamp") != nullptr);
    JAGE_CHECK(jage::platform::exists(jage::platform::join(f.dir.path(), "prefabs/Lamp/scene.json")));

    const sc::Entity* inst = f.s.active()->doc->find(lamp);
    JAGE_CHECK(inst != nullptr && inst->stable == lamp_stable && inst->prefab != nullptr && inst->prefab->path == "prefabs/Lamp");
    JAGE_CHECK(f.s.primary() == lamp);
    const j::Value* pos = inst->components.at("Transform").find("position");
    JAGE_CHECK(pos != nullptr && near(pos->as_array()[0].as_double(), 5.0) && near(pos->as_array()[1].as_double(), 2.0) && near(pos->as_array()[2].as_double(), -3.0));

    // One undo removes the prefab from project.json and disk and restores the plain entity.
    JAGE_CHECK(f.s.run("edit.undo").ok);
    const sc::Entity* restored = f.s.active()->doc->find(lamp);
    JAGE_CHECK(restored != nullptr && restored->prefab == nullptr && restored->stable == lamp_stable);
    JAGE_CHECK(f.s.project()->document("Lamp") == nullptr);
    JAGE_CHECK(!jage::platform::exists(jage::platform::join(f.dir.path(), "prefabs/Lamp/scene.json")));

    // One redo recreates both the instance and the prefab document on disk.
    JAGE_CHECK(f.s.run("edit.redo").ok);
    JAGE_CHECK(f.s.active()->doc->find(lamp) != nullptr && f.s.active()->doc->find(lamp)->prefab != nullptr);
    JAGE_CHECK(f.s.project()->document("Lamp") != nullptr);
    JAGE_CHECK(jage::platform::exists(jage::platform::join(f.dir.path(), "prefabs/Lamp/scene.json")));

    // Multi-selection of three placed objects becomes one grouped prefab at their centroid.
    const sc::LocalId a = f.add_lit_entity("PostA", 10.0, 0.0, 0.0, 40.0);
    const sc::LocalId b = f.add_lit_entity("PostB", 16.0, 0.0, 0.0, 50.0);
    const sc::LocalId c = f.add_lit_entity("PostC", 13.0, 0.0, 6.0, 60.0);
    f.s.select({a, b, c}, a);
    const ed::CommandResult gcr = f.s.run("prefab.create", obj({{"name", j::Value("Cluster")}}));
    JAGE_CHECK(gcr.ok);
    if (!gcr.ok) return;
    const sc::LocalId cluster_id = created_id(gcr);
    JAGE_CHECK(f.s.active()->doc->find(a) == nullptr && f.s.active()->doc->find(b) == nullptr && f.s.active()->doc->find(c) == nullptr);
    const sc::Entity* cluster = f.s.active()->doc->find(cluster_id);
    JAGE_CHECK(cluster != nullptr && cluster->prefab != nullptr && cluster->prefab->path == "prefabs/Cluster");

    // Expanded world positions of the three children match the original placements.
    sc::PrefabCache cache;
    sc::Document expanded;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache), expanded, issues, cache));
    JAGE_CHECK(expanded.find(cluster_id) != nullptr && expanded.find(cluster_id)->children.size() == 3);
    const j::Value* cpos = cluster->components.at("Transform").find("position");
    JAGE_CHECK(cpos != nullptr && near(cpos->as_array()[0].as_double(), 13.0) && near(cpos->as_array()[2].as_double(), 2.0));

    // One undo restores all three original entities and removes Cluster.
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(f.s.active()->doc->find(a) != nullptr && f.s.active()->doc->find(b) != nullptr && f.s.active()->doc->find(c) != nullptr);
    JAGE_CHECK(f.s.project()->document("Cluster") == nullptr);
}

// A scene setting that names a child of the selection takes the child's new id, and the undo gives the old name back.
JAGE_TEST(prefabs, a_scene_setting_that_names_a_child_follows_it_into_the_prefab) {
    PrefabProject f("pf-setting");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const sc::LocalId nest = f.add_lit_entity("Nest", 0, 0, 0, 1);
    const sc::LocalId egg = f.add_lit_entity("Egg", 1, 0, 0, 1, nest);
    JAGE_CHECK(f.s.apply(sc::cmd_set_singleton("LodMember", obj({{"group", j::Value(egg.str())}, {"level", j::Value(0)}}))).ok);
    const auto named = [&] { return f.s.active()->doc->singletons().at("LodMember").find("group")->as_string(); };
    f.s.select({nest}, nest);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Nest")}})).ok);
    sc::PrefabCache cache;
    sc::Document expanded;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache), expanded, issues, cache));
    const sc::Entity* const child = expanded.find_name("Egg");
    JAGE_CHECK(child != nullptr && named() == sc::stable_ref_text(child->stable));
    JAGE_CHECK(f.s.run("edit.undo").ok && named() == egg.str());
}

// Bug: an ecef edit on a prefab instance is an override and left the prefab's frame, so the sea and the blocks anchored there.
JAGE_TEST(prefabs, an_ecef_edit_on_an_instance_writes_the_frame_and_its_revert_takes_it_back) {
    PrefabProject f("pf-origin");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto vec = [](double x, double y, double z) { return j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)}); };
    const auto run = [&](const char* command, std::initializer_list<std::pair<const char*, j::Value>> args) { return f.s.run(command, obj(args)); };
    // the ecef and the frame of the only WorldOrigin of the expanded scene
    const auto pair_of = [&](std::string& ecef, std::string& frame) {
        sc::PrefabCache cache;
        sc::Document expanded;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache), expanded, issues, cache) && issues.empty());
        int found = 0;
        for (const sc::LocalId id : expanded.all()) {
            const auto& components = expanded.find(id)->components;
            const auto it = components.find("WorldOrigin");
            if (it == components.end()) continue;
            ++found;
            ecef = j::write(*it->second.find("ecef"));
            frame = j::write(*it->second.find("frame_ecef"));
        }
        return found == 1;
    };
    const sc::LocalId earth = f.add_lit_entity("Earth", 0, 0, 0, 1);
    JAGE_CHECK(run("component.add", {{"id", j::Value(earth.str())}, {"type", j::Value("WorldOrigin")}, {"value", obj({{"ecef", vec(6378137.0, 0, 0)}})}}).ok);
    f.s.select({earth}, earth);
    JAGE_CHECK(run("prefab.create", {{"name", j::Value("Earth")}}).ok);
    const auto set = [&](const char* field, j::Value v) { return run("property.set", {{"id", j::Value(earth.str())}, {"type", j::Value("WorldOrigin")}, {"field", j::Value(field)}, {"value", std::move(v)}}).ok; };
    std::string ecef, frame, prefab_ecef;
    JAGE_CHECK(pair_of(prefab_ecef, frame) && frame == prefab_ecef);
    JAGE_CHECK(set("ecef", vec(3000000.0, 4000000.0, 4000000.0)) && pair_of(ecef, frame) && ecef != prefab_ecef && frame == ecef);
    JAGE_CHECK(set("ecef.1", j::Value(4100000.0)) && pair_of(ecef, frame) && ecef.find("4100000") != std::string::npos && frame == ecef);
    // one undo step each, both fields together
    JAGE_CHECK(f.s.run("edit.undo").ok && pair_of(ecef, frame) && ecef.find("4100000") == std::string::npos && frame == ecef);
    JAGE_CHECK(f.s.run("edit.undo").ok && pair_of(ecef, frame) && ecef == prefab_ecef && frame == ecef);
    // an axis alone over the prefab's ecef, then the override cleared: the prefab's own pair
    JAGE_CHECK(set("ecef.2", j::Value(1000.0)) && pair_of(ecef, frame) && ecef != prefab_ecef && frame == ecef);
    JAGE_CHECK(f.s.apply(sc::cmd_clear_override(earth, "WorldOrigin/ecef.2")).ok && pair_of(ecef, frame) && ecef == prefab_ecef && frame == ecef);
    JAGE_CHECK(f.s.active()->doc->find(earth)->prefab->overrides.empty());

    // an entity inside the instance, named by its prefab id
    const sc::LocalId rig = f.add_lit_entity("Rig", 0, 0, 0, 1);
    JAGE_CHECK(run("entity.delete", {{"id", j::Value(earth.str())}}).ok);
    const sc::LocalId inner = f.add_lit_entity("Inner", 0, 0, 0, 1, rig);
    JAGE_CHECK(run("component.add", {{"id", j::Value(inner.str())}, {"type", j::Value("WorldOrigin")}, {"value", obj({{"ecef", vec(6378137.0, 0, 0)}})}}).ok);
    f.s.select({rig}, rig);
    JAGE_CHECK(run("prefab.create", {{"name", j::Value("Rig")}}).ok);
    sc::PrefabCache cache;
    const sc::Document* prefab = f.s.prefab_loader(cache)("prefabs/Rig");
    const sc::Entity* named = prefab != nullptr ? prefab->find_name("Inner") : nullptr;
    JAGE_CHECK(named != nullptr);
    if (named == nullptr) return;
    JAGE_CHECK(f.s.apply(sc::cmd_set_override(rig, named->id.str() + "/WorldOrigin/ecef.0", j::Value(6123456.0))).ok);
    JAGE_CHECK(pair_of(ecef, frame) && ecef.find("6123456") != std::string::npos && frame == ecef);
}

JAGE_TEST(prefabs, open_edit_live_propagate_and_return_to_scene) {
    PrefabProject f("pf-open");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    const sc::LocalId e1 = f.add_lit_entity("Torch", 1.0, 0.0, 0.0, 100.0);
    f.s.select({e1}, e1);
    const ed::CommandResult tcr = f.s.run("prefab.create", obj({{"name", j::Value("Torch")}})); JAGE_CHECK(tcr.ok); if (!tcr.ok) return;
    const ed::CommandResult i2r = f.s.run("prefab.instantiate", obj({{"name", j::Value("Torch2")}, {"path", j::Value("prefabs/Torch")}}));
    JAGE_CHECK(i2r.ok);
    const sc::LocalId e2 = created_id(i2r);
    // Override intensity on e2 so we verify overrides stay when the prefab edits.
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(e2.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(777.0)}})).ok);

    // Mirror main scene first.
    std::string err;
    JAGE_CHECK(ed::edit_mirror(f.s).sync(err));
    const std::uint64_t s1 = f.s.active()->doc->find(e1)->stable;
    const std::uint64_t s2 = f.s.active()->doc->find(e2)->stable;
    JAGE_CHECK(near(light_intensity_in_world(*ed::edit_mirror(f.s).world(), s1), 100.0));
    JAGE_CHECK(near(light_intensity_in_world(*ed::edit_mirror(f.s).world(), s2), 777.0));

    // Open prefab from e1, edit Light.intensity inside the prefab without saving yet, then return to main.
    f.s.select({e1}, e1);
    const ed::CommandResult open_r = f.s.run("prefab.open");
    JAGE_CHECK(open_r.ok);
    if (!open_r.ok) return;
    JAGE_CHECK(f.s.active()->name == "Torch" && f.s.active()->doc->is_prefab());
    const sc::LocalId proot = f.s.active()->doc->roots().front();
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(proot.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(250.0)}})).ok);

    // Return to main scene: selection is restored and EditMirror reflects live unsaved prefab edit while e2 keeps override.
    const ed::CommandResult back_r = f.s.run("prefab.back");
    JAGE_CHECK(back_r.ok);
    JAGE_CHECK(f.s.active()->name == "main" && f.s.primary() == e1);
    JAGE_CHECK(ed::edit_mirror(f.s).sync(err));
    JAGE_CHECK(near(light_intensity_in_world(*ed::edit_mirror(f.s).world(), s1), 250.0));
    JAGE_CHECK(near(light_intensity_in_world(*ed::edit_mirror(f.s).world(), s2), 777.0));
}

JAGE_TEST(prefabs, apply_and_undo_across_scene_and_prefab_files) {
    PrefabProject f("pf-apply");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    const sc::LocalId a = f.add_lit_entity("Beacon", 2.0, 0.0, 0.0, 80.0);
    f.s.select({a}, a);
    const ed::CommandResult bcr = f.s.run("prefab.create", obj({{"name", j::Value("Beacon")}})); JAGE_CHECK(bcr.ok); if (!bcr.ok) return;
    const sc::LocalId b = created_id(f.s.run("prefab.instantiate", obj({{"name", j::Value("BeaconB")}, {"path", j::Value("prefabs/Beacon")}})));
    const sc::LocalId c = created_id(f.s.run("prefab.instantiate", obj({{"name", j::Value("BeaconC")}, {"path", j::Value("prefabs/Beacon")}})));

    // Override intensity on a (will apply) and on c (must stay after a applies).
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(a.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(320.0)}})).ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(c.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(999.0)}})).ok);

    // Apply from a: clears a overrides, writes prefab, propagates to b, keeps c override.
    f.s.select({a}, a);
    const ed::CommandResult ar = f.s.run("prefab.apply");
    JAGE_CHECK(ar.ok);
    if (!ar.ok) return;
    JAGE_CHECK(f.s.active()->doc->find(a)->prefab->overrides.empty());

    std::string err;
    JAGE_CHECK(ed::edit_mirror(f.s).sync(err));
    const std::uint64_t sa = f.s.active()->doc->find(a)->stable;
    const std::uint64_t sb = f.s.active()->doc->find(b)->stable;
    const std::uint64_t sc_id = f.s.active()->doc->find(c)->stable;
    JAGE_CHECK(near(light_intensity_in_world(*ed::edit_mirror(f.s).world(), sa), 320.0));
    JAGE_CHECK(near(light_intensity_in_world(*ed::edit_mirror(f.s).world(), sb), 320.0));
    JAGE_CHECK(near(light_intensity_in_world(*ed::edit_mirror(f.s).world(), sc_id), 999.0));

    // Prefab on disk also holds 320.
    sc::Document on_disk;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(f.s.project()->load_document("Beacon", on_disk, issues, err));
    JAGE_CHECK(near(on_disk.find(on_disk.roots().front())->components.at("Light").find("intensity")->as_double(), 320.0));

    // One undo reverts BOTH instance a AND prefab on disk AND live b.
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(!f.s.active()->doc->find(a)->prefab->overrides.empty());
    JAGE_CHECK(f.s.project()->load_document("Beacon", on_disk, issues, err));
    JAGE_CHECK(near(on_disk.find(on_disk.roots().front())->components.at("Light").find("intensity")->as_double(), 80.0));
    JAGE_CHECK(ed::edit_mirror(f.s).sync(err));
    JAGE_CHECK(near(light_intensity_in_world(*ed::edit_mirror(f.s).world(), sa), 320.0));
    JAGE_CHECK(near(light_intensity_in_world(*ed::edit_mirror(f.s).world(), sb), 80.0));
    JAGE_CHECK(near(light_intensity_in_world(*ed::edit_mirror(f.s).world(), sc_id), 999.0));

    // One redo reapplies both.
    JAGE_CHECK(f.s.run("edit.redo").ok);
    JAGE_CHECK(f.s.active()->doc->find(a)->prefab->overrides.empty());
    JAGE_CHECK(ed::edit_mirror(f.s).sync(err));
    JAGE_CHECK(near(light_intensity_in_world(*ed::edit_mirror(f.s).world(), sb), 320.0));
}

// Bug: a field of a newer engine in a prefab was gone once an instance's value was applied to it.
JAGE_TEST(prefabs, an_apply_keeps_a_field_no_code_declares_and_an_open_scene_names_it_once) {
    PrefabProject f("pf-unknown-field");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    std::vector<sc::LocalId> lamps;
    for (int i = 0; i < 4; ++i) {
        lamps.push_back(f.add_lit_entity("Lamp " + std::to_string(i), i, 0.0, 0.0, 80.0));
        j::Value light = light_val(80.0);
        light.set("shimmer", j::Value(0.5));
        JAGE_CHECK(f.s.apply(sc::cmd_set_component(lamps.back(), "Light", std::move(light))).ok);
    }
    const sc::LocalId a = lamps[0];
    f.s.select({a}, a);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Lamp")}})).ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(a.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(320.0)}})).ok);
    f.s.select({a}, a);
    JAGE_CHECK(f.s.run("prefab.apply").ok && f.s.run("scene.save").ok);
    std::string err;
    std::vector<sc::Issue> issues;
    sc::Document prefab;
    JAGE_CHECK(f.s.project()->load_document("Lamp", prefab, issues, err) && prefab.roots().size() == 1);
    const j::Value& light = prefab.find(prefab.roots().front())->components.at("Light");
    JAGE_CHECK(near(light.find("intensity")->as_double(), 320.0) && light.find("shimmer") != nullptr && near(light.find("shimmer")->as_double(), 0.5));
    ed::Session again;
    again.autosave_enabled = false;
    JAGE_CHECK(again.open_project(f.dir.path(), err) && again.open_scene("main", err) != nullptr);
    std::vector<std::string> said;
    for (const ed::ConsoleEntry& e : again.console()) if (e.message.find("unknown field") != std::string::npos) said.push_back(e.message);
    for (const std::string& l : said) std::printf("    %s\n", l.c_str());
    JAGE_CHECK(said.size() == 1 && said[0].find("component Light field shimmer") != std::string::npos && said[0].ends_with("on this and 2 more objects"));
}

// Bug: Apply made a motor its prefab did not have from today's defaults, not from those the instance stood with.
JAGE_TEST(prefabs, an_apply_that_makes_a_motor_keeps_the_height_the_instance_had) {
    const auto applied = [](bool by_override) {
        PrefabProject f(by_override ? "pf-apply-motor" : "pf-apply-own-motor");
        JAGE_CHECK(f.ok);
        if (!f.ok) return -1.0;
        const sc::LocalId a = f.add_lit_entity("Walker", 0.0, 0.0, 0.0, 50.0);
        f.s.select({a}, a);
        JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Walker")}})).ok);
        JAGE_CHECK(f.s.apply(by_override ? sc::cmd_set_override(a, "CharacterMotor/run_speed", j::Value(5.0)) : sc::cmd_set_component(a, "CharacterMotor", obj({{"run_speed", j::Value(5.0)}}))).ok);
        f.s.select({a}, a);
        JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", j::Value(a.str())}, {"path", j::Value("CharacterMotor/run_speed")}})).ok);
        std::string err;
        std::vector<sc::Issue> issues;
        sc::Document prefab;
        JAGE_CHECK(f.s.project()->load_document("Walker", prefab, issues, err) && prefab.roots().size() == 1);
        const auto& parts = prefab.find(prefab.roots().front())->components;
        const auto motor = parts.find("CharacterMotor");
        JAGE_CHECK(motor != parts.end() && motor->second.find("height") != nullptr && near(motor->second.find("run_speed")->as_double(), 5.0));
        return motor != parts.end() && motor->second.find("height") != nullptr ? motor->second.find("height")->as_double() : -1.0;
    };
    const double old = applied(true), own = applied(false);
    std::printf("    height in the prefab: %.7f by an override, %.7f by a motor of the instance's own\n", old, own);
    JAGE_CHECK(std::fabs(old - 1.9063746) < 1e-6 && std::fabs(own - 1.73) < 1e-6);
}

JAGE_TEST(prefabs, a_struct_an_instance_sets_or_applies_keeps_what_its_type_does_not_declare) {
    PrefabProject f("pf-unknown-struct");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const sc::LocalId a = f.add_lit_entity("Dial", 0.0, 0.0, 0.0, 50.0);
    JAGE_CHECK(f.s.apply(sc::cmd_set_component(a, "PrefabDial", obj({{"part", obj({{"time", j::Value(1.0)}, {"tick", j::Value(7)}})}}))).ok);
    f.s.select({a}, a);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Dial")}})).ok);
    const auto held = [](const j::Value* part) { const j::Value* tick = part != nullptr ? part->find("tick") : nullptr; return tick != nullptr ? tick->as_int() : -1; };
    const auto in_file = [&] {
        std::string err;
        std::vector<sc::Issue> issues;
        sc::Document prefab;
        JAGE_CHECK(f.s.project()->load_document("Dial", prefab, issues, err) && prefab.roots().size() == 1);
        return prefab.roots().empty() ? j::Value() : prefab.find(prefab.roots().front())->components.at("PrefabDial");
    };
    // twice: the second one goes onto the override of the first
    for (const double time : {4.0, 5.0}) {
        JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(a.str())}, {"type", j::Value("PrefabDial")}, {"field", j::Value("part")}, {"value", obj({{"time", j::Value(time)}})}})).ok);
        const auto& overrides = f.s.active()->doc->find(a)->prefab->overrides;
        JAGE_CHECK(overrides.size() == 1 && held(&overrides.front().value) == 7);
    }
    JAGE_CHECK(f.s.run("prefab.apply").ok && near(in_file().find("part")->find("time")->as_double(), 5.0) && held(in_file().find("part")) == 7);
    // the instance's own component, written by code that does not know the field
    f.s.active()->doc->find(a)->components["PrefabDial"] = obj({{"part", obj({{"$v", j::Value(2)}, {"time", j::Value(6.0)}})}});
    f.s.select({a}, a);
    JAGE_CHECK(f.s.run("prefab.apply").ok && near(in_file().find("part")->find("time")->as_double(), 6.0) && held(in_file().find("part")) == 7);
}

// Bug: a struct given to property.set on a prefab instance was read as its type's first version.
JAGE_TEST(prefabs, a_struct_set_on_an_instance_is_an_override_of_its_types_current_version) {
    PrefabProject f("pf-version");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const sc::LocalId a = f.add_lit_entity("Dial", 0.0, 0.0, 0.0, 50.0);
    JAGE_CHECK(f.s.apply(sc::cmd_set_component(a, "PrefabDial", j::Value())).ok);
    f.s.select({a}, a);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Dial")}})).ok);
    const auto time = [&] {
        const auto& overrides = f.s.active()->doc->find(a)->prefab->overrides;
        const j::Value* held = overrides.size() == 1 && overrides[0].path == "PrefabDial/part" ? overrides[0].value.find("time") : nullptr;
        return held != nullptr ? held->as_double() : -1.0;
    };
    const auto set = [&](j::Value part) { return f.s.run("property.set", obj({{"id", j::Value(a.str())}, {"type", j::Value("PrefabDial")}, {"field", j::Value("part")}, {"value", std::move(part)}})).ok; };
    JAGE_CHECK(set(obj({{"time", j::Value(4.0)}})) && near(time(), 4.0));
    JAGE_CHECK(set(obj({{"$v", j::Value(1)}, {"time", j::Value(5.0)}})) && near(time(), 50.0));
    JAGE_CHECK(f.s.run("edit.undo").ok && near(time(), 4.0) && f.s.run("edit.redo").ok && near(time(), 50.0));
}

JAGE_TEST(prefabs, revert_field_component_and_all_with_undo) {
    PrefabProject f("pf-revert");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    const sc::LocalId a = f.add_lit_entity("Sconce", 7.0, 3.0, -1.0, 50.0);
    f.s.select({a}, a);
    const ed::CommandResult scr = f.s.run("prefab.create", obj({{"name", j::Value("Sconce")}})); JAGE_CHECK(scr.ok); if (!scr.ok) return;

    // Override two fields on Light and add an extra Enabled component.
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(a.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(200.0)}})).ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(a.str())}, {"type", j::Value("Light")}, {"field", j::Value("range")}, {"value", j::Value(35.0)}})).ok);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(a.str())}, {"type", j::Value("Enabled")}, {"value", obj({{"value", j::Value(false)}})}})).ok);
    JAGE_CHECK(f.s.active()->doc->find(a)->prefab->overrides.size() == 2);

    // Revert single field Light.intensity.
    JAGE_CHECK(f.s.run("prefab.revert", obj({{"id", j::Value(a.str())}, {"component", j::Value("Light")}, {"field", j::Value("intensity")}})).ok);
    JAGE_CHECK(f.s.active()->doc->find(a)->prefab->overrides.size() == 1);
    JAGE_CHECK(f.s.active()->doc->find(a)->prefab->overrides[0].path == "Light/range");
    JAGE_CHECK(f.s.run("edit.undo").ok && f.s.active()->doc->find(a)->prefab->overrides.size() == 2);
    JAGE_CHECK(f.s.run("edit.redo").ok && f.s.active()->doc->find(a)->prefab->overrides.size() == 1);

    // Revert single component Light.
    JAGE_CHECK(f.s.run("prefab.revert", obj({{"id", j::Value(a.str())}, {"component", j::Value("Light")}})).ok);
    JAGE_CHECK(f.s.active()->doc->find(a)->prefab->overrides.empty());
    JAGE_CHECK(f.s.active()->doc->find(a)->components.contains("Enabled"));

    // Revert all removes added Enabled component while preserving Transform placement (7, 3, -1).
    JAGE_CHECK(f.s.run("prefab.revert", obj({{"id", j::Value(a.str())}})).ok);
    const sc::Entity* e = f.s.active()->doc->find(a);
    JAGE_CHECK(!e->components.contains("Enabled") && e->components.contains("Transform"));
    JAGE_CHECK(near(e->components.at("Transform").find("position")->as_array()[0].as_double(), 7.0));
    JAGE_CHECK(f.s.run("edit.undo").ok && f.s.active()->doc->find(a)->components.contains("Enabled"));
}

JAGE_TEST(prefabs, unpack_one_level_and_complete_with_nested_and_variant) {
    PrefabProject f("pf-unpack");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    // Create inner prefab Door.
    const sc::LocalId d0 = f.add_lit_entity("Door", 0.0, 0.0, 0.0, 25.0);
    f.s.select({d0}, d0);
    const ed::CommandResult dcr = f.s.run("prefab.create", obj({{"name", j::Value("Door")}})); JAGE_CHECK(dcr.ok); if (!dcr.ok) return;

    // Create outer prefab House containing a nested Door instance.
    const sc::LocalId h0 = f.add_lit_entity("House", 4.0, 0.0, 0.0, 60.0);
    const sc::LocalId nested_door = created_id(f.s.run("prefab.instantiate", obj({{"name", j::Value("FrontDoor")}, {"path", j::Value("prefabs/Door")}, {"parent", j::Value(h0.str())}})));
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(nested_door.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(45.0)}})).ok);
    f.s.select({h0}, h0);
    const ed::CommandResult hcr = f.s.run("prefab.create", obj({{"name", j::Value("House")}})); JAGE_CHECK(hcr.ok); if (!hcr.ok) return;

    // Unpack one level: House becomes plain entity keeping its id/stable, FrontDoor stays a Door prefab instance!
    const std::uint64_t h0_stable = f.s.active()->doc->find(h0)->stable;
    JAGE_CHECK(f.s.run("prefab.unpack", obj({{"id", j::Value(h0.str())}, {"complete", j::Value(false)}})).ok);
    const sc::Entity* unpacked = f.s.active()->doc->find(h0);
    JAGE_CHECK(unpacked != nullptr && unpacked->prefab == nullptr && unpacked->stable == h0_stable);
    JAGE_CHECK(unpacked->children.size() == 1);
    const sc::Entity* child_door = f.s.active()->doc->find(unpacked->children[0]);
    JAGE_CHECK(child_door != nullptr && child_door->prefab != nullptr && child_door->prefab->path == "prefabs/Door");
    JAGE_CHECK(!child_door->prefab->overrides.empty());

    // One undo restores House as a prefab instance.
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(f.s.active()->doc->find(h0)->prefab != nullptr && f.s.active()->doc->find(h0)->prefab->path == "prefabs/House");

    // Unpack completely: zero prefab instances remain in the subtree.
    JAGE_CHECK(f.s.run("prefab.unpack", obj({{"id", j::Value(h0.str())}, {"complete", j::Value(true)}})).ok);
    const sc::Entity* full = f.s.active()->doc->find(h0);
    JAGE_CHECK(full != nullptr && full->prefab == nullptr && full->stable == h0_stable && full->children.size() == 1);
    const sc::Entity* full_door = f.s.active()->doc->find(full->children[0]);
    JAGE_CHECK(full_door != nullptr && full_door->prefab == nullptr && near(full_door->components.at("Light").find("intensity")->as_double(), 45.0));

    // Variant test: create DoorVariant from a Door instance with override, unpack 1 level -> becomes Door instance.
    const sc::LocalId v0 = created_id(f.s.run("prefab.instantiate", obj({{"name", j::Value("RedDoor")}, {"path", j::Value("prefabs/Door")}})));
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(v0.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(90.0)}})).ok);
    f.s.select({v0}, v0);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("DoorVariant")}})).ok);
    JAGE_CHECK(f.s.active()->doc->find(v0)->prefab->path == "prefabs/DoorVariant");
    JAGE_CHECK(f.s.run("prefab.unpack", obj({{"id", j::Value(v0.str())}, {"complete", j::Value(false)}})).ok);
    JAGE_CHECK(f.s.active()->doc->find(v0)->prefab != nullptr && f.s.active()->doc->find(v0)->prefab->path == "prefabs/Door");
    JAGE_CHECK(f.s.run("prefab.unpack", obj({{"id", j::Value(v0.str())}, {"complete", j::Value(true)}})).ok);
    JAGE_CHECK(f.s.active()->doc->find(v0)->prefab == nullptr && near(f.s.active()->doc->find(v0)->components.at("Light").find("intensity")->as_double(), 90.0));
}

JAGE_TEST(prefabs, select_instances_and_replace_with_undo) {
    PrefabProject f("pf-replace");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    const sc::LocalId a = f.add_lit_entity("PropA", 3.0, 1.0, 2.0, 30.0);
    const sc::LocalId b = f.add_lit_entity("PropB", 9.0, 0.0, 0.0, 90.0);
    f.s.select({a}, a);
    const ed::CommandResult pcr = f.s.run("prefab.create", obj({{"name", j::Value("PropA")}})); JAGE_CHECK(pcr.ok); if (!pcr.ok) return;
    f.s.select({b}, b);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("PropB")}})).ok);
    const sc::LocalId a2 = created_id(f.s.run("prefab.instantiate", obj({{"name", j::Value("PropA2")}, {"path", j::Value("prefabs/PropA")}})));

    // Select all instances of PropA.
    const ed::CommandResult sr = f.s.run("prefab.select-instances", obj({{"path", j::Value("prefabs/PropA")}}));
    JAGE_CHECK(sr.ok);
    if (!sr.ok) return;
    JAGE_CHECK(f.s.selection().size() == 2);
    JAGE_CHECK(std::ranges::find(f.s.selection(), a) != f.s.selection().end());
    JAGE_CHECK(std::ranges::find(f.s.selection(), a2) != f.s.selection().end());

    // Replace both PropA instances with PropB keeping ids, stable ids, and Transform.
    const std::uint64_t a_stable = f.s.active()->doc->find(a)->stable;
    const std::uint64_t a2_stable = f.s.active()->doc->find(a2)->stable;
    const ed::CommandResult rr = f.s.run("prefab.replace", obj({{"path", j::Value("prefabs/PropB")}}));
    JAGE_CHECK(rr.ok);
    if (!rr.ok) return;
    JAGE_CHECK(f.s.active()->doc->find(a)->prefab->path == "prefabs/PropB" && f.s.active()->doc->find(a)->stable == a_stable);
    JAGE_CHECK(f.s.active()->doc->find(a2)->prefab->path == "prefabs/PropB" && f.s.active()->doc->find(a2)->stable == a2_stable);
    JAGE_CHECK(near(f.s.active()->doc->find(a)->components.at("Transform").find("position")->as_array()[0].as_double(), 3.0));

    // One undo restores both PropA instances.
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(f.s.active()->doc->find(a)->prefab->path == "prefabs/PropA" && f.s.active()->doc->find(a2)->prefab->path == "prefabs/PropA");
}

JAGE_TEST(prefabs, external_references_resolve_after_apply_revert_and_unpack) {
    PrefabProject f("pf-refs");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    // Create prefab Rig with root + child Socket.
    const sc::LocalId root = f.add_lit_entity("Rig", 0.0, 0.0, 0.0, 40.0);
    const sc::LocalId child = f.add_lit_entity("Socket", 0.0, 1.0, 0.0, 15.0, root);
    JAGE_CHECK(child.valid());
    f.s.select({root}, root);
    const ed::CommandResult rcr = f.s.run("prefab.create", obj({{"name", j::Value("Rig")}})); JAGE_CHECK(rcr.ok); if (!rcr.ok) return;

    // Find child stable id inside prefab Rig to compute deterministic expanded child stable id.
    sc::PrefabCache cache;
    const sc::Document* rig_doc = f.s.prefab_loader(cache)("prefabs/Rig");
    JAGE_CHECK(rig_doc != nullptr && rig_doc->roots().size() == 1);
    if (rig_doc == nullptr) return;
    const sc::Entity* rig_root = rig_doc->find(rig_doc->roots()[0]);
    JAGE_CHECK(rig_root->children.size() == 1);
    const std::uint64_t child_prefab_stable = rig_doc->find(rig_root->children[0])->stable;
    const std::uint64_t inst_stable = f.s.active()->doc->find(root)->stable;
    const std::uint64_t expected_child_stable = sc::instance_stable_id(inst_stable, child_prefab_stable);

    // External entity holds a local EntityRef to root and a 16-hex stable ref to the expanded child!
    const sc::LocalId ext = f.add_lit_entity("Watcher", 5.0, 0.0, 0.0, 10.0);
    JAGE_CHECK(f.s.run("component.add", obj({
        {"id", j::Value(ext.str())},
        {"type", j::Value("Joint")},
        {"value", obj({{"body_a", j::Value(root.str())}, {"body_b", j::Value(sc::stable_ref_text(expected_child_stable))}})},
    })).ok);

    const auto check_refs_resolve = [&] {
        sc::PrefabCache c;
        sc::Document exp;
        std::vector<sc::Issue> iss;
        if (!sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(c), exp, iss, c)) return false;
        const sc::Entity* watcher = exp.find(ext);
        if (watcher == nullptr || !watcher->components.contains("Joint")) return false;
        const std::string ref_a = watcher->components.at("Joint").find("body_a")->as_string();
        const std::string ref_b = watcher->components.at("Joint").find("body_b")->as_string();
        const sc::LocalId a_id = sc::LocalId::parse(ref_a);
        if (!a_id.valid() || exp.find(a_id) == nullptr || exp.find(a_id)->stable != inst_stable) return false;
        std::uint64_t b_stable = 0;
        if (!sc::parse_stable_ref(ref_b, b_stable) || b_stable != expected_child_stable) return false;
        bool found_child = false;
        for (const sc::LocalId id : exp.all()) if (exp.find(id)->stable == b_stable) found_child = true;
        return found_child;
    };

    JAGE_CHECK(check_refs_resolve());

    // After apply:
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(root.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(111.0)}})).ok);
    JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", j::Value(root.str())}})).ok);
    JAGE_CHECK(check_refs_resolve());

    // After revert:
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(root.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(222.0)}})).ok);
    JAGE_CHECK(f.s.run("prefab.revert", obj({{"id", j::Value(root.str())}})).ok);
    JAGE_CHECK(check_refs_resolve());

    // After unpack (one level):
    JAGE_CHECK(f.s.run("prefab.unpack", obj({{"id", j::Value(root.str())}, {"complete", j::Value(false)}})).ok);
    JAGE_CHECK(check_refs_resolve());
    JAGE_CHECK(f.s.run("edit.undo").ok);

    // After unpack (complete):
    JAGE_CHECK(f.s.run("prefab.unpack", obj({{"id", j::Value(root.str())}, {"complete", j::Value(true)}})).ok);
    JAGE_CHECK(check_refs_resolve());
}

JAGE_TEST(prefabs, live_propagation_across_two_streamed_world_chunks) {
    if (!jage::test::require_native_backend("editor prefab streamed world")) return;

    jage::platform::ScopedTempDir dir("pf-world");
    std::string err;
    JAGE_CHECK(sc::Project::create(dir.path(), "pf-world", err));
    {
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(jage::platform::join(dir.path(), "scenes/main"), issues));
        for (int i = 0; i < 3; ++i) {
            sc::Entity& e = doc.create("Pillar" + std::to_string(i), {});
            e.components["Transform"] = transform_val(10.0 + i * 2.0, 0.0, 20.0);
            e.components["Light"] = light_val(30.0);
        }
        sc::Entity& far_marker = doc.create("Chunk1Anchor", {});
        far_marker.components["Transform"] = transform_val(90.0, 0.0, 20.0);
        JAGE_CHECK(doc.save(jage::platform::join(dir.path(), "scenes/main"), issues));
    }
    {
        sc::Project proj;
        JAGE_CHECK(proj.open(dir.path(), err));
        st::ConvertOptions o;
        o.scenes = {"main"};
        o.world = "w";
        o.cell = 64;
        o.grid_set = true;
        o.count_x = 2;
        o.count_z = 1;
        st::ConvertResult r;
        JAGE_CHECK(st::convert_to_world(proj, o, r, err) && r.units == 2);
    }

    {
        sc::Project proj;
        JAGE_CHECK(proj.open(dir.path(), err));
        if (proj.settings().type() != j::Type::Object) proj.settings() = j::Value(j::Object{});
        proj.settings().set("renderer", obj({{"scene_clipmap", j::Value("off")}}));
        JAGE_CHECK(proj.save(err));
    }
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir.path(), err));
    const ed::CommandResult wo = s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(50.0)}, {"y", j::Value(10.0)}, {"z", j::Value(20.0)}, {"activate", j::Value(2.0)}, {"load", j::Value(2.0)}}));
    if (!wo.ok) std::printf("    world.open: %s\n", wo.error.c_str());
    JAGE_CHECK(wo.ok);
    if (!wo.ok) return;

    ed::OpenDocument* c0 = s.load_scene("w/000_000", false, err);
    ed::OpenDocument* c1 = s.load_scene("w/001_000", true, err);
    JAGE_CHECK(c0 != nullptr && c1 != nullptr);
    if (c0 == nullptr || c1 == nullptr) return;

    // Turn the three placed objects in chunk 000_000 into prefab PillarGroup.
    s.set_active("w/000_000");
    std::vector<sc::LocalId> three;
    for (const sc::LocalId id : c0->doc->roots()) if (c0->doc->find(id)->name.starts_with("Pillar")) three.push_back(id);
    JAGE_CHECK(three.size() == 3);
    s.select(three, three.front());
    const ed::CommandResult gcr = s.run("prefab.create", obj({{"name", j::Value("PillarGroup")}}));
    JAGE_CHECK(gcr.ok);
    if (!gcr.ok) return;

    // Place 5 instances across the two chunks (2 in 000_000 + the created one = 3, and 2 in 001_000).
    std::vector<std::uint64_t> inst_stables;
    inst_stables.push_back(c0->doc->find(created_id(gcr))->stable);
    const auto place_in = [&](std::string_view chunk, std::string_view name, double x, double z) -> sc::LocalId {
        s.set_active(chunk);
        const ed::CommandResult r = s.run("prefab.instantiate", obj({{"name", j::Value(std::string(name))}, {"path", j::Value("prefabs/PillarGroup")}}));
        if (!r.ok) return {};
        const sc::LocalId id = created_id(r);
        (void)s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}, {"value", transform_val(x, 0.0, z)}}));
        inst_stables.push_back(s.document(chunk)->doc->find(id)->stable);
        return id;
    };
    const sc::LocalId i1 = place_in("w/000_000", "G2", 30.0, 20.0);
    const sc::LocalId i2 = place_in("w/000_000", "G3", 45.0, 20.0);
    const sc::LocalId i3 = place_in("w/001_000", "G4", 75.0, 20.0);
    const sc::LocalId i4 = place_in("w/001_000", "G5", 95.0, 20.0);
    JAGE_CHECK(i1.valid() && i2.valid() && i3.valid() && i4.valid() && inst_stables.size() == 5);

    // Find first child stable inside PillarGroup so we can check its baked Light intensity in all 5 instances.
    sc::PrefabCache cache;
    const sc::Document* pg = s.prefab_loader(cache)("prefabs/PillarGroup");
    JAGE_CHECK(pg != nullptr && !pg->roots().empty());
    if (pg == nullptr) return;
    const sc::Entity* pg_root = pg->find(pg->roots()[0]);
    JAGE_CHECK(pg_root->children.size() == 3);
    const sc::LocalId child0_id = pg_root->children[0];
    const std::uint64_t child0_prefab_stable = pg->find(child0_id)->stable;

    // Override child0 intensity on G5 in chunk 001_000 so we prove overrides stay across chunks!
    JAGE_CHECK(s.apply(sc::cmd_set_override(i4, child0_id.str() + "/Light/intensity", j::Value(555.0))).ok);

    JAGE_CHECK(ed::scene_view(s).hold_world(10.0));
    const jage::ecs::World* world = ed::scene_view(s).stream_world();
    JAGE_CHECK(world != nullptr);
    if (world == nullptr) return;
    for (std::size_t k = 0; k < 5; ++k) {
        const double got = light_intensity_in_world(*world, sc::instance_stable_id(inst_stables[k], child0_prefab_stable));
        JAGE_CHECK(near(got, k == 4 ? 555.0 : 30.0));
    }

    // Open prefab PillarGroup, change child0 Light.intensity to 180.0, return to chunk -> ALL 4 non-overridden across BOTH chunks show 180, G5 keeps 555!
    JAGE_CHECK(s.run("prefab.open", obj({{"path", j::Value("prefabs/PillarGroup")}})).ok);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(child0_id.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(180.0)}})).ok);
    JAGE_CHECK(s.run("prefab.back").ok);
    JAGE_CHECK(s.active()->name == "w/001_000");

    JAGE_CHECK(ed::scene_view(s).hold_world(10.0));
    world = ed::scene_view(s).stream_world();
    for (std::size_t k = 0; k < 5; ++k) {
        const double got = light_intensity_in_world(*world, sc::instance_stable_id(inst_stables[k], child0_prefab_stable));
        JAGE_CHECK(near(got, k == 4 ? 555.0 : 180.0));
    }
    // Save the prefab and the world, close and reopen with w/001_000 CLOSED, then apply from w/000_000 and verify BOTH chunks update & undo!
    JAGE_CHECK(s.run("scene.save-all").ok);
    JAGE_CHECK(s.run("world.close").ok);
    JAGE_CHECK(s.run("scene.close", obj({{"name", j::Value("PillarGroup")}})).ok);

    const ed::CommandResult wo2 = s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(50.0)}, {"y", j::Value(10.0)}, {"z", j::Value(20.0)}, {"activate", j::Value(2.0)}, {"load", j::Value(2.0)}}));
    JAGE_CHECK(wo2.ok);
    if (!wo2.ok) return;
    JAGE_CHECK(s.document("w/001_000") == nullptr);
    ed::OpenDocument* c0_re = s.load_scene("w/000_000", false, err);
    JAGE_CHECK(c0_re != nullptr);
    if (c0_re == nullptr) return;
    s.set_active("w/000_000");
    sc::LocalId inst_in_c0;
    for (const sc::LocalId id : c0_re->doc->roots()) if (c0_re->doc->find(id)->stable == inst_stables[0]) { inst_in_c0 = id; break; }
    JAGE_CHECK(inst_in_c0.valid());
    JAGE_CHECK(s.apply(sc::cmd_set_override(inst_in_c0, child0_id.str() + "/Light/intensity", j::Value(410.0))).ok);
    s.select({inst_in_c0}, inst_in_c0);
    JAGE_CHECK(s.run("prefab.apply").ok);
    JAGE_CHECK(ed::scene_view(s).hold_world(10.0));
    world = ed::scene_view(s).stream_world();
    JAGE_CHECK(world != nullptr);
    if (world == nullptr) return;
    for (std::size_t k = 0; k < 5; ++k) {
        const double got = light_intensity_in_world(*world, sc::instance_stable_id(inst_stables[k], child0_prefab_stable));
        JAGE_CHECK(near(got, k == 4 ? 555.0 : 410.0));
    }

    // One undo inside the streamed world reverts prefab.apply across BOTH open w/000_000 and closed w/001_000!
    JAGE_CHECK(s.run("edit.undo").ok);
    JAGE_CHECK(ed::scene_view(s).hold_world(10.0));
    world = ed::scene_view(s).stream_world();
    for (std::size_t k = 0; k < 5; ++k) {
        const double got = light_intensity_in_world(*world, sc::instance_stable_id(inst_stables[k], child0_prefab_stable));
        const double want = k == 0 ? 410.0 : (k == 4 ? 555.0 : 180.0);
        JAGE_CHECK(near(got, want));
    }

    JAGE_CHECK(s.run("world.close", obj({{"discard", j::Value(true)}})).ok);
}

JAGE_TEST(prefabs, mcp_tools_expose_every_prefab_command) {
    ed::Session s;
    ed::McpServer mcp(s);
    const std::string reply = mcp.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
    for (const char* name : {"prefab.create", "prefab.open", "prefab.back", "prefab.apply", "prefab.revert", "prefab.unpack", "prefab.select-instances", "prefab.replace", "prefab.instantiate"}) {
        JAGE_CHECK(reply.find(name) != std::string::npos);
    }
}

JAGE_TEST(prefabs, entity_menu_rows_refusals_and_picker_asks) {
    PrefabProject f("pf-menus");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    const ed::CommandChoice run = [&f](std::string_view cmd, const j::Value& params) { (void)f.s.run(cmd, params); };
    const auto find_row = [&](const std::vector<jage::ui::MenuItem>& items, std::string_view name) {
        for (const jage::ui::MenuItem& m : items) if (m.name == name) return m;
        return jage::ui::MenuItem{};
    };
    const auto prefab_sub = [&] {
        const std::vector<jage::ui::MenuItem> ent = ed::menu_items(f.s, ed::DockLayout{}, "Entity", run);
        for (const jage::ui::MenuItem& m : ent) if (m.text == "Prefab") return m.items;
        return std::vector<jage::ui::MenuItem>{};
    };

    const std::vector<jage::ui::MenuItem> empty_sub = prefab_sub();
    JAGE_CHECK(!empty_sub.empty());
    if (empty_sub.empty()) return;
    JAGE_CHECK(!find_row(empty_sub, "prefab.create").enabled);
    JAGE_CHECK(!find_row(empty_sub, "prefab.apply").enabled);
    JAGE_CHECK(!find_row(empty_sub, "prefab.revert").enabled);
    JAGE_CHECK(!find_row(empty_sub, "prefab.back").enabled);
    JAGE_CHECK(ed::command_ask("prefab.create") != nullptr && ed::command_ask("prefab.create")->kind == ed::AskKind::Text);
    JAGE_CHECK(ed::command_ask("prefab.open") != nullptr && ed::command_ask("prefab.open")->kind == ed::AskKind::List);
    JAGE_CHECK(ed::command_ask("prefab.replace") != nullptr && ed::command_ask("prefab.replace")->kind == ed::AskKind::List);

    const sc::LocalId e = f.add_lit_entity("Crate", 0.0, 0.0, 0.0, 20.0);
    f.s.select({e}, e);
    const std::vector<jage::ui::MenuItem> plain_sub = prefab_sub();
    JAGE_CHECK(find_row(plain_sub, "prefab.create").enabled);
    JAGE_CHECK(!find_row(plain_sub, "prefab.apply").enabled);

    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Crate")}})).ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(e.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(99.0)}})).ok);
    const std::vector<jage::ui::MenuItem> inst_sub = prefab_sub();
    JAGE_CHECK(find_row(inst_sub, "prefab.open").enabled);
    JAGE_CHECK(find_row(inst_sub, "prefab.apply").enabled);
    JAGE_CHECK(find_row(inst_sub, "prefab.revert").enabled);
    JAGE_CHECK(find_row(inst_sub, "prefab.select-instances").enabled);
    JAGE_CHECK(find_row(inst_sub, "prefab.replace").enabled);

    // Hierarchy context menu exposes prefab actions matching the entity.
    const std::vector<jage::ui::MenuItem> ctx = ed::prefab_hierarchy_menu_items(f.s, e, run);
    JAGE_CHECK(find_row(ctx, "prefab.create").enabled);
    JAGE_CHECK(find_row(ctx, "prefab.open").enabled);
    JAGE_CHECK(find_row(ctx, "prefab.apply").enabled);
    JAGE_CHECK(find_row(ctx, "prefab.revert").enabled);
    JAGE_CHECK(find_row(ctx, "prefab.select-instances").enabled);
    JAGE_CHECK(find_row(ctx, "prefab.replace").enabled);
}

namespace {

std::map<std::string, std::string> project_file_hashes(const std::string& root) {
    std::map<std::string, std::string> out;
    std::function<void(const std::string&, const std::string&)> walk = [&](const std::string& dir, const std::string& rel) {
        std::vector<jage::platform::FileInfo> entries;
        if (!jage::platform::list_directory(dir, entries)) return;
        for (const auto& e : entries) {
            if (e.name == ".jage" || e.name == "cache" || e.name == "command.log") continue;
            const std::string child_full = dir + "/" + e.name;
            const std::string child_rel = rel.empty() ? e.name : rel + "/" + e.name;
            if (e.directory) { walk(child_full, child_rel); continue; }
            std::vector<std::uint8_t> bytes;
            if (jage::platform::read_file(child_full, bytes)) {
                out[child_rel] = jage::core::sha256(bytes).hex();
            }
        }
    };
    walk(root, "");
    return out;
}

j::Value affine_translation(double x, double y, double z) {
    return obj({{"matrix", j::Value(j::Array{
        j::Value(1.0), j::Value(0.0), j::Value(0.0),
        j::Value(0.0), j::Value(1.0), j::Value(0.0),
        j::Value(0.0), j::Value(0.0), j::Value(1.0),
        j::Value(x), j::Value(y), j::Value(z),
    })}});
}

j::Value world_pos_val(double x, double y, double z) {
    return obj({
        {"ecef", vec3(x, y, z)},
        {"rotation", j::Value(j::Array{j::Value(0.0), j::Value(0.0), j::Value(0.0), j::Value(1.0)})},
    });
}

}  // namespace

JAGE_TEST(prefabs, must_01_create_undo_preserves_edited_saved_or_referenced_prefab) {
    // (a) Edited prefab is kept on undo and redo does not overwrite it with the initial snapshot.
    {
        PrefabProject f("pf-m01a");
        JAGE_CHECK(f.ok);
        if (!f.ok) return;
        const sc::LocalId lamp = f.add_lit_entity("Lamp", 1.0, 0.0, 0.0, 50.0);
        f.s.select({lamp}, lamp);
        JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Lamp")}})).ok);
        JAGE_CHECK(f.s.run("prefab.open", obj({{"path", j::Value("prefabs/Lamp")}})).ok);
        const sc::LocalId proot = f.s.active()->doc->roots().front();
        JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(proot.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(99.0)}})).ok);
        JAGE_CHECK(f.s.run("scene.save").ok);
        JAGE_CHECK(f.s.run("prefab.back").ok);

        const std::size_t logs_before = f.s.console().size();
        JAGE_CHECK(f.s.run("edit.undo").ok);
        JAGE_CHECK(f.s.active()->doc->find(lamp)->prefab == nullptr);
        JAGE_CHECK(f.s.project()->document("Lamp") != nullptr);
        bool warned = false;
        for (std::size_t i = logs_before; i < f.s.console().size(); ++i)
            if (f.s.console()[i].message.find("Lamp") != std::string::npos) warned = true;
        JAGE_CHECK(warned);

        sc::Document on_disk;
        std::vector<sc::Issue> iss;
        std::string err;
        JAGE_CHECK(f.s.project()->load_document("Lamp", on_disk, iss, err));
        if (!on_disk.roots().empty()) {
            const sc::Entity* r = on_disk.find(on_disk.roots().front());
            JAGE_CHECK(r != nullptr && r->components.contains("Light") && near(r->components.at("Light").find("intensity")->as_double(), 99.0));
        }
        // Redo must restore the instance without overwriting the edited prefab back to 50.
        JAGE_CHECK(f.s.run("edit.redo").ok);
        JAGE_CHECK(f.s.active()->doc->find(lamp)->prefab != nullptr);
        sc::Document after_redo;
        JAGE_CHECK(f.s.project()->load_document("Lamp", after_redo, iss, err));
        if (!after_redo.roots().empty()) {
            const sc::Entity* r = after_redo.find(after_redo.roots().front());
            JAGE_CHECK(r != nullptr && r->components.contains("Light") && near(r->components.at("Light").find("intensity")->as_double(), 99.0));
        }
    }
    // (b) Saved scene referencing the prefab keeps the prefab on disk after undo until the scene without it is saved.
    {
        PrefabProject f("pf-m01b");
        JAGE_CHECK(f.ok);
        if (!f.ok) return;
        const sc::LocalId torch = f.add_lit_entity("Torch", 2.0, 0.0, 0.0, 60.0);
        f.s.select({torch}, torch);
        JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Torch")}})).ok);
        JAGE_CHECK(f.s.run("scene.save").ok);
        JAGE_CHECK(f.s.run("edit.undo").ok);

        ed::Session reopened;
        std::string err;
        JAGE_CHECK(reopened.open_project(f.dir.path(), err));
        JAGE_CHECK(reopened.project()->document("Torch") != nullptr);
        JAGE_CHECK(reopened.open_scene("main", err) != nullptr);
        sc::PrefabCache cache;
        sc::Document exp;
        std::vector<sc::Issue> iss;
        JAGE_CHECK(sc::expand_prefabs(*reopened.active()->doc, reopened.prefab_loader(cache), exp, iss, cache));
        JAGE_CHECK(iss.empty());
    }
    // (c) Another saved scene referencing the prefab keeps it on undo in scene A.
    {
        PrefabProject f("pf-m01c");
        JAGE_CHECK(f.ok);
        if (!f.ok) return;
        const sc::LocalId pillar = f.add_lit_entity("Pillar", 0.0, 0.0, 0.0, 30.0);
        f.s.select({pillar}, pillar);
        JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Pillar")}})).ok);
        std::string err;
        JAGE_CHECK(f.s.create_scene("scene_b", false, err) != nullptr);
        JAGE_CHECK(f.s.run("prefab.instantiate", obj({{"name", j::Value("PillarB")}, {"path", j::Value("prefabs/Pillar")}})).ok);
        JAGE_CHECK(f.s.run("scene.save").ok);
        f.s.set_active("main");
        JAGE_CHECK(f.s.run("edit.undo").ok);
        JAGE_CHECK(f.s.project()->document("Pillar") != nullptr);
        f.s.set_active("scene_b");
        sc::PrefabCache cache;
        sc::Document exp;
        std::vector<sc::Issue> iss;
        JAGE_CHECK(sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache), exp, iss, cache));
        JAGE_CHECK(iss.empty());
    }
    // (d) Bug: a scene whose objects could not be read to their end passed for one without the prefab, and the undo removed the prefab.
    {
        PrefabProject f("pf-m01d");
        JAGE_CHECK(f.ok);
        if (!f.ok) return;
        std::string err;
        JAGE_CHECK(f.s.run("scene.save").ok && f.s.create_scene("scene_b", false, err) != nullptr);
        (void)f.add_lit_entity("LampB", 0.0, 0.0, 0.0, 30.0);
        JAGE_CHECK(f.s.run("scene.save").ok);
        f.s.set_active("main");
        const sc::LocalId arch = f.add_lit_entity("Arch", 0.0, 0.0, 0.0, 30.0);
        f.s.select({arch}, arch);
        JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Arch")}})).ok);
        jage::platform::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/scene_b/objects"); });
        const bool undone = f.s.run("edit.undo").ok;
        jage::platform::detail::set_listing_fault(nullptr);
        JAGE_CHECK(undone && f.s.project()->document("Arch") != nullptr && jage::platform::exists(f.dir.path() + "/prefabs/Arch/scene.json"));
    }
}

JAGE_TEST(prefabs, must_02_create_refuses_foreign_case_and_nested_folder_collisions) {
    PrefabProject f("pf-m02");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    // (a) Unregistered non-empty folder on disk.
    const std::string foreign_dir = f.dir.path() + "/prefabs/Crate";
    const std::string foreign_file = foreign_dir + "/notes.txt";
    JAGE_CHECK(jage::platform::create_directories(foreign_dir));
    JAGE_CHECK(jage::platform::write_text(foreign_file, "keep me"));
    const sc::LocalId e1 = f.add_lit_entity("Crate", 0.0, 0.0, 0.0, 20.0);
    f.s.select({e1}, e1);
    const ed::CommandResult r_foreign = f.s.run("prefab.create", obj({{"name", j::Value("Crate")}}));
    JAGE_CHECK(!r_foreign.ok);
    std::string note;
    JAGE_CHECK(jage::platform::read_text(foreign_file, note) && note == "keep me");

    // (b) Case-only collision with a registered prefab.
    const sc::LocalId e2 = f.add_lit_entity("Lamp", 1.0, 0.0, 0.0, 25.0);
    f.s.select({e2}, e2);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Lamp")}})).ok);
    const sc::LocalId e3 = f.add_lit_entity("LampLower", 2.0, 0.0, 0.0, 35.0);
    f.s.select({e3}, e3);
    const ed::CommandResult r_case = f.s.run("prefab.create", obj({{"name", j::Value("lamp")}}));
    JAGE_CHECK(!r_case.ok);
    JAGE_CHECK(f.s.project()->document("Lamp") != nullptr);

    // (c) Ancestor folder collision ("props/crate" registered, creating "props").
    const sc::LocalId e4 = f.add_lit_entity("PropCrate", 3.0, 0.0, 0.0, 40.0);
    f.s.select({e4}, e4);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("props/crate")}})).ok);
    const sc::LocalId e5 = f.add_lit_entity("PropsParent", 4.0, 0.0, 0.0, 45.0);
    f.s.select({e5}, e5);
    const ed::CommandResult r_parent = f.s.run("prefab.create", obj({{"name", j::Value("props")}}));
    JAGE_CHECK(!r_parent.ok);
    JAGE_CHECK(f.s.project()->document("props/crate") != nullptr);
}

JAGE_TEST(prefabs, must_03_apply_and_undo_preserve_newer_and_unsaved_prefab_work) {
    PrefabProject f("pf-m03");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    const sc::LocalId lamp = f.add_lit_entity("Lantern", 0.0, 0.0, 0.0, 50.0);
    f.s.select({lamp}, lamp);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Lantern")}})).ok);

    // (a) Apply in scene A, then edit and save prefab, then undo apply in scene A: later prefab edit survives.
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(lamp.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(200.0)}})).ok);
    JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", j::Value(lamp.str())}})).ok);
    JAGE_CHECK(f.s.run("prefab.open", obj({{"path", j::Value("prefabs/Lantern")}})).ok);
    const sc::LocalId proot = f.s.active()->doc->roots().front();
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(proot.str())}, {"type", j::Value("Light")}, {"field", j::Value("range")}, {"value", j::Value(25.0)}})).ok);
    JAGE_CHECK(f.s.run("scene.save").ok);
    JAGE_CHECK(f.s.run("prefab.back").ok);

    JAGE_CHECK(f.s.run("edit.undo").ok);
    sc::Document on_disk;
    std::vector<sc::Issue> iss;
    std::string err;
    JAGE_CHECK(f.s.project()->load_document("Lantern", on_disk, iss, err));
    JAGE_CHECK(!on_disk.roots().empty() && near(on_disk.find(on_disk.roots().front())->components.at("Light").find("range")->as_double(), 25.0));
    if (ed::OpenDocument* open_pf = f.s.document("Lantern")) {
        JAGE_CHECK(open_pf->undo->undo_count() >= 1);
    }

    // (b) Scene A applies intensity, scene B applies range, undo in A preserves B range.
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(lamp.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(300.0)}})).ok);
    JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", j::Value(lamp.str())}})).ok);
    JAGE_CHECK(f.s.create_scene("scene_b", false, err) != nullptr);
    const ed::CommandResult inst_b = f.s.run("prefab.instantiate", obj({{"name", j::Value("LanternB")}, {"path", j::Value("prefabs/Lantern")}}));
    JAGE_CHECK(inst_b.ok);
    const sc::LocalId id_b = created_id(inst_b);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(id_b.str())}, {"type", j::Value("Light")}, {"field", j::Value("range")}, {"value", j::Value(40.0)}})).ok);
    JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", j::Value(id_b.str())}})).ok);
    f.s.set_active("main");
    JAGE_CHECK(f.s.run("edit.undo").ok);
    sc::Document after_ab;
    JAGE_CHECK(f.s.project()->load_document("Lantern", after_ab, iss, err));
    JAGE_CHECK(!after_ab.roots().empty() && near(after_ab.find(after_ab.roots().front())->components.at("Light").find("range")->as_double(), 40.0));

    // (c) Open prefab with unsaved edits refuses apply without writing unsaved edits or dropping undo history.
    JAGE_CHECK(f.s.run("prefab.open", obj({{"path", j::Value("prefabs/Lantern")}})).ok);
    const std::size_t pf_undo_before = f.s.active()->undo->undo_count();
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(proot.str())}, {"type", j::Value("Light")}, {"field", j::Value("range")}, {"value", j::Value(77.0)}})).ok);
    JAGE_CHECK(f.s.active()->dirty);
    JAGE_CHECK(f.s.run("prefab.back").ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(lamp.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(400.0)}})).ok);
    const ed::CommandResult r_dirty = f.s.run("prefab.apply", obj({{"id", j::Value(lamp.str())}}));
    JAGE_CHECK(!r_dirty.ok);
    ed::OpenDocument* open_pf = f.s.document("Lantern");
    JAGE_CHECK(open_pf != nullptr && open_pf->dirty && open_pf->undo->undo_count() == pf_undo_before + 1);
    sc::Document disk_still_clean;
    JAGE_CHECK(f.s.project()->load_document("Lantern", disk_still_clean, iss, err));
    JAGE_CHECK(!disk_still_clean.roots().empty() && !near(disk_still_clean.find(disk_still_clean.roots().front())->components.at("Light").find("range")->as_double(), 77.0));
}

JAGE_TEST(prefabs, must_04_play_mode_refuses_prefab_writes_and_allows_inherited_property_set) {
    PrefabProject f("pf-m04");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    const sc::LocalId lamp = f.add_lit_entity("Lamp", 0.0, 0.0, 0.0, 50.0);
    f.s.select({lamp}, lamp);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Lamp")}})).ok);
    const ed::CommandResult lamp2_r = f.s.run("prefab.instantiate", obj({{"name", j::Value("Lamp2")}, {"path", j::Value("prefabs/Lamp")}}));
    JAGE_CHECK(lamp2_r.ok);
    const sc::LocalId lamp2 = created_id(lamp2_r);
    // Give lamp2 an own component change so apply would actually write if not refused.
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(lamp2.str())}, {"type", j::Value("Light")}, {"value", light_val(77.0)}})).ok);
    const sc::LocalId box = f.add_lit_entity("Box", 3.0, 0.0, 0.0, 10.0);

    JAGE_CHECK(f.s.run("play.start").ok);
    JAGE_CHECK(f.s.playing());

    // (d) property.set on an inherited component works in Play Mode on the expanded play document.
    const ed::CommandResult r_prop = f.s.run("property.set", obj({{"id", j::Value(lamp.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(123.0)}}));
    JAGE_CHECK(r_prop.ok);

    // (a) prefab.create refused in Play Mode and writes no prefab.
    f.s.select({box}, box);
    JAGE_CHECK(!f.s.run("prefab.create", obj({{"name", j::Value("Box")}})).ok);
    JAGE_CHECK(f.s.project()->document("Box") == nullptr);
    JAGE_CHECK(!jage::platform::exists(f.dir.path() + "/prefabs/Box"));

    // (b) prefab.apply refused in Play Mode and writes no prefab.
    f.s.select({lamp2}, lamp2);
    JAGE_CHECK(!f.s.run("prefab.apply", obj({{"id", j::Value(lamp2.str())}})).ok);
    sc::Document lamp_disk;
    std::vector<sc::Issue> iss;
    std::string err;
    JAGE_CHECK(f.s.project()->load_document("Lamp", lamp_disk, iss, err));
    JAGE_CHECK(!lamp_disk.roots().empty() && near(lamp_disk.find(lamp_disk.roots().front())->components.at("Light").find("intensity")->as_double(), 50.0));

    // (c) prefab.open refused in Play Mode.
    JAGE_CHECK(!f.s.run("prefab.open", obj({{"path", j::Value("prefabs/Lamp")}})).ok);
    JAGE_CHECK(!ed::prefab_command_refusal(f.s, "prefab.create").empty());
    JAGE_CHECK(!ed::prefab_command_refusal(f.s, "prefab.apply").empty());

    JAGE_CHECK(f.s.run("play.stop").ok);
}

JAGE_TEST(prefabs, must_05_entity_references_in_create_and_apply) {
    PrefabProject f("pf-m05");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    // (a) Out-of-selection ref: Anchor is created first so its id collides with a fresh prefab first id.
    const sc::LocalId anchor = f.add_lit_entity("Anchor", 0.0, 5.0, 0.0, 10.0);
    const sc::LocalId pend = f.add_lit_entity("Pendulum", 0.0, 2.0, 0.0, 20.0);
    JAGE_CHECK(f.s.run("component.add", obj({
        {"id", j::Value(pend.str())},
        {"type", j::Value("Joint")},
        {"value", obj({{"body_a", j::Value(pend.str())}, {"body_b", j::Value(anchor.str())}})},
    })).ok);
    f.s.select({pend}, pend);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Pendulum")}})).ok);
    {
        sc::PrefabCache cache;
        const sc::Document* pdoc = f.s.prefab_loader(cache)("prefabs/Pendulum");
        JAGE_CHECK(pdoc != nullptr && !pdoc->roots().empty());
        if (pdoc != nullptr && !pdoc->roots().empty()) {
            const sc::Entity* pr = pdoc->find(pdoc->roots().front());
            JAGE_CHECK(pr->components.contains("Joint"));
            if (pr->components.contains("Joint")) {
                JAGE_CHECK(pr->components.at("Joint").find("body_a")->as_string() == pr->id.str());
                JAGE_CHECK(pr->components.at("Joint").find("body_b")->as_string().empty());
            }
        }
        const ed::CommandResult inst2 = f.s.run("prefab.instantiate", obj({{"name", j::Value("Pendulum2")}, {"path", j::Value("prefabs/Pendulum")}}));
        JAGE_CHECK(inst2.ok);
        const sc::LocalId pend2 = created_id(inst2);
        sc::Document exp;
        std::vector<sc::Issue> iss;
        JAGE_CHECK(sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache), exp, iss, cache));
        JAGE_CHECK(exp.find(pend)->components.at("Joint").find("body_b")->as_string() == anchor.str());
        JAGE_CHECK(exp.find(pend2)->components.at("Joint").find("body_b")->as_string().empty());
    }

    // (b) Into-selection ref: external entity pointing at a child of the selected object and at one root of a multi-selection.
    const sc::LocalId frame = f.add_lit_entity("Frame", 4.0, 0.0, 0.0, 30.0);
    const sc::LocalId knob = f.add_lit_entity("Knob", 0.0, 1.0, 0.0, 15.0, frame);
    const sc::LocalId watcher = f.add_lit_entity("Watcher", 6.0, 0.0, 0.0, 5.0);
    JAGE_CHECK(f.s.run("component.add", obj({
        {"id", j::Value(watcher.str())},
        {"type", j::Value("Joint")},
        {"value", obj({{"body_a", j::Value(watcher.str())}, {"body_b", j::Value(knob.str())}})},
    })).ok);
    f.s.select({frame}, frame);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Frame")}})).ok);
    {
        sc::PrefabCache cache;
        const sc::Document* fdoc = f.s.prefab_loader(cache)("prefabs/Frame");
        JAGE_CHECK(fdoc != nullptr && !fdoc->roots().empty());
        const sc::Entity* froot = fdoc->find(fdoc->roots().front());
        JAGE_CHECK(froot != nullptr && froot->children.size() == 1);
        const std::uint64_t expected_knob = sc::instance_stable_id(f.s.active()->doc->find(frame)->stable, fdoc->find(froot->children[0])->stable);
        const std::string rewritten = f.s.active()->doc->find(watcher)->components.at("Joint").find("body_b")->as_string();
        JAGE_CHECK(rewritten == sc::stable_ref_text(expected_knob));
    }

    const sc::LocalId part_a = f.add_lit_entity("PartA", 10.0, 0.0, 0.0, 10.0);
    const sc::LocalId part_b = f.add_lit_entity("PartB", 12.0, 0.0, 0.0, 10.0);
    const sc::LocalId watcher2 = f.add_lit_entity("Watcher2", 14.0, 0.0, 0.0, 5.0);
    JAGE_CHECK(f.s.run("component.add", obj({
        {"id", j::Value(watcher2.str())},
        {"type", j::Value("Joint")},
        {"value", obj({{"body_a", j::Value(watcher2.str())}, {"body_b", j::Value(part_b.str())}})},
    })).ok);
    f.s.select({part_a, part_b}, part_a);
    const ed::CommandResult rgrp = f.s.run("prefab.create", obj({{"name", j::Value("PairParts")}}));
    JAGE_CHECK(rgrp.ok);
    {
        const sc::LocalId grp_id = created_id(rgrp);
        sc::PrefabCache cache;
        sc::Document exp;
        std::vector<sc::Issue> iss;
        JAGE_CHECK(sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache), exp, iss, cache));
        const std::string ref_b = exp.find(watcher2)->components.at("Joint").find("body_b")->as_string();
        std::uint64_t stable_b = 0;
        JAGE_CHECK(sc::parse_stable_ref(ref_b, stable_b));
        bool resolved = false;
        for (const sc::LocalId id : exp.all()) if (exp.find(id)->stable == stable_b && exp.find(id)->name == "PartB") resolved = true;
        JAGE_CHECK(resolved && f.s.active()->doc->find(grp_id) != nullptr);
    }

    // (c) Nested instance override holding EntityRef remapped in prefab.create.
    const sc::LocalId sub = f.add_lit_entity("Sub", 0.0, 0.0, 0.0, 10.0);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(sub.str())}, {"type", j::Value("Joint")}, {"value", obj({})}})).ok);
    f.s.select({sub}, sub);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Sub")}})).ok);
    const sc::LocalId holder = f.add_lit_entity("Holder", 0.0, 0.0, 0.0, 10.0);
    const sc::LocalId target = f.add_lit_entity("Target", 1.0, 0.0, 0.0, 10.0, holder);
    const ed::CommandResult sub_inst_r = f.s.run("prefab.instantiate", obj({{"name", j::Value("SubInst")}, {"path", j::Value("prefabs/Sub")}, {"parent", j::Value(holder.str())}}));
    JAGE_CHECK(sub_inst_r.ok);
    const sc::LocalId sub_inst = created_id(sub_inst_r);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(sub_inst.str())}, {"type", j::Value("Joint")}, {"field", j::Value("body_b")}, {"value", j::Value(target.str())}})).ok);
    f.s.select({holder}, holder);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Holder")}})).ok);
    {
        sc::PrefabCache cache;
        const sc::Document* hdoc = f.s.prefab_loader(cache)("prefabs/Holder");
        JAGE_CHECK(hdoc != nullptr && !hdoc->roots().empty());
        sc::LocalId target_in_pf, sub_in_pf;
        for (const sc::LocalId id : hdoc->all()) {
            if (hdoc->find(id)->name == "Target") target_in_pf = id;
            if (hdoc->find(id)->name == "SubInst") sub_in_pf = id;
        }
        JAGE_CHECK(target_in_pf.valid() && sub_in_pf.valid() && hdoc->find(sub_in_pf)->prefab != nullptr);
        std::string mapped_ref;
        for (const sc::Override& ov : hdoc->find(sub_in_pf)->prefab->overrides)
            if (ov.path == "Joint/body_b") mapped_ref = ov.value.as_string();
        JAGE_CHECK(mapped_ref == target_in_pf.str());
    }

    // (d) prefab.apply remaps internal refs back to prefab ids and never writes external scene ids into the prefab.
    JAGE_CHECK(f.s.run("component.add", obj({
        {"id", j::Value(frame.str())},
        {"type", j::Value("Joint")},
        {"value", obj({{"body_a", j::Value(frame.str())}, {"body_b", j::Value(anchor.str())}})},
    })).ok);
    const ed::CommandResult apply_ext = f.s.run("prefab.apply", obj({{"id", j::Value(frame.str())}}));
    sc::PrefabCache cache_d;
    const sc::Document* fdoc_after = f.s.prefab_loader(cache_d)("prefabs/Frame");
    const sc::Entity* froot_after = fdoc_after != nullptr && !fdoc_after->roots().empty() ? fdoc_after->find(fdoc_after->roots().front()) : nullptr;
    if (apply_ext.ok) {
        JAGE_CHECK(froot_after != nullptr && froot_after->components.contains("Joint"));
        if (froot_after != nullptr && froot_after->components.contains("Joint")) {
            JAGE_CHECK(froot_after->components.at("Joint").find("body_a")->as_string() == froot_after->id.str());
            JAGE_CHECK(froot_after->components.at("Joint").find("body_b")->as_string().empty());
        }
    } else {
        JAGE_CHECK(froot_after != nullptr && !froot_after->components.contains("Joint"));
    }
}

JAGE_TEST(prefabs, must_06_one_level_unpack_rewrites_nested_and_variant_stable_refs) {
    PrefabProject f("pf-m06");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    // Build Door -> Handle.
    const sc::LocalId door = f.add_lit_entity("Door", 0.0, 0.0, 0.0, 20.0);
    const sc::LocalId handle = f.add_lit_entity("Handle", 0.5, 1.0, 0.0, 5.0, door);
    JAGE_CHECK(handle.valid());
    f.s.select({door}, door);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Door")}})).ok);

    // Nested prefab House holding an instance of Door.
    const sc::LocalId house = f.add_lit_entity("House", 0.0, 0.0, 0.0, 10.0);
    const ed::CommandResult hdoor_r = f.s.run("prefab.instantiate", obj({{"name", j::Value("FrontDoor")}, {"path", j::Value("prefabs/Door")}, {"parent", j::Value(house.str())}}));
    JAGE_CHECK(hdoor_r.ok);
    f.s.select({house}, house);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("House")}})).ok);

    // Variant RedDoor whose root is an instance of Door.
    const ed::CommandResult rd_r = f.s.run("prefab.instantiate", obj({{"name", j::Value("RedDoor")}, {"path", j::Value("prefabs/Door")}}));
    JAGE_CHECK(rd_r.ok);
    const sc::LocalId red_door_inst = created_id(rd_r);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(red_door_inst.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(88.0)}})).ok);
    f.s.select({red_door_inst}, red_door_inst);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("RedDoor")}})).ok);

    auto find_handle_stable = [&](sc::LocalId root_inst) -> std::uint64_t {
        sc::PrefabCache cache;
        sc::Document exp;
        std::vector<sc::Issue> iss;
        if (!sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache), exp, iss, cache)) return 0;
        for (const sc::LocalId id : exp.all()) {
            const sc::Entity* e = exp.find(id);
            if (e->name != "Handle") continue;
            sc::LocalId cur = e->parent;
            while (cur.valid()) {
                if (cur == root_inst) return e->stable;
                cur = exp.find(cur)->parent;
            }
        }
        return 0;
    };

    const std::uint64_t nested_handle_before = find_handle_stable(house);
    const std::uint64_t variant_handle_before = find_handle_stable(red_door_inst);
    JAGE_CHECK(nested_handle_before != 0 && variant_handle_before != 0);

    const sc::LocalId w_nested = f.add_lit_entity("WatchNested", 5.0, 0.0, 0.0, 1.0);
    JAGE_CHECK(f.s.run("component.add", obj({
        {"id", j::Value(w_nested.str())},
        {"type", j::Value("Joint")},
        {"value", obj({{"body_a", j::Value(w_nested.str())}, {"body_b", j::Value(sc::stable_ref_text(nested_handle_before))}})},
    })).ok);
    const sc::LocalId w_variant = f.add_lit_entity("WatchVariant", 6.0, 0.0, 0.0, 1.0);
    JAGE_CHECK(f.s.run("component.add", obj({
        {"id", j::Value(w_variant.str())},
        {"type", j::Value("Joint")},
        {"value", obj({{"body_a", j::Value(w_variant.str())}, {"body_b", j::Value(sc::stable_ref_text(variant_handle_before))}})},
    })).ok);

    // One-level unpack of House (nested prefab).
    JAGE_CHECK(f.s.run("prefab.unpack", obj({{"id", j::Value(house.str())}, {"complete", j::Value(false)}})).ok);
    const std::uint64_t nested_handle_after = find_handle_stable(house);
    JAGE_CHECK(nested_handle_after != 0 && nested_handle_after != nested_handle_before);
    JAGE_CHECK(f.s.active()->doc->find(w_nested)->components.at("Joint").find("body_b")->as_string() == sc::stable_ref_text(nested_handle_after));
    {
        sc::PrefabCache cache;
        sc::Document exp;
        std::vector<sc::Issue> iss;
        JAGE_CHECK(sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache), exp, iss, cache));
        jage::ecs::World w;
        const sc::Instantiated ins = sc::instantiate(exp, w);
        const auto* jt = w.get<jage::physics::Joint>(ins.entities.at(w_nested));
        JAGE_CHECK(jt != nullptr && jt->body_b.id != 0 && w.alive(jage::ecs::Entity::from_id(jt->body_b.id)));
    }
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(f.s.active()->doc->find(w_nested)->components.at("Joint").find("body_b")->as_string() == sc::stable_ref_text(nested_handle_before));

    // One-level unpack of RedDoor (variant).
    JAGE_CHECK(f.s.run("prefab.unpack", obj({{"id", j::Value(red_door_inst.str())}, {"complete", j::Value(false)}})).ok);
    const std::uint64_t variant_handle_after = find_handle_stable(red_door_inst);
    JAGE_CHECK(variant_handle_after != 0 && variant_handle_after != variant_handle_before);
    JAGE_CHECK(f.s.active()->doc->find(w_variant)->components.at("Joint").find("body_b")->as_string() == sc::stable_ref_text(variant_handle_after));
}

// Bug: a prefab step gives another open scene a new reference while Save All writes that scene, and the save's end called it saved
JAGE_TEST(prefabs, a_reference_another_scene_gets_during_a_save_stays_unsaved) {
    PrefabProject f("pf-during-save");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const sc::LocalId door = f.add_lit_entity("Door", 0.0, 0.0, 0.0, 20.0);
    JAGE_CHECK(f.add_lit_entity("Handle", 0.5, 1.0, 0.0, 5.0, door).valid());
    f.s.select({door}, door);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Door")}})).ok);
    const sc::LocalId house = f.add_lit_entity("House", 0.0, 0.0, 0.0, 10.0);
    JAGE_CHECK(f.s.run("prefab.instantiate", obj({{"name", j::Value("FrontDoor")}, {"path", j::Value("prefabs/Door")}, {"parent", j::Value(house.str())}})).ok);
    f.s.select({house}, house);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("House")}})).ok);
    const auto handle_in_house = [&]() -> std::uint64_t {
        sc::PrefabCache cache;
        sc::Document whole;
        std::vector<sc::Issue> issues;
        if (!sc::expand_prefabs(*f.s.document("main")->doc, f.s.prefab_loader(cache), whole, issues, cache)) return 0;
        for (const sc::LocalId id : whole.all()) {
            if (whole.find(id)->name != "Handle") continue;
            for (sc::LocalId at = whole.find(id)->parent; at.valid(); at = whole.find(at)->parent) if (at == house) return whole.find(id)->stable;
        }
        return 0;
    };
    const std::uint64_t before = handle_in_house();
    JAGE_CHECK(before != 0 && f.s.run("scene.new", obj({{"name", j::Value("other")}, {"camera_and_light", j::Value(false)}})).ok);
    f.s.set_active("other");
    const sc::LocalId watch = f.add_lit_entity("Watch", 5.0, 0.0, 0.0, 1.0);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(watch.str())}, {"type", j::Value("Joint")}, {"value", obj({{"body_a", j::Value(watch.str())}, {"body_b", j::Value(sc::stable_ref_text(before))}})}})).ok);
    f.s.set_active("main");
    const auto refers_to = [&](std::uint64_t stable) { return f.s.document("other")->doc->find(watch)->components.at("Joint").find("body_b")->as_string() == sc::stable_ref_text(stable); };
    const auto during_a_save = [&](const auto& step) {
        const ed::test::HeldFlush flush;
        bool ended = false;
        f.s.save_beside({.all = true}, [&](ed::Session&, const ed::SaveResult& r) { ended = r.ok; });
        const bool saving = f.s.saving("other");
        step();
        ed::test::HeldFlush::go = true;
        f.s.finish_save();
        JAGE_CHECK(saving && ended);
    };
    f.s.frame_loop = f.s.watch_in_background = true;
    during_a_save([&] {
        JAGE_CHECK(f.s.run("prefab.unpack", obj({{"id", j::Value(house.str())}, {"complete", j::Value(false)}})).ok);
    });
    const std::uint64_t after = handle_in_house();
    JAGE_CHECK(after != 0 && after != before && refers_to(after) && f.s.document("other")->dirty);
    during_a_save([&] { JAGE_CHECK(f.s.run("edit.undo").ok); });
    JAGE_CHECK(refers_to(before) && f.s.document("other")->dirty);
    f.s.frame_loop = f.s.watch_in_background = false;
    std::string error;
    JAGE_CHECK(f.s.save_all(error) && !f.s.document("other")->dirty);
}

JAGE_TEST(prefabs, must_07_list_entry_override_expands_and_bakes_client_chunk) {
    PrefabProject f("pf-m07");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    const std::string mat_a = "00000000000000aa";
    const std::string mat_b = "00000000000000bb";
    const std::string mat_c = "00000000000000cc";
    const sc::LocalId barrel = f.add_lit_entity("Barrel", 0.0, 0.0, 0.0, 10.0);
    JAGE_CHECK(f.s.run("component.add", obj({
        {"id", j::Value(barrel.str())},
        {"type", j::Value("MeshRenderer")},
        {"value", obj({{"material", j::Value(mat_a)}, {"materials", j::Value(j::Array{j::Value(mat_a), j::Value(mat_b)})}})},
    })).ok);
    f.s.select({barrel}, barrel);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Barrel")}})).ok);

    JAGE_CHECK(f.s.run("property.set", obj({
        {"id", j::Value(barrel.str())},
        {"type", j::Value("MeshRenderer")},
        {"field", j::Value("materials.1")},
        {"value", j::Value(mat_c)},
    })).ok);

    sc::PrefabCache cache;
    const sc::PrefabLoader loader = f.s.prefab_loader(cache);
    sc::Document exp;
    std::vector<sc::Issue> iss;
    JAGE_CHECK(sc::expand_prefabs(*f.s.active()->doc, loader, exp, iss, cache));
    JAGE_CHECK(iss.empty());
    const sc::Entity* eb = exp.find(barrel);
    JAGE_CHECK(eb != nullptr && eb->components.contains("MeshRenderer"));
    if (eb != nullptr && eb->components.contains("MeshRenderer")) {
        const j::Value* mats = eb->components.at("MeshRenderer").find("materials");
        JAGE_CHECK(mats != nullptr && mats->type() == j::Type::Array && mats->as_array().size() == 2);
        if (mats != nullptr && mats->type() == j::Type::Array && mats->as_array().size() == 2) {
            JAGE_CHECK(mats->as_array()[0].as_string() == mat_a);
            JAGE_CHECK(mats->as_array()[1].as_string() == mat_c);
        }
    }

    st::ChunkSlot slot{};
    std::vector<std::uint8_t> bytes;
    st::ClientStats stats;
    std::vector<sc::Issue> bake_issues;
    std::string dir, why;
    JAGE_CHECK(f.s.project()->scene_path("main", "", dir, why));
    JAGE_CHECK(st::bake_client_document(*f.s.project(), *f.s.active()->doc, dir, slot, bytes, stats, bake_issues, nullptr, &loader));
    JAGE_CHECK(bake_issues.empty());
}

JAGE_TEST(prefabs, must_08_root_placement_transform_affine_and_world_position) {
    PrefabProject f("pf-m08");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    // (a) Instantiated prefab with no own Transform: property.set Transform.position must not leak on apply or reset on revert.
    const sc::LocalId post = f.add_lit_entity("Post", 0.0, 0.0, 0.0, 50.0);
    f.s.select({post}, post);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Post")}})).ok);
    const ed::CommandResult p1r = f.s.run("prefab.instantiate", obj({{"name", j::Value("P1")}, {"path", j::Value("prefabs/Post")}}));
    const ed::CommandResult p2r = f.s.run("prefab.instantiate", obj({{"name", j::Value("P2")}, {"path", j::Value("prefabs/Post")}}));
    JAGE_CHECK(p1r.ok && p2r.ok);
    const sc::LocalId p1 = created_id(p1r);
    const sc::LocalId p2 = created_id(p2r);

    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(p1.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec3(10.0, 0.0, 5.0)}})).ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(p1.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(300.0)}})).ok);
    JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", j::Value(p1.str())}})).ok);

    {
        sc::PrefabCache cache;
        const sc::Document* pdoc = f.s.prefab_loader(cache)("prefabs/Post");
        const sc::Entity* pr = pdoc->find(pdoc->roots().front());
        JAGE_CHECK(near(pr->components.at("Transform").find("position")->as_array()[0].as_double(), 0.0));
        JAGE_CHECK(near(pr->components.at("Light").find("intensity")->as_double(), 300.0));
    }
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(p1.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(500.0)}})).ok);
    JAGE_CHECK(f.s.run("prefab.revert", obj({{"id", j::Value(p1.str())}})).ok);
    {
        sc::PrefabCache cache;
        sc::Document exp;
        std::vector<sc::Issue> iss;
        JAGE_CHECK(sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache), exp, iss, cache));
        JAGE_CHECK(near(exp.find(p1)->components.at("Transform").find("position")->as_array()[0].as_double(), 10.0));
        JAGE_CHECK(near(exp.find(p2)->components.at("Transform").find("position")->as_array()[0].as_double(), 0.0));
        JAGE_CHECK(near(exp.find(p1)->components.at("Light").find("intensity")->as_double(), 300.0));
    }

    // (b) AffineTransform and WorldPosition preserved across create, group create, replace and apply.
    const sc::LocalId skew = created_id(f.s.run("entity.create", obj({{"name", j::Value("SkewBox")}})));
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(skew.str())}, {"type", j::Value("AffineTransform")}, {"value", affine_translation(12.0, 3.0, -4.0)}})).ok);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(skew.str())}, {"type", j::Value("Light")}, {"value", light_val(40.0)}})).ok);
    f.s.select({skew}, skew);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("SkewBox")}})).ok);
    {
        sc::PrefabCache cache;
        const sc::Document* sdoc = f.s.prefab_loader(cache)("prefabs/SkewBox");
        const sc::Entity* sr = sdoc->find(sdoc->roots().front());
        JAGE_CHECK(sr->components.contains("AffineTransform"));
        if (sr->components.contains("AffineTransform")) {
            JAGE_CHECK(near(sr->components.at("AffineTransform").find("matrix")->as_array()[9].as_double(), 0.0));
        }
        const sc::Entity* inst = f.s.active()->doc->find(skew);
        JAGE_CHECK(inst->components.contains("AffineTransform"));
        if (inst->components.contains("AffineTransform")) {
            JAGE_CHECK(near(inst->components.at("AffineTransform").find("matrix")->as_array()[9].as_double(), 12.0));
        }
    }

    // Multi-entity group with an AffineTransform child: centroid is (15,0,0), AffineTransform translates by -15.
    const sc::LocalId g_aff = created_id(f.s.run("entity.create", obj({{"name", j::Value("GAff")}})));
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(g_aff.str())}, {"type", j::Value("AffineTransform")}, {"value", affine_translation(10.0, 0.0, 0.0)}})).ok);
    const sc::LocalId g_trs = f.add_lit_entity("GTrs", 20.0, 0.0, 0.0, 10.0);
    f.s.select({g_aff, g_trs}, g_aff);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("MixedGroup")}})).ok);
    {
        sc::PrefabCache cache;
        const sc::Document* mdoc = f.s.prefab_loader(cache)("prefabs/MixedGroup");
        for (const sc::LocalId id : mdoc->all()) {
            const sc::Entity* e = mdoc->find(id);
            if (e->name == "GAff" && e->components.contains("AffineTransform")) {
                JAGE_CHECK(near(e->components.at("AffineTransform").find("matrix")->as_array()[9].as_double(), -5.0));
            }
        }
    }

    // Replace preserves AffineTransform and WorldPosition; apply without include_transform does not leak them.
    const sc::LocalId wp_ent = created_id(f.s.run("entity.create", obj({{"name", j::Value("GeoMark")}})));
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(wp_ent.str())}, {"type", j::Value("WorldPosition")}, {"value", world_pos_val(6378137.0, 100.0, 200.0)}})).ok);
    f.s.select({wp_ent}, wp_ent);
    JAGE_CHECK(f.s.run("prefab.replace", obj({{"path", j::Value("prefabs/Post")}})).ok);
    JAGE_CHECK(f.s.active()->doc->find(wp_ent)->components.contains("WorldPosition"));

    const sc::LocalId aff_rep = created_id(f.s.run("entity.create", obj({{"name", j::Value("AffRep")}})));
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(aff_rep.str())}, {"type", j::Value("AffineTransform")}, {"value", affine_translation(7.0, 8.0, 9.0)}})).ok);
    f.s.select({aff_rep}, aff_rep);
    JAGE_CHECK(f.s.run("prefab.replace", obj({{"path", j::Value("prefabs/Post")}})).ok);
    JAGE_CHECK(f.s.active()->doc->find(aff_rep)->components.contains("AffineTransform"));
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(aff_rep.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(333.0)}})).ok);
    JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", j::Value(aff_rep.str())}})).ok);
    {
        sc::PrefabCache cache;
        const sc::Document* pdoc = f.s.prefab_loader(cache)("prefabs/Post");
        JAGE_CHECK(!pdoc->find(pdoc->roots().front())->components.contains("AffineTransform"));
        JAGE_CHECK(!pdoc->find(pdoc->roots().front())->components.contains("WorldPosition"));
    }
}

JAGE_TEST(prefabs, must_09_cycles_refused_in_replace_create_apply_instantiate_and_open_safe) {
    PrefabProject f("pf-m09");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    // P has child Slot; Q holds an instance of P.
    const sc::LocalId p_ent = f.add_lit_entity("P", 0.0, 0.0, 0.0, 10.0);
    const sc::LocalId slot = f.add_lit_entity("Slot", 1.0, 0.0, 0.0, 5.0, p_ent);
    JAGE_CHECK(slot.valid());
    f.s.select({p_ent}, p_ent);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("P")}})).ok);

    const sc::LocalId q_ent = f.add_lit_entity("Q", 0.0, 0.0, 0.0, 10.0);
    JAGE_CHECK(f.s.run("prefab.instantiate", obj({{"name", j::Value("PInQ")}, {"path", j::Value("prefabs/P")}, {"parent", j::Value(q_ent.str())}})).ok);
    f.s.select({q_ent}, q_ent);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Q")}})).ok);

    // Open P: replace Slot with P or Q must fail naming the cycle chain, and instantiate Q must fail too.
    JAGE_CHECK(f.s.run("prefab.open", obj({{"path", j::Value("prefabs/P")}})).ok);
    const sc::LocalId p_slot = f.s.active()->doc->find(f.s.active()->doc->roots().front())->children.front();
    f.s.select({p_slot}, p_slot);
    const ed::CommandResult r_self = f.s.run("prefab.replace", obj({{"path", j::Value("prefabs/P")}}));
    JAGE_CHECK(!r_self.ok && r_self.error.find("cycle") != std::string::npos);
    const ed::CommandResult r_mut = f.s.run("prefab.replace", obj({{"path", j::Value("prefabs/Q")}}));
    JAGE_CHECK(!r_mut.ok && r_mut.error.find("cycle") != std::string::npos && r_mut.error.find("Q") != std::string::npos);
    const ed::CommandResult r_inst = f.s.run("prefab.instantiate", obj({{"name", j::Value("BadQ")}, {"path", j::Value("prefabs/Q")}}));
    JAGE_CHECK(!r_inst.ok && r_inst.error.find("cycle") != std::string::npos);
    JAGE_CHECK(f.s.run("prefab.back").ok);

    // Create cycle: selection holds an instance of missing "prefabs/SelfRef" while creating "SelfRef".
    const ed::CommandResult miss = f.s.run("prefab.instantiate", obj({{"name", j::Value("SelfInst")}, {"path", j::Value("prefabs/SelfRef")}}));
    JAGE_CHECK(miss.ok);
    const sc::LocalId miss_id = created_id(miss);
    f.s.select({miss_id}, miss_id);
    const ed::CommandResult r_create_cyc = f.s.run("prefab.create", obj({{"name", j::Value("SelfRef")}}));
    JAGE_CHECK(!r_create_cyc.ok && r_create_cyc.error.find("cycle") != std::string::npos);

    // Pre-existing cycle on disk opens and expands cleanly without hanging, reporting the cycle.
    std::string err;
    sc::Document cyc_a, cyc_b;
    cyc_a.set_name("CycA"); cyc_a.set_prefab(true);
    const sc::LocalId ar = cyc_a.create("CycA", {}).id;
    (void)sc::apply(cyc_a, sc::cmd_instantiate_prefab("B1", "prefabs/CycB", ar));
    cyc_b.set_name("CycB"); cyc_b.set_prefab(true);
    const sc::LocalId br = cyc_b.create("CycB", {}).id;
    (void)sc::apply(cyc_b, sc::cmd_instantiate_prefab("A1", "prefabs/CycA", br));
    std::vector<sc::Issue> save_iss;
    JAGE_CHECK(f.s.project()->add_document("CycA", "prefab", false, false, &err));
    JAGE_CHECK(f.s.project()->add_document("CycB", "prefab", false, false, &err));
    JAGE_CHECK(f.s.project()->save_document("CycA", cyc_a, save_iss, err));
    JAGE_CHECK(f.s.project()->save_document("CycB", cyc_b, save_iss, err));
    const ed::CommandResult c_inst = f.s.run("prefab.instantiate", obj({{"name", j::Value("CycRoot")}, {"path", j::Value("prefabs/CycA")}}));
    JAGE_CHECK(c_inst.ok);

    sc::PrefabCache cache;
    sc::Document exp;
    std::vector<sc::Issue> exp_iss;
    (void)sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache), exp, exp_iss, cache);
    bool has_cycle_issue = false;
    for (const sc::Issue& i : exp_iss) if (i.message.find("cycle") != std::string::npos) has_cycle_issue = true;
    JAGE_CHECK(has_cycle_issue);
    if (has_cycle_issue) {
        (void)sc::apply(cyc_a, sc::cmd_instantiate_prefab("B2", "prefabs/CycB", ar));
        (void)sc::apply(cyc_b, sc::cmd_instantiate_prefab("A2", "prefabs/CycA", br));
        JAGE_CHECK(f.s.project()->save_document("CycA", cyc_a, save_iss, err));
        JAGE_CHECK(f.s.project()->save_document("CycB", cyc_b, save_iss, err));
        sc::PrefabCache cache2;
        sc::Document exp2;
        std::vector<sc::Issue> exp_iss2;
        (void)sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache2), exp2, exp_iss2, cache2);
        bool has_cycle2 = false;
        for (const sc::Issue& i : exp_iss2) if (i.message.find("cycle") != std::string::npos) has_cycle2 = true;
        JAGE_CHECK(has_cycle2 && exp2.entity_count() <= 16);
    }
}

JAGE_TEST(prefabs, must_10_recorded_session_replays_to_identical_scene_and_prefab_files) {
    jage::platform::ScopedTempDir dir_a("pf-m10a");
    jage::platform::ScopedTempDir dir_b("pf-m10b");
    std::string err;
    JAGE_CHECK(sc::Project::create(dir_a.path(), "replay-pf", err));
    JAGE_CHECK(sc::Project::create(dir_b.path(), "replay-pf", err));
    std::vector<std::uint8_t> init_scene;
    JAGE_CHECK(jage::platform::read_file(dir_a.path() + "/scenes/main/scene.json", init_scene));
    JAGE_CHECK(jage::platform::write_file(dir_b.path() + "/scenes/main/scene.json", init_scene));
    std::vector<std::uint8_t> init_project;
    JAGE_CHECK(jage::platform::read_file(dir_a.path() + "/project.json", init_project));
    JAGE_CHECK(jage::platform::write_file(dir_b.path() + "/project.json", init_project));
    std::vector<jage::platform::FileInfo> init_objs;
    JAGE_CHECK(jage::platform::list_directory(dir_a.path() + "/scenes/main/objects", init_objs));
    for (const auto& e : init_objs) {
        if (e.directory) continue;
        std::vector<std::uint8_t> b;
        JAGE_CHECK(jage::platform::read_file(dir_a.path() + "/scenes/main/objects/" + e.name, b));
        JAGE_CHECK(jage::platform::write_file(dir_b.path() + "/scenes/main/objects/" + e.name, b));
    }

    const std::string log_path = dir_a.path() + "/command.log";
    {
        ed::Session sa;
        sa.autosave_enabled = false;
        JAGE_CHECK(sa.open_project(dir_a.path(), err));
        JAGE_CHECK(sa.open_scene("main", err) != nullptr);
        sa.set_command_log(log_path);

        const ed::CommandResult ra = sa.run("entity.create", obj({{"name", j::Value("A")}}));
        const ed::CommandResult rb = sa.run("entity.create", obj({{"name", j::Value("B")}}));
        JAGE_CHECK(ra.ok && rb.ok);
        const sc::LocalId ida = created_id(ra);
        const sc::LocalId idb = created_id(rb);
        JAGE_CHECK(sa.run("component.add", obj({{"id", j::Value(ida.str())}, {"type", j::Value("Transform")}, {"value", transform_val(0.0, 0.0, 0.0)}})).ok);
        JAGE_CHECK(sa.run("component.add", obj({{"id", j::Value(ida.str())}, {"type", j::Value("Light")}, {"value", light_val(30.0)}})).ok);
        JAGE_CHECK(sa.run("component.add", obj({{"id", j::Value(idb.str())}, {"type", j::Value("Transform")}, {"value", transform_val(2.0, 0.0, 0.0)}})).ok);
        JAGE_CHECK(sa.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(ida.str()), j::Value(idb.str())})}, {"primary", j::Value(ida.str())}})).ok);
        JAGE_CHECK(sa.run("prefab.create", obj({{"name", j::Value("Pair")}})).ok);
        const ed::CommandResult rinst = sa.run("prefab.instantiate", obj({{"name", j::Value("Pair2")}, {"path", j::Value("prefabs/Pair")}}));
        JAGE_CHECK(rinst.ok);
        const sc::LocalId inst2 = created_id(rinst);
        JAGE_CHECK(sa.run("component.add", obj({{"id", j::Value(inst2.str())}, {"type", j::Value("Light")}, {"value", light_val(90.0)}})).ok);
        JAGE_CHECK(sa.run("prefab.apply").ok);
        JAGE_CHECK(sa.run("property.set", obj({{"id", j::Value(inst2.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(150.0)}})).ok);
        JAGE_CHECK(sa.run("prefab.revert").ok);
        JAGE_CHECK(sa.run("prefab.select-instances").ok);
        JAGE_CHECK(sa.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(inst2.str())})}, {"primary", j::Value(inst2.str())}})).ok);
        JAGE_CHECK(sa.run("prefab.unpack").ok);

        const ed::CommandResult ralt = sa.run("entity.create", obj({{"name", j::Value("Alt")}}));
        JAGE_CHECK(ralt.ok);
        JAGE_CHECK(sa.run("prefab.create", obj({{"name", j::Value("Alt")}})).ok);
        const ed::CommandResult rrep = sa.run("entity.create", obj({{"name", j::Value("ToReplace")}}));
        JAGE_CHECK(rrep.ok);
        JAGE_CHECK(sa.run("prefab.replace", obj({{"path", j::Value("prefabs/Alt")}})).ok);
        JAGE_CHECK(sa.save_all(err));
    }

    {
        ed::Session sb;
        sb.autosave_enabled = false;
        JAGE_CHECK(sb.open_project(dir_b.path(), err));
        JAGE_CHECK(sb.open_scene("main", err) != nullptr);
        std::size_t applied = 0;
        JAGE_CHECK(sb.replay(log_path, applied, err));
        JAGE_CHECK(sb.save_all(err));
    }

    const auto hashes_a = project_file_hashes(dir_a.path());
    const auto hashes_b = project_file_hashes(dir_b.path());
    JAGE_CHECK(hashes_a == hashes_b);
}

JAGE_TEST(prefabs, should_fixes_unpack_apply_precedence_merge_first_is_stale_and_nits) {
    PrefabProject f("pf-shoulds");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    // SHOULD 1: unpack refuses when a nested prefab is missing instead of turning it into an empty plain entity.
    {
        const sc::LocalId outer = f.add_lit_entity("Outer", 0.0, 0.0, 0.0, 10.0);
        JAGE_CHECK(f.s.run("prefab.instantiate", obj({{"name", j::Value("MissingChild")}, {"path", j::Value("prefabs/DoesNotExist")}, {"parent", j::Value(outer.str())}})).ok);
        f.s.select({outer}, outer);
        JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("OuterWithMissing")}})).ok);
        const ed::CommandResult bad_unpack = f.s.run("prefab.unpack", obj({{"id", j::Value(outer.str())}, {"complete", j::Value(true)}}));
        JAGE_CHECK(!bad_unpack.ok);
        JAGE_CHECK(f.s.active()->doc->find(outer)->prefab != nullptr);
        JAGE_CHECK(f.s.run("entity.delete", obj({{"id", j::Value(outer.str())}})).ok);
    }

    // SHOULD 2: apply writes own components first and explicit overrides on top, and clears shadowing variant overrides.
    {
        const sc::LocalId base = f.add_lit_entity("BaseLight", 0.0, 0.0, 0.0, 20.0);
        f.s.select({base}, base);
        JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("BaseLight")}})).ok);
        const ed::CommandResult v1r = f.s.run("prefab.instantiate", obj({{"name", j::Value("VarLight")}, {"path", j::Value("prefabs/BaseLight")}}));
        JAGE_CHECK(v1r.ok);
        const sc::LocalId v1 = created_id(v1r);
        JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(v1.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(60.0)}})).ok);
        f.s.select({v1}, v1);
        JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("VarLight")}})).ok);
        // Set own Light (intensity 70) AND explicit override Light/intensity = 210 on the variant instance.
        JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(v1.str())}, {"type", j::Value("Light")}, {"value", light_val(70.0)}})).ok);
        JAGE_CHECK(f.s.apply(sc::cmd_set_override(v1, "Light/intensity", j::Value(210.0))).ok);
        JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", j::Value(v1.str())}})).ok);
        sc::PrefabCache cache;
        sc::Document exp;
        std::vector<sc::Issue> iss;
        JAGE_CHECK(sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache), exp, iss, cache));
        JAGE_CHECK(near(exp.find(v1)->components.at("Light").find("intensity")->as_double(), 210.0));
    }

    // SHOULD 3: dragging a slider on an inherited field (merge=true SetOverride) merges into one undo step.
    {
        const ed::CommandResult ir = f.s.run("prefab.instantiate", obj({{"name", j::Value("DragLamp")}, {"path", j::Value("prefabs/BaseLight")}}));
        JAGE_CHECK(ir.ok);
        const sc::LocalId id = created_id(ir);
        const std::size_t undo_before = f.s.active()->undo->undo_count();
        JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(101.0)}, {"merge", j::Value(true)}})).ok);
        JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(102.0)}, {"merge", j::Value(true)}})).ok);
        JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(103.0)}, {"merge", j::Value(true)}})).ok);
        JAGE_CHECK(f.s.active()->undo->undo_count() == undo_before + 1);
    }

    // SHOULD 6: first_is updates both materials.0 and linked material override atomically.
    {
        const std::string mat_a = "00000000000001aa";
        const std::string mat_b = "00000000000001bb";
        const std::string mat_c = "00000000000001cc";
        const sc::LocalId m = f.add_lit_entity("MatObj", 0.0, 0.0, 0.0, 10.0);
        JAGE_CHECK(f.s.run("component.add", obj({
            {"id", j::Value(m.str())},
            {"type", j::Value("MeshRenderer")},
            {"value", obj({{"material", j::Value(mat_a)}, {"materials", j::Value(j::Array{j::Value(mat_a), j::Value(mat_b)})}})},
        })).ok);
        f.s.select({m}, m);
        JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("MatObj")}})).ok);
        JAGE_CHECK(f.s.run("property.set", obj({
            {"id", j::Value(m.str())},
            {"type", j::Value("MeshRenderer")},
            {"field", j::Value("materials.0")},
            {"value", j::Value(mat_c)},
        })).ok);
        sc::PrefabCache cache;
        sc::Document exp;
        std::vector<sc::Issue> iss;
        JAGE_CHECK(sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache), exp, iss, cache));
        JAGE_CHECK(exp.find(m)->components.at("MeshRenderer").find("material")->as_string() == mat_c);
        JAGE_CHECK(exp.find(m)->components.at("MeshRenderer").find("materials")->as_array()[0].as_string() == mat_c);
    }

    // SHOULD 7: stale override is skipped with a warning while valid overrides still apply.
    {
        const ed::CommandResult ir = f.s.run("prefab.instantiate", obj({{"name", j::Value("StaleInst")}, {"path", j::Value("prefabs/BaseLight")}}));
        JAGE_CHECK(ir.ok);
        const sc::LocalId id = created_id(ir);
        JAGE_CHECK(f.s.apply(sc::cmd_set_override(id, "zzzzzz/Light/intensity", j::Value(999.0))).ok);
        JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(175.0)}})).ok);
        const ed::CommandResult ar = f.s.run("prefab.apply", obj({{"id", j::Value(id.str())}}));
        JAGE_CHECK(ar.ok && ar.value.find("warnings") != nullptr);
    }

    // NIT 1: failed prefab.open pushes no stale return mark.
    {
        JAGE_CHECK(f.s.prefab_return_top() == nullptr);
        JAGE_CHECK(!f.s.run("prefab.open", obj({{"path", j::Value("prefabs/NoSuchPrefab")}})).ok);
        JAGE_CHECK(f.s.prefab_return_top() == nullptr);
    }

    // NIT 2: multi-entity create preserves document sibling order regardless of selection order.
    {
        const sc::LocalId first = f.add_lit_entity("OrderFirst", 0.0, 0.0, 0.0, 10.0);
        const sc::LocalId second = f.add_lit_entity("OrderSecond", 2.0, 0.0, 0.0, 10.0);
        f.s.select({second, first}, second);
        JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("OrderedPair")}})).ok);
        sc::PrefabCache cache;
        const sc::Document* odoc = f.s.prefab_loader(cache)("prefabs/OrderedPair");
        JAGE_CHECK(odoc != nullptr && !odoc->roots().empty());
        const auto& ch = odoc->find(odoc->roots().front())->children;
        JAGE_CHECK(ch.size() == 2 && odoc->find(ch[0])->name == "OrderFirst" && odoc->find(ch[1])->name == "OrderSecond");
    }
}

JAGE_TEST(prefabs, file_transaction_rollback_and_sibling_create_undo) {
    PrefabProject f("pf-tx");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    // SHOULD 8: mid-write failure during prefab.apply rolls back disk and leaves instance overrides intact.
    {
        const sc::LocalId lamp = f.add_lit_entity("Lamp", 0.0, 0.0, 0.0, 40.0);
        f.s.select({lamp}, lamp);
        JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Lamp")}})).ok);
        JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(lamp.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(180.0)}})).ok);

        struct ClearFault { ~ClearFault() { ed::set_file_fault({}); } } clear_fault;
        ed::set_file_fault([](std::string_view at) {
            return at.starts_with("write ") ? ed::FileFault::Fail : ed::FileFault::None;
        });
        const ed::CommandResult failed = f.s.run("prefab.apply", obj({{"id", j::Value(lamp.str())}}));
        JAGE_CHECK(!failed.ok);
        ed::set_file_fault({});

        sc::Document on_disk;
        std::vector<sc::Issue> iss;
        std::string err;
        JAGE_CHECK(f.s.project()->load_document("Lamp", on_disk, iss, err));
        JAGE_CHECK(!on_disk.roots().empty() && near(on_disk.find(on_disk.roots().front())->components.at("Light").find("intensity")->as_double(), 40.0));
        JAGE_CHECK(f.s.active()->doc->find(lamp)->prefab->overrides.size() == 1);

        JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", j::Value(lamp.str())}})).ok);
        sc::Document applied;
        JAGE_CHECK(f.s.project()->load_document("Lamp", applied, iss, err));
        JAGE_CHECK(!applied.roots().empty() && near(applied.find(applied.roots().front())->components.at("Light").find("intensity")->as_double(), 180.0));
    }

    // Sibling prefab.create undo: create First in main, create Second in scene_b, undo First -> Second stays in project.json and on disk.
    {
        const sc::LocalId a = f.add_lit_entity("FirstEnt", 1.0, 0.0, 0.0, 10.0);
        f.s.select({a}, a);
        JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("First")}})).ok);

        std::string err;
        JAGE_CHECK(f.s.create_scene("scene_b", false, err) != nullptr);
        const sc::LocalId b = f.add_lit_entity("SecondEnt", 2.0, 0.0, 0.0, 20.0);
        f.s.select({b}, b);
        JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Second")}})).ok);

        f.s.set_active("main");
        JAGE_CHECK(f.s.run("edit.undo").ok);
        JAGE_CHECK(f.s.project()->document("First") == nullptr);
        JAGE_CHECK(f.s.project()->document("Second") != nullptr);
        JAGE_CHECK(!jage::platform::exists(f.dir.path() + "/prefabs/First"));
        JAGE_CHECK(jage::platform::exists(f.dir.path() + "/prefabs/Second/scene.json"));

        ed::Session reopened;
        JAGE_CHECK(reopened.open_project(f.dir.path(), err));
        JAGE_CHECK(reopened.project()->document("First") == nullptr);
        JAGE_CHECK(reopened.project()->document("Second") != nullptr);

        // Redo First brings First back beside Second without losing Second.
        JAGE_CHECK(f.s.run("edit.redo").ok);
        JAGE_CHECK(f.s.project()->document("First") != nullptr);
        JAGE_CHECK(f.s.project()->document("Second") != nullptr);
        JAGE_CHECK(jage::platform::exists(f.dir.path() + "/prefabs/First/scene.json"));
        JAGE_CHECK(jage::platform::exists(f.dir.path() + "/prefabs/Second/scene.json"));
    }
}

JAGE_TEST(prefabs, joined_step_with_prefab_create_and_apply_keeps_scene_dirty_state) {
    PrefabProject f("pf-m2-dirty");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    std::string err;
    const sc::LocalId lamp = f.add_lit_entity("Lamp1", 1.0, 0.0, 0.0, 50.0);
    JAGE_CHECK(f.s.save_scene(*f.s.active(), err) && !f.s.active()->dirty);

    // Joined step: prefab.create + entity.create saved, then undone and redone must mark the changed scene dirty.
    f.s.select({lamp}, lamp);
    const std::size_t mark_c = f.s.undo_mark();
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Lamp")}})).ok);
    const sc::LocalId extra = created_id(f.s.run("entity.create", obj({{"name", j::Value("Extra")}})));
    JAGE_CHECK(extra.valid());
    f.s.join_undo(mark_c);
    JAGE_CHECK(f.s.save_scene(*f.s.active(), err) && !f.s.active()->dirty);

    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(f.s.active()->dirty);
    JAGE_CHECK(jage::platform::exists(f.dir.path() + "/prefabs/Lamp/scene.json"));  // saved scene on disk still references it (MUST 1)
    JAGE_CHECK(f.s.active()->doc->find_name("Extra") == nullptr);
    JAGE_CHECK(f.s.active()->doc->find(lamp) != nullptr && f.s.active()->doc->find(lamp)->prefab == nullptr);

    JAGE_CHECK(f.s.save_scene(*f.s.active(), err) && !f.s.active()->dirty);
    JAGE_CHECK(f.s.run("edit.redo").ok);
    JAGE_CHECK(f.s.active()->dirty);
    JAGE_CHECK(jage::platform::exists(f.dir.path() + "/prefabs/Lamp/scene.json"));
    JAGE_CHECK(f.s.active()->doc->find_name("Extra") != nullptr);
    const sc::Entity* inst = f.s.active()->doc->find_name("Lamp1");
    JAGE_CHECK(inst != nullptr && inst->prefab != nullptr);
    if (inst == nullptr) return;
    const sc::LocalId inst_id = inst->id;

    // Joined step: prefab.apply + entity.create saved, then undone and redone must mark the changed scene dirty.
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(inst_id.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(180.0)}})).ok);
    JAGE_CHECK(f.s.save_scene(*f.s.active(), err) && !f.s.active()->dirty);
    const std::size_t mark_a = f.s.undo_mark();
    JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", j::Value(inst_id.str())}})).ok);
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Marker")}})).ok);
    f.s.join_undo(mark_a);
    JAGE_CHECK(f.s.save_scene(*f.s.active(), err) && !f.s.active()->dirty);

    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(f.s.active()->dirty);
    JAGE_CHECK(f.s.active()->doc->find_name("Marker") == nullptr);
    JAGE_CHECK(!f.s.active()->doc->find(inst_id)->prefab->overrides.empty());
    {
        sc::Document on_disk;
        std::vector<sc::Issue> iss;
        JAGE_CHECK(f.s.project()->load_document("Lamp", on_disk, iss, err));
        JAGE_CHECK(near(on_disk.find(on_disk.roots().front())->components.at("Light").find("intensity")->as_double(), 50.0));
    }

    JAGE_CHECK(f.s.save_scene(*f.s.active(), err) && !f.s.active()->dirty);
    JAGE_CHECK(f.s.run("edit.redo").ok);
    JAGE_CHECK(f.s.active()->dirty);
    JAGE_CHECK(f.s.active()->doc->find_name("Marker") != nullptr);
    JAGE_CHECK(f.s.active()->doc->find(inst_id)->prefab->overrides.empty());
    {
        sc::Document on_disk;
        std::vector<sc::Issue> iss;
        JAGE_CHECK(f.s.project()->load_document("Lamp", on_disk, iss, err));
        JAGE_CHECK(near(on_disk.find(on_disk.roots().front())->components.at("Light").find("intensity")->as_double(), 180.0));
    }
}

JAGE_TEST(prefabs, streamed_world_refusal_keeps_joined_prefab_step_on_undo_redo_stack) {
    if (!jage::test::require_native_backend("editor prefab streamed world refusal")) return;

    jage::platform::ScopedTempDir dir("pf-m3-world");
    std::string err;
    JAGE_CHECK(sc::Project::create(dir.path(), "pf-m3-world", err));
    {
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(jage::platform::join(dir.path(), "scenes/main"), issues));
        sc::Entity& e0 = doc.create("LampA", {});
        e0.components["Transform"] = transform_val(12.0, 0.0, 20.0);
        e0.components["Light"] = light_val(40.0);
        sc::Entity& e1 = doc.create("Chunk1Lamp", {});
        e1.components["Transform"] = transform_val(84.0, 0.0, 20.0);
        e1.components["Light"] = light_val(25.0);
        JAGE_CHECK(doc.save(jage::platform::join(dir.path(), "scenes/main"), issues));
    }
    {
        sc::Project proj;
        JAGE_CHECK(proj.open(dir.path(), err));
        st::ConvertOptions o;
        o.scenes = {"main"};
        o.world = "w";
        o.cell = 64;
        o.grid_set = true;
        o.count_x = 2;
        o.count_z = 1;
        st::ConvertResult r;
        JAGE_CHECK(st::convert_to_world(proj, o, r, err) && r.units == 2);
    }
    {
        sc::Project proj;
        JAGE_CHECK(proj.open(dir.path(), err));
        if (proj.settings().type() != j::Type::Object) proj.settings() = j::Value(j::Object{});
        proj.settings().set("renderer", obj({{"scene_clipmap", j::Value("off")}}));
        JAGE_CHECK(proj.save(err));
    }

    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(dir.path(), err));
    JAGE_CHECK(s.run("world.open", obj({{"world", j::Value("w")}, {"x", j::Value(48.0)}, {"y", j::Value(10.0)}, {"z", j::Value(20.0)}, {"activate", j::Value(2.0)}, {"load", j::Value(2.0)}})).ok);
    JAGE_CHECK(s.open_scene("w/000_000", err) != nullptr);
    JAGE_CHECK(s.open_scene("w/001_000", err) != nullptr);
    s.set_active("w/000_000");

    // Part A: prefab.apply joined with an edit in another chunk; external edit to the prefab refuses undo without dropping the step.
    const sc::Entity* lamp_a = s.active()->doc->find_name("LampA");
    JAGE_CHECK(lamp_a != nullptr);
    if (lamp_a == nullptr) return;
    s.select({lamp_a->id}, lamp_a->id);
    JAGE_CHECK(s.run("prefab.create", obj({{"name", j::Value("Lamp")}})).ok);
    const sc::Entity* inst = s.active()->doc->find_name("LampA");
    JAGE_CHECK(inst != nullptr && inst->prefab != nullptr);
    if (inst == nullptr) return;
    const sc::LocalId inst_id = inst->id;

    for (const bool apply_first : {true, false}) {
        const double target_intensity = apply_first ? 190.0 : 260.0;
        s.set_active("w/000_000");
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(inst_id.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(target_intensity)}})).ok);

        const std::size_t c1_before = s.document("w/001_000")->doc->entity_count();
        const std::size_t mark = s.undo_mark();
        auto do_apply = [&] {
            s.set_active("w/000_000");
            return s.run("prefab.apply", obj({{"id", j::Value(inst_id.str())}})).ok;
        };
        auto do_chunk1 = [&] {
            s.set_active("w/001_000");
            return s.run("entity.create", obj({{"name", j::Value(apply_first ? "PeerA" : "PeerB")}})).ok;
        };
        JAGE_CHECK(apply_first ? (do_apply() && do_chunk1()) : (do_chunk1() && do_apply()));
        s.join_undo(mark);
        JAGE_CHECK(s.undo_mark() == mark + 1);
        JAGE_CHECK(s.document("w/001_000")->doc->entity_count() == c1_before + 1);

        // Externally remove the prefab's object file so FilesStep refuses undo with files=replace/leave/skip.
        sc::Document pf_disk;
        std::vector<sc::Issue> iss;
        JAGE_CHECK(s.project()->load_document("Lamp", pf_disk, iss, err) && !pf_disk.roots().empty());
        const std::string pf_obj = jage::platform::join(dir.path(), "prefabs/Lamp/objects/" + pf_disk.roots().front().str() + ".json");
        JAGE_CHECK(jage::platform::remove_file(pf_obj));

        // Refused undo must roll back w/001_000 and keep the joined step on the undo stack.
        const ed::CommandResult refused = s.run("edit.undo");
        JAGE_CHECK(!refused.ok && refused.error.find("files=") != std::string::npos);
        JAGE_CHECK(s.undo_mark() == mark + 1);
        JAGE_CHECK(s.document("w/001_000")->doc->entity_count() == c1_before + 1);
        JAGE_CHECK(s.document("w/000_000")->doc->find(inst_id)->prefab->overrides.empty());

        // Passing files=replace completes the kept step cleanly across both chunks.
        JAGE_CHECK(s.run("edit.undo", obj({{"files", j::Value("replace")}})).ok);
        JAGE_CHECK(s.undo_mark() == mark);
        JAGE_CHECK(s.document("w/001_000")->doc->entity_count() == c1_before);
        JAGE_CHECK(!s.document("w/000_000")->doc->find(inst_id)->prefab->overrides.empty());
    }

    // Part B: prefab.create joined with a chunk edit; colliding file on disk refuses redo without dropping the step.
    s.set_active("w/001_000");
    const sc::Entity* c1_lamp = s.active()->doc->find_name("Chunk1Lamp");
    JAGE_CHECK(c1_lamp != nullptr);
    if (c1_lamp == nullptr) return;
    const sc::LocalId c1_id = c1_lamp->id;
    const std::size_t c0_before = s.document("w/000_000")->doc->entity_count();
    const std::size_t mark_cr = s.undo_mark();
    s.set_active("w/000_000");
    JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value("JoinedPeer")}})).ok);
    s.set_active("w/001_000");
    s.select({c1_id}, c1_id);
    JAGE_CHECK(s.run("prefab.create", obj({{"name", j::Value("Post")}})).ok);
    s.join_undo(mark_cr);
    JAGE_CHECK(s.undo_mark() == mark_cr + 1);

    JAGE_CHECK(s.run("edit.undo").ok);
    JAGE_CHECK(!jage::platform::exists(dir.path() + "/prefabs/Post"));
    JAGE_CHECK(s.document("w/000_000")->doc->entity_count() == c0_before);

    // Block prefab.create redo with a colliding file at prefabs/Post/scene.json.
    JAGE_CHECK(jage::platform::create_directories(dir.path() + "/prefabs/Post"));
    JAGE_CHECK(jage::platform::write_text(dir.path() + "/prefabs/Post/scene.json", "{\"collision\":true}\n"));
    const ed::CommandResult redo_refused = s.run("edit.redo");
    JAGE_CHECK(!redo_refused.ok);
    JAGE_CHECK(s.document("w/000_000")->doc->entity_count() == c0_before);
    JAGE_CHECK(s.document("w/001_000")->doc->find(c1_id) != nullptr && s.document("w/001_000")->doc->find(c1_id)->prefab == nullptr);

    // Clearing the collision lets the kept joined redo step complete cleanly.
    JAGE_CHECK(jage::platform::remove_directory(dir.path() + "/prefabs/Post"));
    JAGE_CHECK(s.run("edit.redo").ok);
    JAGE_CHECK(s.document("w/000_000")->doc->entity_count() == c0_before + 1);
    const sc::Entity* c1_inst = s.document("w/001_000")->doc->find_name("Chunk1Lamp");
    JAGE_CHECK(c1_inst != nullptr && c1_inst->prefab != nullptr);
    JAGE_CHECK(jage::platform::exists(dir.path() + "/prefabs/Post/scene.json"));
}

// A prefab placed at a point stands there with its own rotation and scale, whichever component places its root.
JAGE_TEST(prefabs, a_placed_prefab_keeps_its_rotation_and_scale) {
    PrefabProject f("prefab-placed");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto numbers = [](const j::Value& component, const char* field) {
        std::vector<double> out;
        if (const j::Value* v = component.find(field); v != nullptr && v->type() == j::Type::Array) for (const j::Value& n : v->as_array()) out.push_back(n.as_double());
        return out;
    };
    const std::vector<double> turned{0, 0.6, 0, 0.8}, sized{2, 0.5, 3}, there{7, 1, -2};
    const auto list = [](const std::vector<double>& v) { j::Array a; for (const double n : v) a.emplace_back(n); return j::Value(std::move(a)); };
    const auto make = [&](const char* name, const char* type, j::Value value) {
        const sc::LocalId id = created_id(f.s.run("entity.create", obj({{"name", j::Value(name)}})));
        JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value(type)}, {"value", std::move(value)}})).ok);
        f.s.select({id}, id);
        const ed::CommandResult r = f.s.run("prefab.create", obj({{"name", j::Value(name)}}));
        JAGE_CHECK(r.ok);
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
    };
    make("Turned", "Transform", obj({{"position", vec3(4, 5, 6)}, {"rotation", list(turned)}, {"scale", list(sized)}}));
    {
        // prefab.create gives the root no rotation: a prefab turned in its own scene has one
        const std::string file = jage::platform::join(f.dir.path(), "prefabs/Turned");
        sc::Document prefab;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(prefab.load(file, issues) && prefab.roots().size() == 1);
        prefab.find(prefab.roots()[0])->components.at("Transform").set("rotation", list(turned));
        JAGE_CHECK(prefab.save(file, issues));
    }
    const std::vector<double> matrix{1, 0, 0, 0.5, 1, 0, 0, 0, 2, 4, 5, 6};  // sheared, which only an AffineTransform holds
    make("Sheared", "AffineTransform", obj({{"matrix", list(matrix)}}));
    const auto place = [&](const char* path) { return f.s.run("prefab.instantiate", obj({{"name", j::Value("Placed")}, {"path", j::Value(path)}, {"position", list(there)}})); };
    const auto component = [&](sc::LocalId id, const char* type) {
        const sc::Document& d = f.s.playing() ? *f.s.play_document() : *f.s.active()->doc;
        const sc::Entity* e = d.find(id);
        if (e == nullptr) return j::Value(j::Object{});
        const auto shown = ed::prefab_effective_root_components(f.s, *e);
        const auto it = shown.find(type);
        return it != shown.end() ? it->second : j::Value(j::Object{});
    };
    const auto stands = [&](sc::LocalId id) {
        const j::Value t = component(id, "Transform");
        const auto near = [](const std::vector<double>& is, const std::vector<double>& want) {
            return is.size() == want.size() && std::equal(is.begin(), is.end(), want.begin(), [](double x, double y) { return std::fabs(x - y) < 1e-6; });  // a Transform holds floats
        };
        const bool ok = near(numbers(t, "position"), there) && near(numbers(t, "rotation"), turned) && near(numbers(t, "scale"), sized);
        if (!ok) std::printf("    stands with %s\n", j::write(t).c_str());
        return ok;
    };
    const std::size_t count = f.s.active()->doc->entity_count();
    const sc::LocalId turned_id = created_id(place("prefabs/Turned"));
    JAGE_CHECK(turned_id.valid() && stands(turned_id) && f.s.primary() == turned_id);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.s.active()->doc->entity_count() == count);  // one step
    JAGE_CHECK(f.s.run("edit.redo").ok && stands(turned_id));
    std::vector<double> moved = matrix;
    std::copy(there.begin(), there.end(), moved.begin() + 9);
    const sc::LocalId sheared_id = created_id(place("prefabs/Sheared"));
    JAGE_CHECK(numbers(component(sheared_id, "AffineTransform"), "matrix") == moved && f.s.active()->doc->find(sheared_id)->components.count("Transform") == 0);
    // a drop of three into the view: they stand from the point on along +x, one on the earth stays there, all one step
    make("Earth", "Transform", transform_val(0, 0, 0));
    {
        const std::string file = jage::platform::join(f.dir.path(), "prefabs/Earth");
        sc::Document prefab;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(prefab.load(file, issues) && prefab.roots().size() == 1);
        prefab.find(prefab.roots()[0])->components["WorldPosition"] = world_pos_val(6378137, 100, 200);
        JAGE_CHECK(prefab.save(file, issues));
    }
    const std::size_t undropped = f.s.active()->doc->entity_count();
    const ed::CommandResult dropped = f.s.run("asset.place", obj({{"prefabs", j::Value(j::Array{j::Value("prefabs/Turned"), j::Value("prefabs/Sheared"), j::Value("prefabs/Earth")})}, {"position", list(there)}}));
    if (!dropped.ok) std::printf("    %s\n", dropped.error.c_str());
    JAGE_CHECK(dropped.ok && f.s.active()->doc->entity_count() == undropped + 3);
    if (dropped.ok) {
        const j::Array& made = dropped.value.find("created")->as_array();
        const auto id = [&](std::size_t i) { return sc::LocalId::parse(made[i].as_string()); };
        std::vector<double> beside = moved;
        beside[9] += 1.5;
        JAGE_CHECK(stands(id(0)) && numbers(component(id(1), "AffineTransform"), "matrix") == beside);
        JAGE_CHECK(numbers(component(id(2), "WorldPosition"), "ecef") == std::vector<double>({6378137, 100, 200}) && numbers(component(id(2), "Transform"), "position") == std::vector<double>({0, 0, 0}));
        JAGE_CHECK(f.s.run("edit.undo").ok && f.s.active()->doc->entity_count() == undropped);
    }
    // copies of the instances pasted at a point: the same
    const sc::LocalId plain = created_id(f.s.run("prefab.instantiate", obj({{"name", j::Value("Plain")}, {"path", j::Value("prefabs/Turned")}})));
    f.s.select({plain}, plain);
    JAGE_CHECK(f.s.active()->doc->find(plain)->components.count("Transform") == 0 && f.s.run("entity.copy").ok);
    JAGE_CHECK(f.s.run("entity.paste", obj({{"position", list(there)}})).ok && f.s.primary() != plain && stands(f.s.primary()));
    f.s.select({sheared_id}, sheared_id);
    JAGE_CHECK(f.s.run("entity.copy").ok && f.s.run("entity.paste", obj({{"position", list(there)}})).ok);
    JAGE_CHECK(f.s.primary() != sheared_id && numbers(component(f.s.primary(), "AffineTransform"), "matrix") == moved);
    // while the game runs the played scene takes it, the edited one stays
    const std::size_t edited = f.s.active()->doc->entity_count();
    JAGE_CHECK(f.s.run("play.start").ok);
    const std::size_t played = f.s.play_document()->entity_count();
    const sc::LocalId in_play = created_id(place("prefabs/Turned"));
    JAGE_CHECK(in_play.valid() && f.s.play_document()->entity_count() == played + 1 && stands(in_play));
    JAGE_CHECK(f.s.run("entity.paste", obj({{"position", list(there)}})).ok && f.s.play_document()->entity_count() == played + 2);
    JAGE_CHECK(f.s.active()->doc->entity_count() == edited && f.s.run("play.stop").ok && f.s.active()->doc->entity_count() == edited);
    f.s.shutdown();
}

// Bug: these commands gave an instance that its prefab places a default Transform, and a body the prefab's Collider anew.
JAGE_TEST(prefabs, a_command_that_adds_a_component_leaves_an_instance_where_its_prefab_places_it) {
    PrefabProject f("prefab-add-in-place");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const sc::LocalId crate = f.add_lit_entity("Crate", 0, 0, 0, 5);
    f.s.select({crate}, crate);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Crate")}})).ok);
    {
        const std::string file = jage::platform::join(f.dir.path(), "prefabs/Crate");
        sc::Document prefab;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(prefab.load(file, issues));
        sc::Entity& root = *prefab.find(prefab.roots()[0]);
        root.components["Transform"] = transform_val(10, 2, -4);
        root.components["Collider"] = obj({{"shape", j::Value("Sphere")}, {"size", vec3(3, 3, 3)}});
        root.components["VirtualCamera"] = obj({{"priority", j::Value(static_cast<std::int64_t>(7))}});
        JAGE_CHECK(prefab.save(file, issues));
    }
    struct Row { const char* command; const char* id; j::Object more; const char* adds; const char* keeps; };
    const j::Value line(j::Array{vec3(0, 0, 0), vec3(4, 0, 0)});
    const Row rows[] = {
        {"physics.collider.add", "id", {{"shape", j::Value("Box")}}, "Collider", ""},
        {"physics.body.add", "id", {}, "RigidBody", "Collider"},
        {"buoyant.add", "id", {}, "Buoyant", "Collider"},
        {"nav.agent.add", "id", {}, "NavAgent", "Collider"},
        {"spline.add", "entity", {{"points", line}}, "Spline", "Collider"},
        {"water.add", "id", {{"size", vec3(4, 1, 4)}}, "Water", "Collider"},
        {"water.excluder.add", "id", {{"size", vec3(4, 4, 4)}}, "WaterExcluder", "Collider"},
        {"character.volume", "id", {{"mode", j::Value("Climb")}}, "CharacterVolume", "Collider"},
        {"camera.rig", "id", {}, "CameraRig", "VirtualCamera"},
    };
    for (const Row& row : rows) {
        const sc::LocalId id = created_id(f.s.run("prefab.instantiate", obj({{"name", j::Value(row.adds)}, {"path", j::Value("prefabs/Crate")}})));
        const auto place = [&] { return ed::prefab_world_matrix(f.s, *f.s.active()->doc, id).transform_point({}); };
        JAGE_CHECK(id.valid() && f.s.active()->doc->find(id)->components.count("Transform") == 0 && near(static_cast<double>(place().x), 10));
        j::Object args{{row.id, j::Value(id.str())}};
        for (const auto& [name, value] : row.more) args.emplace_back(name, value);
        const ed::CommandResult r = f.s.run(row.command, j::Value(std::move(args)));
        const sc::Entity& e = *f.s.active()->doc->find(id);
        const jage::schema::Vec3 at = place();
        const bool stays = near(static_cast<double>(at.x), 10) && near(static_cast<double>(at.y), 2) && near(static_cast<double>(at.z), -4);
        const bool kept = *row.keeps == '\0' || e.components.count(row.keeps) == 0;
        if (!r.ok || !stays || !kept) std::printf("    %s: %s, stands at %g %g %g%s\n", row.command, r.ok ? "done" : r.error.c_str(), static_cast<double>(at.x), static_cast<double>(at.y), static_cast<double>(at.z), kept ? "" : ", a component of the prefab is written anew");
        JAGE_CHECK(r.ok && stays && kept && e.components.count(row.adds) == 1);
    }
    f.s.shutdown();
}

JAGE_TEST(prefabs, a_copy_pasted_at_a_point_stands_there_whatever_placed_the_original) {
    PrefabProject f("prefab-paste-here");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const sc::LocalId crate = f.add_lit_entity("Crate", 0, 0, 0, 5);
    f.s.select({crate}, crate);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Crate")}})).ok);
    {
        // the prefab's own file places its root, the instances say nothing
        const std::string file = jage::platform::join(f.dir.path(), "prefabs/Crate");
        sc::Document prefab;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(prefab.load(file, issues));
        prefab.find(prefab.roots()[0])->components["Transform"] = transform_val(10, 0, 0);
        JAGE_CHECK(prefab.save(file, issues));
    }
    const auto instance = [&](const char* name) { return created_id(f.s.run("prefab.instantiate", obj({{"name", j::Value(name)}, {"path", j::Value("prefabs/Crate")}}))); };
    const auto paste = [&](sc::LocalId id) {
        f.s.select({id}, id);
        JAGE_CHECK(f.s.run("entity.copy").ok);
        return f.s.run("entity.paste", obj({{"position", vec3(7, 1, -2)}}));
    };
    const auto world = [&](sc::LocalId id) { return ed::prefab_world_matrix(f.s, *f.s.active()->doc, id).transform_point({}); };
    const auto there = [&](const ed::CommandResult& r) {
        JAGE_CHECK(r.ok);
        if (!r.ok) return false;
        const jage::schema::Vec3 p = world(f.s.primary());
        const bool ok = near(static_cast<double>(p.x), 7) && near(static_cast<double>(p.y), 1) && near(static_cast<double>(p.z), -2);
        if (!ok) std::printf("    the copy stands at %g %g %g\n", static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z));
        return ok;
    };
    // an override of the root's place
    const sc::LocalId moved = instance("Moved");
    JAGE_CHECK(f.s.apply(sc::cmd_set_override(moved, "Transform/position", vec3(3, 3, 3))).ok && f.s.apply(sc::cmd_set_override(moved, "Light/intensity", j::Value(42.0))).ok);
    JAGE_CHECK(there(paste(moved)));
    const sc::Entity* copy = f.s.active()->doc->find(f.s.primary());
    JAGE_CHECK(copy->prefab != nullptr && copy->prefab->overrides.size() == 1 && copy->prefab->overrides[0].path == "Light/intensity");
    // a child of an instance that its prefab places
    const sc::LocalId parent = instance("Parent");
    JAGE_CHECK(f.s.active()->doc->find(parent)->components.count("Transform") == 0 && near(static_cast<double>(world(parent).x), 10));
    JAGE_CHECK(there(paste(f.add_lit_entity("Child", 1, 0, 0, 5, parent))));
    // a place on the earth is not moved without a word
    const sc::LocalId geo = f.add_lit_entity("Geo", 0, 0, 0, 5);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(geo.str())}, {"type", j::Value("WorldPosition")}, {"value", world_pos_val(6378137, 0, 0)}})).ok);
    const std::size_t count = f.s.active()->doc->entity_count();
    const ed::CommandResult refused = paste(geo);
    JAGE_CHECK(!refused.ok && refused.error.find("geo.place") != std::string::npos && f.s.active()->doc->entity_count() == count);
    // an id in use is no new instance
    JAGE_CHECK(!f.s.run("prefab.instantiate", obj({{"name", j::Value("Twice")}, {"path", j::Value("prefabs/Crate")}, {"id", j::Value(moved.str())}})).ok && f.s.active()->doc->find(moved)->name == "Moved");
    // in Play the answer names the copies
    f.s.select({moved}, moved);
    JAGE_CHECK(f.s.run("entity.copy").ok && f.s.run("play.start").ok);
    const ed::CommandResult in_play = f.s.run("entity.paste", obj({{"position", vec3(7, 1, -2)}}));
    const j::Value* made = in_play.value.find("copies");
    JAGE_CHECK(in_play.ok && made != nullptr && made->as_array().size() == 1 && f.s.play_document()->find(sc::LocalId::parse(made->as_array()[0].as_string())) != nullptr);
    f.s.shutdown();
}

namespace {
// Instances that say nothing of their place: the prefab's root stands at (10, 0, 0), turned a quarter about y, which takes z to x.
struct PlacedByPrefab : PrefabProject {
    using PrefabProject::PrefabProject;
    bool make() {
        const sc::LocalId crate = add_lit_entity("Crate", 0, 0, 0, 5);
        s.select({crate}, crate);
        if (!s.run("prefab.create", obj({{"name", j::Value("Crate")}})).ok) return false;
        const std::string file = jage::platform::join(dir.path(), "prefabs/Crate");
        sc::Document prefab;
        std::vector<sc::Issue> issues;
        if (!prefab.load(file, issues)) return false;
        const double h = std::sqrt(0.5);
        prefab.find(prefab.roots()[0])->components["Transform"] = obj({{"position", vec3(10, 0, 0)}, {"rotation", j::Value(j::Array{j::Value(0.0), j::Value(h), j::Value(0.0), j::Value(h)})}, {"scale", vec3(1, 1, 1)}});
        const bool saved = prefab.save(file, issues);
        s.touch_prefabs();
        return saved;
    }
    sc::LocalId instance(const char* name) { return created_id(s.run("prefab.instantiate", obj({{"name", j::Value(name)}, {"path", j::Value("prefabs/Crate")}}))); }
    bool local(sc::LocalId id, double x, double y, double z) {
        const auto& own = s.active()->doc->find(id)->components;
        const auto it = own.find("Transform");
        const j::Value* at = it != own.end() ? it->second.find("position") : nullptr;
        if (at == nullptr) { std::printf("    no place of its own\n"); return false; }
        const bool stands = near(at->as_array()[0].as_double(), x) && near(at->as_array()[1].as_double(), y) && near(at->as_array()[2].as_double(), z);
        if (!stands) std::printf("    stands at %g %g %g in its parent, not at %g %g %g\n", at->as_array()[0].as_double(), at->as_array()[1].as_double(), at->as_array()[2].as_double(), x, y, z);
        return stands;
    }
};
// `move` puts an entity under a parent, or at the top; every object keeps its place in the world.
void places_stay(PlacedByPrefab& f, const std::function<bool(sc::LocalId, sc::LocalId)>& move) {
    JAGE_CHECK(f.ok && f.make());
    const sc::LocalId crate = f.instance("Placed");
    JAGE_CHECK(f.s.active()->doc->find(crate)->components.count("Transform") == 0);
    // in the world a child at (1, 0, 2) of the turned crate stands at (12, 0, -1)
    const sc::LocalId child = f.add_lit_entity("Child", 1, 0, 2, 5, crate);
    JAGE_CHECK(move(child, {}) && f.local(child, 12, 0, -1));
    JAGE_CHECK(move(child, crate) && f.local(child, 1, 0, 2));
    // the instance itself takes its prefab's place along, or the override's
    const sc::LocalId shelf = f.add_lit_entity("Shelf", 0, 0, 5, 5), other = f.instance("Moved");
    JAGE_CHECK(f.s.apply(sc::cmd_set_override(other, "Transform/position", vec3(3, 3, 3))).ok);
    JAGE_CHECK(move(crate, shelf) && f.local(crate, 10, 0, -5));
    JAGE_CHECK(move(other, shelf) && f.local(other, 3, 3, -2) && f.s.active()->doc->find(other)->prefab->overrides.empty());
    JAGE_CHECK(f.s.run("edit.undo").ok && f.s.active()->doc->find(other)->prefab->overrides.size() == 1);
    f.s.shutdown();
}
}  // namespace

JAGE_TEST(prefabs, reparenting_keeps_the_place_an_instance_has_from_its_prefab) {
    PlacedByPrefab f("prefab-place-reparent");
    places_stay(f, [&](sc::LocalId id, sc::LocalId parent) { return f.s.run("entity.reparent", obj({{"id", j::Value(id.str())}, {"parent", j::Value(parent.valid() ? parent.str() : std::string())}})).ok; });
}

JAGE_TEST(prefabs, a_drop_in_the_hierarchy_keeps_the_place_an_instance_has_from_its_prefab) {
    PlacedByPrefab f("prefab-place-drop");
    places_stay(f, [&](sc::LocalId id, sc::LocalId parent) { return f.s.run("entity.move", obj({{"ids", j::Value(j::Array{j::Value(id.str())})}, {"parent", j::Value(parent.valid() ? parent.str() : std::string())}})).ok; });
}

// The Scene view's matrix is kept between frames: a prefab that changes moves what stands in its instances.
JAGE_TEST(prefabs, the_move_gizmo_stands_on_a_child_of_an_instance_its_prefab_places_and_follows_the_pointer) {
    PlacedByPrefab f("prefab-place-gizmo");
    JAGE_CHECK(f.ok && f.make());
    const sc::LocalId child = f.add_lit_entity("Child", 1, 0, 2, 5, f.instance("Placed"));
    constexpr float kW = 800, kH = 600;
    JAGE_CHECK(f.s.run("view.camera", obj({{"x", j::Value(12.0)}, {"y", j::Value(2.0)}, {"z", j::Value(8.0)}, {"yaw", j::Value(0.0)}, {"pitch", j::Value(-0.2)}, {"fov", j::Value(60.0)}})).ok);
    f.s.select({child}, child);
    JAGE_CHECK(f.s.run("tool.move").ok);
    const auto stands = [&](double x, double y, double z) {
        const ed::GizmoFrame g = ed::gizmo_frame(f.s, kW, kH);
        const bool ok = g.valid && near(static_cast<double>(g.origin[0]), x) && near(static_cast<double>(g.origin[1]), y) && near(static_cast<double>(g.origin[2]), z);
        if (!ok) std::printf("    the gizmo stands at %g %g %g\n", static_cast<double>(g.origin[0]), static_cast<double>(g.origin[1]), static_cast<double>(g.origin[2]));
        return ok;
    };
    JAGE_CHECK(stands(12, 0, -1));
    const auto screen = [&](float x, float y, float z) { const float w[3] = {x, y, z}; float sx = 0, sy = 0, d = 0; JAGE_CHECK(ed::world_to_view(f.s.camera, kW, kH, w, sx, sy, d)); return std::array<double, 2>{static_cast<double>(sx), static_cast<double>(sy)}; };
    const float grip = 0.6f * ed::gizmo_frame(f.s, kW, kH).size;
    const auto from = screen(12 + grip, 0, -1), to = screen(13 + grip, 0, -1);
    JAGE_CHECK(f.s.run("gizmo.drag", obj({{"handle", j::Value("move-x")}, {"x0", j::Value(from[0])}, {"y0", j::Value(from[1])}, {"x", j::Value(to[0])}, {"y", j::Value(to[1])}, {"width", j::Value(static_cast<double>(kW))}, {"height", j::Value(static_cast<double>(kH))}})).ok);
    JAGE_CHECK(f.local(child, 1, 0, 3) && stands(13, 0, -1));
    const std::string file = jage::platform::join(f.dir.path(), "prefabs/Crate");
    sc::Document prefab;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(prefab.load(file, issues));
    prefab.find(prefab.roots()[0])->components["Transform"] = transform_val(20, 0, 0);
    JAGE_CHECK(prefab.save(file, issues));
    f.s.touch_prefabs("prefabs/Crate");
    JAGE_CHECK(stands(21, 0, 3));
    f.s.shutdown();
}

JAGE_TEST(prefabs, a_menu_opened_in_another_scene_changes_nothing) {
    PrefabProject f("prefab-menu-scene");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const auto crate = [&] {
        const sc::LocalId id = f.add_lit_entity("Crate", 0, 0, 0, 5);
        f.s.select({id}, id);
        return id;
    };
    const sc::LocalId here = crate();
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Crate")}})).ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(here.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(99.0)}})).ok && f.s.run("scene.save").ok);
    const std::string first = f.s.active()->name;
    // the other scene holds an instance with a change of its own under the same id
    JAGE_CHECK(f.s.run("scene.new", obj({{"name", j::Value("other")}})).ok);
    if (f.s.active()->doc->find(here) != nullptr) JAGE_CHECK(f.s.run("entity.delete", obj({{"id", j::Value(here.str())}})).ok);  // a new scene brings entities of its own
    JAGE_CHECK(f.s.run("prefab.instantiate", obj({{"name", j::Value("Theirs")}, {"path", j::Value("prefabs/Crate")}, {"id", j::Value(here.str())}})).ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(here.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(50.0)}})).ok && f.s.run("scene.save").ok);
    const std::string other = f.s.active()->name;
    JAGE_CHECK(other != first && f.s.run("scene.activate", obj({{"name", j::Value(first)}})).ok);
    f.s.select({here}, here);
    ed::EntityMenu menu;
    menu.id = here;
    int renames = 0, asked = 0;
    menu.rename = [&] { ++renames; };
    menu.choose = [&](std::string_view command, const j::Value& params) { ++asked; (void)f.s.run(command, params); };
    const std::vector<jage::ui::MenuItem> items = ed::entity_menu_items(f.s, menu);
    const std::function<const jage::ui::MenuItem*(const std::vector<jage::ui::MenuItem>&, std::string_view)> find = [&](const std::vector<jage::ui::MenuItem>& in, std::string_view name) -> const jage::ui::MenuItem* {
        for (const jage::ui::MenuItem& m : in) { if (m.name == name) return &m; if (const jage::ui::MenuItem* deep = find(m.items, name)) return deep; }
        return nullptr;
    };
    const jage::ui::MenuItem* apply = find(items, "prefab.apply");
    const jage::ui::MenuItem* rename = find(items, "rename");
    JAGE_CHECK(apply != nullptr && apply->enabled && rename != nullptr && rename->enabled);
    if (apply == nullptr || rename == nullptr) return;
    JAGE_CHECK(f.s.run("scene.activate", obj({{"name", j::Value(other)}})).ok);
    f.s.select({here}, here);
    const auto files = project_file_hashes(f.dir.path());
    const auto pressed = [&](const jage::ui::MenuItem& m) {
        f.s.clear_console();
        m.run();
        std::uint32_t said = 0;
        for (const ed::ConsoleEntry& c : f.s.console()) if (c.message.find("the menu was opened in " + first) != std::string::npos) said += c.count;
        return said;
    };
    JAGE_CHECK(pressed(*apply) == 1 && project_file_hashes(f.dir.path()) == files);
    JAGE_CHECK(pressed(*rename) == 1 && renames == 0 && asked == 0 && f.s.active()->doc->find(here)->name == "Theirs");
    // back in its own scene the menu works
    JAGE_CHECK(f.s.run("scene.activate", obj({{"name", j::Value(first)}})).ok);
    f.s.select({here}, here);
    JAGE_CHECK(pressed(*rename) == 0 && renames == 1 && pressed(*apply) == 0 && project_file_hashes(f.dir.path()) != files);
    f.s.shutdown();
}

// Two changes of a prefab in quick succession, and a chunk opened while its bake runs: the view ends with the newest prefab.
JAGE_TEST(prefabs, a_bake_that_ends_late_never_leaves_an_older_prefab_in_the_streamed_world) {
    if (!jage::test::require_native_backend("editor prefab streamed world")) return;
    jage::platform::ScopedTempDir dir("pf-late-bake");
    std::string err;
    JAGE_CHECK(sc::Project::create(dir.path(), "pf-late-bake", err));
    {
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(jage::platform::join(dir.path(), "scenes/main"), issues));
        sc::Entity& near_marker = doc.create("Chunk0Anchor", {});
        near_marker.components["Transform"] = transform_val(10.0, 0.0, 20.0);
        sc::Entity& lamp = doc.create("Lamp", {});
        lamp.components["Transform"] = transform_val(90.0, 0.0, 20.0);
        lamp.components["Light"] = light_val(30.0);
        // the seam that breaks a listing off is asked from the second name on
        sc::Entity& beside = doc.create("Beside", {});
        beside.components["Transform"] = transform_val(92.0, 0.0, 20.0);
        JAGE_CHECK(doc.save(jage::platform::join(dir.path(), "scenes/main"), issues));
        sc::Project proj;
        JAGE_CHECK(proj.open(dir.path(), err));
        st::ConvertOptions o;
        o.scenes = {"main"};
        o.world = "w";
        o.cell = 64;
        o.grid_set = true;
        o.count_x = 2;
        o.count_z = 1;
        st::ConvertResult r;
        JAGE_CHECK(st::convert_to_world(proj, o, r, err));
        if (proj.settings().type() != j::Type::Object) proj.settings() = j::Value(j::Object{});
        proj.settings().set("renderer", obj({{"scene_clipmap", j::Value("off")}}));
        JAGE_CHECK(proj.save(err));
    }
    const j::Value at = obj({{"world", j::Value("w")}, {"x", j::Value(50.0)}, {"y", j::Value(10.0)}, {"z", j::Value(20.0)}, {"activate", j::Value(2.0)}, {"load", j::Value(2.0)}});
    std::uint64_t instance = 0;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(dir.path(), err) && s.run("world.open", at).ok);
        ed::OpenDocument* c1 = s.load_scene("w/001_000", false, err);
        JAGE_CHECK(c1 != nullptr);
        if (c1 == nullptr) return;
        s.set_active("w/001_000");
        for (const sc::LocalId id : c1->doc->roots()) if (c1->doc->find(id)->name == "Lamp") s.select({id}, id);
        const ed::CommandResult made = s.run("prefab.create", obj({{"name", j::Value("Lamp")}}));
        JAGE_CHECK(made.ok);
        if (!made.ok) return;
        instance = c1->doc->find(created_id(made))->stable;
        JAGE_CHECK(s.run("scene.save-all").ok && s.run("world.close").ok);
    }
    static std::atomic<bool> closed{false};
    static std::atomic<int> begun{0};
    static std::atomic<std::uint32_t> held{st::kNoChunk};  // the lamp's chunk: the one beside it bakes at the same time
    struct Unhook { ~Unhook() { closed = false; ed::StreamedWorld::bake_ends = nullptr; } };
    const Unhook unhook;
    ed::StreamedWorld::bake_ends = [](std::uint32_t unit) { if (unit == held.load() && begun.fetch_add(1) == 0) while (closed.load()) jage::platform::sleep_ns(200'000); };
    ed::Session s;
    s.autosave_enabled = false;
    s.open_world_in_background = s.frame_loop = true;
    JAGE_CHECK(s.open_project(dir.path(), err) && s.run("world.open", at).ok);
    const jage::test::HangDeadline deadline(120.0);
    const auto one = [&] { s.tick(1.0f / 60.0f); if (s.world_editing() != nullptr) JAGE_CHECK(ed::scene_view(s).render_now(err, false)); };
    const auto settled = [&] { const ed::StreamedWorld* w = ed::scene_view(s).streamed(); return w != nullptr && w->settled() && !w->edits_waiting(); };
    while (!settled() && deadline.open()) one();
    const ed::StreamedWorld* const streamed = ed::scene_view(s).streamed();
    JAGE_CHECK(streamed != nullptr);
    if (streamed == nullptr) return;
    held = streamed->document_unit("w/001_000");
    sc::PrefabCache cache;
    const sc::Document* lamp = s.prefab_loader(cache)("prefabs/Lamp");
    JAGE_CHECK(lamp != nullptr && !lamp->roots().empty());
    if (lamp == nullptr || lamp->roots().empty()) return;
    const sc::LocalId root = lamp->roots()[0];
    const std::uint64_t row = sc::instance_stable_id(instance, lamp->find(root)->stable);
    const auto change = [&](double intensity) {
        JAGE_CHECK(s.run("prefab.open", obj({{"path", j::Value("prefabs/Lamp")}})).ok);
        while (s.commands_wait() && deadline.open()) { s.tick(0); jage::platform::sleep_ns(1'000'000); }
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(root.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(intensity)}})).ok);
        JAGE_CHECK(s.run("prefab.back").ok);
    };
    const auto shown = [&] {
        const jage::ecs::World* world = ed::scene_view(s).stream_world();
        if (world == nullptr) return -1.0;
        const double of_row = light_intensity_in_world(*world, row);
        return of_row > 0 ? of_row : light_intensity_in_world(*world, instance);
    };
    JAGE_CHECK(near(shown(), 30.0) && s.document("w/001_000") == nullptr);
    const auto hold_one = [&] { closed = true; begun = 0; };
    hold_one();
    // Bug: a chunk whose objects could not be listed when a prefab changed passed for one without an instance, and it showed the prefab of before
    static std::atomic<int> looks{0};
    jage::platform::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/w/chunks/001_000/objects") && looks.fetch_add(1) == 0; });
    change(100.0);
    while (begun.load() == 0 && deadline.open()) one();
    jage::platform::detail::set_listing_fault(nullptr);
    JAGE_CHECK(looks.load() != 0);
    change(200.0);
    for (int i = 0; i < 60; ++i) one();
    closed = false;
    while (!settled() && deadline.open()) one();
    JAGE_CHECK(near(shown(), 200.0) && s.document("w/001_000") == nullptr);
    hold_one();
    change(300.0);
    while (begun.load() == 0 && deadline.open()) one();
    JAGE_CHECK(s.load_scene("w/001_000", false, err) != nullptr);
    for (int i = 0; i < 10; ++i) one();
    closed = false;
    while (!settled() && deadline.open()) one();
    JAGE_CHECK(near(shown(), 300.0));
    s.shutdown();
}

namespace {
using ed::test::ThreadReads;
using ed::test::thread_reads;

// An editor window's session on a project, frame by frame.
struct PrefabWindow {
    struct Pool { bool own = !jage::jobs::started(); Pool() { if (own) jage::jobs::start(); } ~Pool() { if (own) jage::jobs::stop(); } } pool;
    ed::Session s;
    std::string error;
    jage::test::HangDeadline deadline{120.0};
    bool ok = false;

    explicit PrefabWindow(const std::string& folder) {
        s.autosave_enabled = false;
        s.open_world_in_background = s.frame_loop = true;
        ok = s.open_project(folder, error);
    }
    ~PrefabWindow() { s.shutdown(); }
    // A command that waits for a scene's files, until it ran.
    bool ran(std::string_view command, const j::Value& params) {
        if (!s.run(command, params).ok) return false;
        while (s.commands_wait() && deadline.open()) { frame(); jage::platform::sleep_ns(1'000'000); }
        return !s.commands_wait();
    }
    void frame() {
        s.tick(1.0f / 60.0f);
        if (s.world_editing() != nullptr) JAGE_CHECK(ed::scene_view(s).render_now(error, false));
        else JAGE_CHECK(ed::edit_mirror(s).sync(error));
    }
    bool busy() {
        const ed::StreamedWorld* const w = ed::scene_view(s).streamed();
        return s.background_running("prefabs.read") || s.world_checking() || (s.world_editing() != nullptr && (w == nullptr || !w->settled() || w->edits_waiting()));
    }
    ThreadReads frames(int at_least = 5) {
        ThreadReads all;
        for (int i = 0; (i < at_least || busy()) && deadline.open(); ++i) {
            all += thread_reads([&] { frame(); });
            jage::platform::sleep_ns(1'000'000);
        }
        return all;
    }
    // The edit and the frames after it.
    ThreadReads edit(const char* what, std::string_view command, const j::Value& params) {
        ed::CommandResult r;
        ThreadReads all = thread_reads([&] { r = s.run(command, params); });
        while (r.later && deadline.open()) {
            all += thread_reads([&] { frame(); });
            jage::platform::sleep_ns(1'000'000);
            const auto later = r.later;
            ed::CommandResult out;
            bool over = false;
            all += thread_reads([&] { over = later(s, out); });
            if (over) r = std::move(out);
        }
        if (!r.ok) std::printf("    %s\n", r.error.c_str());
        JAGE_CHECK(r.ok);
        all += frames();
        std::printf("    %s: %zu prefabs, %zu files and %zu folders read on the window's thread\n", what, all.documents, all.files, all.folders);
        return all;
    }
    double light(std::uint64_t stable) {
        const jage::ecs::World* const w = s.world_editing() != nullptr ? ed::scene_view(s).stream_world() : ed::edit_mirror(s).world();
        return w != nullptr ? light_intensity_in_world(*w, stable) : -1.0;
    }
};

j::Value field_of(sc::LocalId id, std::string_view type, std::string_view field, j::Value value) {
    return obj({{"id", j::Value(id.str())}, {"type", j::Value(std::string(type))}, {"field", j::Value(std::string(field))}, {"value", std::move(value)}});
}

// A lamp, a street that holds one, and a prefab no scene names; the instances of the first two stand in the active scene.
struct Street { std::uint64_t lamp = 0, street = 0, lamp_in_street = 0; };
Street make_street(ed::Session& s, double x) {
    const auto lit = [&](std::string_view name, double at) {
        const sc::LocalId id = created_id(s.run("entity.create", obj({{"name", j::Value(std::string(name))}})));
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Transform")}, {"value", transform_val(at, 0, 20)}})).ok);
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value("Light")}, {"value", light_val(30.0)}})).ok);
        return id;
    };
    const auto prefab = [&](std::string_view name, std::vector<sc::LocalId> of) {
        s.select(of, of.front());
        const ed::CommandResult r = s.run("prefab.create", obj({{"name", j::Value(std::string(name))}}));
        JAGE_CHECK(r.ok);
        return created_id(r);
    };
    (void)s.run("entity.delete", obj({{"id", j::Value(prefab("Far", {lit("Far", x)}).str())}}));
    const sc::LocalId inner = prefab("Lamp", {lit("Lamp", x)});
    const sc::LocalId street = prefab("Street", {inner, lit("Post", x + 1)});
    const ed::CommandResult placed = s.run("prefab.instantiate", obj({{"name", j::Value("Lamp")}, {"path", j::Value("prefabs/Lamp")}, {"position", vec3(x, 0, 25)}}));
    JAGE_CHECK(placed.ok);
    Street out;
    const sc::Document& doc = *s.active()->doc;
    if (const sc::Entity* e = doc.find(created_id(placed))) out.lamp = e->stable;
    if (const sc::Entity* e = doc.find(street)) out.street = e->stable;
    sc::PrefabCache cache;
    if (const sc::Document* d = s.prefab_loader(cache)("prefabs/Street"))
        for (const sc::LocalId id : d->all()) if (d->find(id)->prefab != nullptr) out.lamp_in_street = sc::instance_stable_id(out.street, d->find(id)->stable);
    JAGE_CHECK(out.lamp != 0 && out.street != 0 && out.lamp_in_street != 0);
    return out;
}
sc::LocalId of_stable(const ed::Session& s, std::uint64_t stable) {
    for (const sc::LocalId id : s.active()->doc->all()) if (s.active()->doc->find(id)->stable == stable) return id;
    return {};
}
// Another program gives the lamp's file another light.
void write_lamp(const std::string& folder, double intensity) {
    sc::Document lamp;
    std::vector<sc::Issue> issues;
    const std::string at = jage::platform::join(folder, "prefabs/Lamp");
    JAGE_CHECK(lamp.load(at, issues) && !lamp.roots().empty());
    if (lamp.roots().empty()) return;
    lamp.find(lamp.roots()[0])->components["Light"] = light_val(intensity);
    JAGE_CHECK(lamp.save(at, issues));
}
}  // namespace

// Bug: each edit of an instance read its prefabs' files again on the window's thread, several times over.
JAGE_TEST(prefabs, an_edit_of_an_instance_reads_no_file_on_the_windows_thread) {
    PrefabProject f("pf-held");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const Street street = make_street(f.s, 10);
    std::string error;
    JAGE_CHECK(f.s.save_all(error));
    f.s.shutdown();
    PrefabWindow w(f.dir.path());
    ed::Session& s = w.s;
    JAGE_CHECK(w.ok && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr) return;
    (void)w.frames();
    const sc::LocalId lamp = of_stable(s, street.lamp), whole = of_stable(s, street.street);
    JAGE_CHECK(lamp.valid() && whole.valid() && near(w.light(street.lamp), 30.0) && near(w.light(street.lamp_in_street), 30.0));
    JAGE_CHECK(w.edit("a value", "property.set", field_of(lamp, "Light", "intensity", j::Value(50.0))).none() && near(w.light(street.lamp), 50.0));
    JAGE_CHECK(w.edit("a move", "property.set", field_of(whole, "Transform", "position", vec3(12, 0, 20))).none());
    JAGE_CHECK(w.edit("its undo", "edit.undo", obj({})).none());
    JAGE_CHECK(w.edit("the undo of the value", "edit.undo", obj({})).none() && near(w.light(street.lamp), 30.0));
    JAGE_CHECK(w.edit("a delete", "entity.delete", obj({{"id", j::Value(whole.str())}})).none() && w.light(street.lamp_in_street) < 0);
    JAGE_CHECK(w.edit("its undo", "edit.undo", obj({})).none() && near(w.light(street.lamp_in_street), 30.0));

    // the prefab closed with changes nobody saved: its instances go back to its files
    JAGE_CHECK(w.ran("prefab.open", obj({{"path", j::Value("prefabs/Lamp")}})) && s.active()->name == "Lamp");
    const sc::LocalId root = s.active()->doc->roots()[0];
    JAGE_CHECK(s.run("property.set", field_of(root, "Light", "intensity", j::Value(70.0))).ok && s.run("scene.activate", obj({{"name", j::Value("main")}})).ok);
    (void)w.frames();
    JAGE_CHECK(near(w.light(street.lamp), 70.0) && near(w.light(street.lamp_in_street), 70.0));
    s.watch_in_background = true;  // the close of a window leaves what it gives up to a job
    JAGE_CHECK(w.edit("a close without a save", "scene.close", obj({{"name", j::Value("Lamp")}, {"discard", j::Value(true)}})).none());
    s.watch_in_background = false;
    JAGE_CHECK(s.active()->name == "main" && near(w.light(street.lamp), 30.0) && near(w.light(street.lamp_in_street), 30.0));
    s.finish_background();
    const std::vector<ed::KeptEntry> kept = s.kept_versions();
    for (const ed::KeptEntry& e : kept) std::printf("    kept: %s of %s, %s\n", e.id.c_str(), e.document.c_str(), e.what.c_str());
    JAGE_CHECK(!kept.empty() && kept[0].document == "Lamp" && jage::platform::exists(jage::platform::join(f.dir.path(), "cache/recovery/kept/" + (kept.empty() ? std::string() : kept[0].id) + "/document")));

    // another program's change comes with the window's focus
    write_lamp(f.dir.path(), 90.0);
    s.check_prefab_files();
    const ThreadReads seen = w.frames();
    JAGE_CHECK(seen.none() && near(w.light(street.lamp), 90.0) && near(w.light(street.lamp_in_street), 90.0));

    // Apply writes the prefab, and its undo; what follows them reads nothing
    JAGE_CHECK(s.run("property.set", field_of(lamp, "Light", "intensity", j::Value(110.0))).ok);
    s.select({lamp}, lamp);
    JAGE_CHECK(s.run("prefab.apply").ok);
    JAGE_CHECK(w.frames().none() && near(w.light(street.lamp_in_street), 110.0));
    JAGE_CHECK(w.edit("a move after an apply", "property.set", field_of(lamp, "Transform", "position", vec3(9, 0, 20))).none());
    JAGE_CHECK(s.run("edit.undo").ok && s.run("edit.undo").ok);
    JAGE_CHECK(w.frames().none() && near(w.light(street.lamp_in_street), 90.0) && near(w.light(street.lamp), 110.0));

    // a new prefab is there with its step, goes with the undo and comes with the redo
    s.select({lamp}, lamp);
    JAGE_CHECK(s.run("prefab.create", obj({{"name", j::Value("Pair")}})).ok);
    JAGE_CHECK(w.frames().none() && s.held_prefabs().held("prefabs/Pair") != nullptr);
    JAGE_CHECK(s.run("edit.undo").ok && w.frames().none() && s.held_prefabs().held("prefabs/Pair") == nullptr);
    JAGE_CHECK(s.run("edit.redo").ok && w.frames().none() && s.held_prefabs().held("prefabs/Pair") != nullptr);
}

// Bug: with the focus on the window all the time, a prefab another program changed stayed as it was held.
JAGE_TEST(prefabs, another_programs_change_shows_while_the_window_keeps_the_focus) {
    PrefabProject f("pf-watched");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const Street street = make_street(f.s, 3);
    std::string error;
    JAGE_CHECK(f.s.save_all(error));
    f.s.shutdown();
    PrefabWindow w(f.dir.path());
    ed::Session& s = w.s;
    JAGE_CHECK(w.ok && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr) return;
    s.watch_in_background = true;
    (void)w.frames();
    JAGE_CHECK(near(w.light(street.lamp), 30.0));
    write_lamp(f.dir.path(), 90.0);
    const jage::test::HangDeadline deadline(60.0);
    ThreadReads seen;
    while (!near(w.light(street.lamp), 90.0) && deadline.open()) seen += w.frames(1);
    JAGE_CHECK(seen.none() && near(w.light(street.lamp), 90.0) && near(w.light(street.lamp_in_street), 90.0));
    // the next look finds the files as they were and opens none
    jage::core::reset();
    for (bool looks = false, looked = false; !(looked && !looks) && deadline.open(); looked |= looks) {
        s.tick(1.0f / 60.0f);
        looks = s.background_running("prefabs.read");
        jage::platform::sleep_ns(1'000'000);
    }
    const auto shot = jage::core::capture();
    JAGE_CHECK(deadline.open() && std::ranges::none_of(shot.zones, [](const auto& z) { return z.name == "scene.load"; }));
}

// Bug: the look at the held prefabs, every two seconds in a window at rest, built every panel twice though no file had changed
JAGE_TEST(prefabs, a_look_at_prefabs_whose_files_stand_builds_no_panel) {
    PrefabProject f("pf-quiet");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    const Street street = make_street(f.s, 3);
    std::string error;
    JAGE_CHECK(f.s.save_all(error));
    f.s.shutdown();
    PrefabWindow w(f.dir.path());
    ed::Session& s = w.s;
    JAGE_CHECK(w.ok && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr) return;
    (void)w.frames();
    s.finish_background();
    s.tick(1.0f / 60.0f);
    s.finish_background();
    const auto look = [&] {
        s.check_prefab_files();
        s.tick(1.0f / 60.0f);
        const bool began = s.background_running("prefabs.read");
        s.finish_background_job("prefabs.read");
        return began;
    };
    const std::uint64_t shown = s.version_beyond_values();
    JAGE_CHECK(look() && s.version_beyond_values() == shown);
    write_lamp(f.dir.path(), 90.0);
    JAGE_CHECK(look() && s.version_beyond_values() != shown);
    (void)w.frames();
    JAGE_CHECK(near(w.light(street.lamp), 90.0));
}

// The first placing of a prefab: a job reads it, the command goes on at its end.
JAGE_TEST(prefabs, a_prefab_nobody_read_yet_is_read_beside_the_frames_before_it_is_placed) {
    PrefabProject f("pf-first");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;
    (void)make_street(f.s, 10);
    std::string error;
    JAGE_CHECK(f.s.save_all(error));
    f.s.shutdown();
    PrefabWindow w(f.dir.path());
    ed::Session& s = w.s;
    s.watch_in_background = true;
    JAGE_CHECK(w.ok && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr) return;
    (void)w.frames();
    const auto far_ones = [&] {
        std::size_t n = 0;
        for (const sc::LocalId id : s.active()->doc->all()) if (const sc::Entity* e = s.active()->doc->find(id); e->prefab != nullptr && e->prefab->path == "prefabs/Far") ++n;
        return n;
    };
    ed::CommandResult placed, answer;
    ThreadReads all = thread_reads([&] { placed = s.run("asset.place", obj({{"prefabs", j::Value(j::Array{j::Value("prefabs/Far")})}, {"position", vec3(1, 0, 2)}})); });
    JAGE_CHECK(placed.ok);
    if (placed.later) while (!placed.later(s, answer) && w.deadline.open()) all += w.frames(1);
    all += w.frames();
    std::printf("    the first placing: %zu prefabs, %zu files and %zu folders read on the window's thread\n", all.documents, all.files, all.folders);
    JAGE_CHECK(all.none() && answer.ok && far_ones() == 1);
    // from then on it answers at once
    const ed::CommandResult again = s.run("prefab.instantiate", obj({{"name", j::Value("Far")}, {"path", j::Value("prefabs/Far")}}));
    JAGE_CHECK(again.ok && !again.later && far_ones() == 2);
    JAGE_CHECK(s.run("edit.undo").ok && far_ones() == 1 && s.run("edit.undo").ok && far_ones() == 0);
}

// Bug: in a streamed world an edit read every prefab of its chunk again, for the bake of its statics and for the move between chunks.
JAGE_TEST(prefabs, an_edit_in_a_streamed_world_reads_no_file_on_the_windows_thread) {
    if (!jage::test::require_native_backend("editor prefab streamed world")) return;
    jage::platform::ScopedTempDir dir("pf-held-world");
    std::string error;
    JAGE_CHECK(sc::Project::create(dir.path(), "pf-held-world", error));
    {
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(doc.load(jage::platform::join(dir.path(), "scenes/main"), issues));
        for (const double x : {10.0, 90.0}) doc.create("Anchor", {}).components["Transform"] = transform_val(x, 0.0, 20.0);
        JAGE_CHECK(doc.save(jage::platform::join(dir.path(), "scenes/main"), issues));
        sc::Project proj;
        JAGE_CHECK(proj.open(dir.path(), error));
        st::ConvertOptions o;
        o.scenes = {"main"};
        o.world = "w";
        o.cell = 64;
        o.grid_set = true;
        o.count_x = 2;
        o.count_z = 1;
        st::ConvertResult r;
        JAGE_CHECK(st::convert_to_world(proj, o, r, error));
        if (proj.settings().type() != j::Type::Object) proj.settings() = j::Value(j::Object{});
        proj.settings().set("renderer", obj({{"scene_clipmap", j::Value("off")}}));
        JAGE_CHECK(proj.save(error));
    }
    struct Batch { bool before = jage::platform::batch_mode(); Batch() { jage::platform::set_batch_mode(false); } ~Batch() { jage::platform::set_batch_mode(before); } } const window;
    const j::Value at = obj({{"world", j::Value("w")}, {"x", j::Value(50.0)}, {"y", j::Value(10.0)}, {"z", j::Value(20.0)}, {"activate", j::Value(2.0)}, {"load", j::Value(2.0)}});
    Street street;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(dir.path(), error) && s.run("world.open", at).ok && s.load_scene("w/000_000", false, error) != nullptr);
        s.set_active("w/000_000");
        street = make_street(s, 10);
        JAGE_CHECK(s.run("scene.save-all").ok && s.run("world.close").ok);
        s.shutdown();
    }
    PrefabWindow w(dir.path());
    ed::Session& s = w.s;
    JAGE_CHECK(w.ok && s.run("world.open", at).ok);
    while (s.world_editing() == nullptr && w.deadline.open()) w.frame();  // a window opens a world beside its frames
    (void)w.frames();
    JAGE_CHECK(s.load_scene("w/001_000", false, error) != nullptr && s.load_scene("w/000_000", false, error) != nullptr);
    s.set_active("w/000_000");
    (void)w.frames();
    const sc::LocalId lamp = of_stable(s, street.lamp), whole = of_stable(s, street.street);
    JAGE_CHECK(lamp.valid() && whole.valid() && near(w.light(street.lamp), 30.0) && near(w.light(street.lamp_in_street), 30.0));
    JAGE_CHECK(w.edit("a value", "property.set", field_of(lamp, "Light", "intensity", j::Value(50.0))).none() && near(w.light(street.lamp), 50.0));
    JAGE_CHECK(w.edit("a move", "property.set", field_of(whole, "Transform", "position", vec3(12, 0, 20))).none());
    JAGE_CHECK(w.edit("a move into the next chunk", "property.set", field_of(whole, "Transform", "position", vec3(80, 0, 20))).none());
    JAGE_CHECK(near(w.light(street.lamp_in_street), 30.0));
    JAGE_CHECK(w.edit("its undo", "edit.undo", obj({})).none() && of_stable(s, street.street).valid());
    JAGE_CHECK(w.edit("a delete", "entity.delete", obj({{"id", j::Value(whole.str())}})).none() && w.light(street.lamp_in_street) < 0);
    JAGE_CHECK(w.edit("its undo", "edit.undo", obj({})).none() && near(w.light(street.lamp_in_street), 30.0));
    // another program's change of the prefab
    write_lamp(dir.path(), 90.0);
    s.check_prefab_files();
    JAGE_CHECK(w.frames().none());
    JAGE_CHECK(near(w.light(street.lamp_in_street), 90.0) && near(w.light(street.lamp), 50.0));
}
