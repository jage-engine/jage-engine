// Keep After Stop (manual 14): what a person marks in Play goes into the scene as one undo step, everything else goes at Stop.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/geo.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/inspector_ops.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/ui/document.hpp"

namespace ed = jage::editor;
namespace j = jage::core::json;
namespace sc = jage::scene;
namespace g = jage::core::geo;

namespace {
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
j::Value vec(std::initializer_list<double> v) { j::Array a; for (const double x : v) a.emplace_back(x); return j::Value(std::move(a)); }

struct Game {
    jage::test::TempDir dir;
    ed::Session s;
    explicit Game(const char* tag) : dir(tag, false) {
        std::string error;
        s.autosave_enabled = false;
        JAGE_CHECK(sc::Project::create(dir.path(), "Keep", error) && s.open_project(dir.path(), error) && s.open_scene("main", error) != nullptr);
    }
    ~Game() { s.shutdown(); }
    sc::LocalId lamp(const char* name, double intensity, double x = 0) {
        JAGE_CHECK(s.run("entity.create", obj({{"name", j::Value(name)}})).ok);
        const sc::LocalId id = s.primary();
        add(id, "Transform", obj({{"position", vec({x, 0, 0})}}));
        add(id, "Light", obj({{"kind", j::Value("Point")}, {"intensity", j::Value(intensity)}, {"range", j::Value(10.0)}}));
        return id;
    }
    void add(sc::LocalId id, const char* type, j::Value value) { JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id.str())}, {"type", j::Value(type)}, {"value", std::move(value)}})).ok); }
    bool set(sc::LocalId id, const char* type, const char* field, j::Value v) {
        const ed::CommandResult r = s.run("property.set", obj({{"id", j::Value(id.str())}, {"type", j::Value(type)}, {"field", j::Value(field)}, {"value", std::move(v)}}));
        if (!r.ok) std::printf("    property.set: %s\n", r.error.c_str());
        return r.ok;
    }
    // how many values the mark is on, or -1 with the reason in `why`
    std::int64_t keep(sc::LocalId id, const char* type = nullptr, const char* field = nullptr, bool on = true) {
        j::Object o{{"id", j::Value(id.str())}, {"on", j::Value(on)}};
        if (type != nullptr) o.emplace_back("type", j::Value(type));
        if (field != nullptr) o.emplace_back("field", j::Value(field));
        const ed::CommandResult r = s.run("play.keep", j::Value(std::move(o)));
        why = r.error;
        return r.ok ? r.value.find("values")->as_int() : -1;
    }
    std::string why;
    const sc::Entity& entity(sc::LocalId id) { return *s.document("main")->doc->find(id); }
    double number(sc::LocalId id, const char* type, const char* field) { return entity(id).components.at(type).find(field)->as_double(); }
    double at(sc::LocalId id, std::size_t axis) { return entity(id).components.at("Transform").find("position")->as_array()[axis].as_double(); }
    std::size_t steps() { return s.document("main")->undo->undo_count(); }
};
bool near(double a, double b, double tolerance = 1e-2) { return std::fabs(a - b) <= tolerance; }
const jage::ui::MenuItem* item(const std::vector<jage::ui::MenuItem>& items, std::string_view name) {
    const auto it = std::ranges::find_if(items, [&](const jage::ui::MenuItem& m) { return m.name == name; });
    return it != items.end() ? &*it : nullptr;
}
}  // namespace

JAGE_TEST(play_keep, marked_values_are_one_step_of_the_scene_and_the_rest_goes) {
    Game f("play-keep");
    const sc::LocalId lamp = f.lamp("Lamp", 1), gone = f.lamp("Gone", 2), plain = f.lamp("Plain", 3);
    const std::size_t steps = f.steps();
    const auto before = f.s.active()->doc->content_hash();
    JAGE_CHECK(!f.s.run("play.keep").ok && f.s.run("play.start").ok && f.s.playing());
    JAGE_CHECK(f.keep(lamp, "Light", "intensity") == -1 && f.why == "no value of Light/intensity was changed in this Play");
    JAGE_CHECK(f.set(lamp, "Light", "intensity", j::Value(700.0)) && f.set(lamp, "Transform", "position.1", j::Value(4.0)));
    JAGE_CHECK(f.set(gone, "Light", "intensity", j::Value(800.0)) && f.set(plain, "Light", "intensity", j::Value(900.0)));
    f.add(gone, "Enabled", obj({{"value", j::Value(false)}}));
    JAGE_CHECK(f.s.run("entity.rename", obj({{"id", j::Value(plain.str())}, {"name", j::Value("Renamed")}})).ok);
    JAGE_CHECK(f.s.run("environment.set", obj({{"field", j::Value("fog")}, {"value", j::Value(true)}})).ok);
    // an edit taken back has no mark, and brings it along when it comes again
    JAGE_CHECK(f.set(lamp, "Light", "range", j::Value(20.0)) && f.keep(lamp, "Light", "range") == 1);
    JAGE_CHECK(f.s.run("edit.undo").ok && f.s.play_marks(lamp, "Light", "range").changed == 0 && f.s.run("edit.redo").ok && f.s.play_marks(lamp, "Light", "range").kept == 1);
    // the scene's own value again is no change
    JAGE_CHECK(f.set(lamp, "Light", "range", j::Value(10.0)) && f.s.play_marks(lamp, "Light", "range").changed == 0);
    // what Play made goes with it
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Made")}})).ok);
    const sc::Entity* made = f.s.play_document()->find_name("Made");
    JAGE_CHECK(made != nullptr);
    if (made != nullptr) { const sc::LocalId id = made->id; f.add(id, "Light", obj({{"intensity", j::Value(5.0)}})); JAGE_CHECK(f.keep(id) == -1 && f.why == "Made was made in this Play: Stop takes it away"); }

    JAGE_CHECK(f.keep(lamp) == 2 && f.keep(gone, "Light", "intensity") == 1 && f.keep(gone, "Enabled", "value") == 1 && f.keep(plain, nullptr, "name") == 1);
    JAGE_CHECK(f.s.run("play.keep", obj({{"scene_values", j::Value(true)}, {"type", j::Value("Environment")}})).ok);
    JAGE_CHECK(f.keep(lamp, "Transform", nullptr, false) == 1 && f.s.play_kept() == 5);
    const ed::CommandResult list = f.s.run("play.changes");
    JAGE_CHECK(list.ok && list.value.find("changed")->as_array().size() == 7 && list.value.find("kept")->as_int() == 5);
    // deleted in Play: the deletion is dropped, the kept values are not
    JAGE_CHECK(f.s.run("entity.delete", obj({{"id", j::Value(gone.str())}})).ok && f.steps() == steps);

    const ed::CommandResult stopped = f.s.run("play.stop");
    std::printf("    %s\n", f.s.console().empty() ? "" : f.s.console().back().message.c_str());
    JAGE_CHECK(stopped.ok && stopped.value.find("kept") != nullptr && stopped.value.find("kept")->as_int() == 5 && stopped.value.find("not_kept") == nullptr);
    JAGE_CHECK(!f.s.console().empty() && f.s.console().back().message == "5 values changed in Play are kept in main: Undo takes them back");
    JAGE_CHECK(f.s.document("main")->doc->find(gone) != nullptr && f.s.document("main")->doc->find_name("Made") == nullptr);
    JAGE_CHECK(f.number(lamp, "Light", "intensity") == 700 && f.at(lamp, 1) == 0 && f.number(gone, "Light", "intensity") == 800 && f.number(plain, "Light", "intensity") == 3);
    JAGE_CHECK(!f.entity(gone).components.at("Enabled").find("value")->as_bool() && f.entity(plain).name == "Renamed");
    JAGE_CHECK(f.s.active()->doc->singletons().at("Environment").find("fog")->as_bool());
    JAGE_CHECK(f.steps() == steps + 1 && f.s.run("edit.undo").ok && f.steps() == steps && f.s.active()->doc->content_hash() == before);
    // the next Play starts without marks, and one without any leaves the scene alone
    JAGE_CHECK(f.s.run("play.start").ok && f.s.play_changes().empty() && f.set(lamp, "Light", "intensity", j::Value(700.0)) && f.s.run("play.stop").ok);
    JAGE_CHECK(f.steps() == steps && f.s.active()->doc->content_hash() == before && f.s.kept_values().values == 0);
}

JAGE_TEST(play_keep, a_kept_place_of_an_instance_takes_the_prefabs_undeclared_fields_along) {
    Game f("play-keep-undeclared");
    const sc::LocalId lamp = f.lamp("Lamp", 1, 2);
    JAGE_CHECK(f.s.apply(sc::cmd_set_component(lamp, "Transform", obj({{"position", vec({2, 0, 0})}, {"sway", j::Value(3)}}))).ok);
    f.s.select({lamp}, lamp);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Lamp")}})).ok && f.entity(lamp).prefab != nullptr);
    if (f.entity(lamp).components.contains("Transform")) JAGE_CHECK(f.s.apply(sc::cmd_remove_component(lamp, "Transform")).ok);
    const auto sway = [&] { const auto shown = ed::prefab_effective_root_components(f.s, f.entity(lamp)); const j::Value* v = shown.at("Transform").find("sway"); return v != nullptr ? v->as_int() : -1; };
    JAGE_CHECK(sway() == 3 && f.s.run("play.start").ok && f.set(lamp, "Transform", "position.0", j::Value(8.0)));
    JAGE_CHECK(f.keep(lamp, "Transform") >= 1 && f.s.run("play.stop").ok && sway() == 3);
    JAGE_CHECK(ed::prefab_effective_root_components(f.s, f.entity(lamp)).at("Transform").find("position")->as_array()[0].as_double() == 8);
}

JAGE_TEST(play_keep, an_instance_keeps_a_value_as_an_override_and_its_prefab_stays) {
    Game f("play-keep-prefab");
    const sc::LocalId lamp = f.lamp("Lamp", 1, 2);
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Bulb")}, {"parent", j::Value(lamp.str())}})).ok);
    f.add(f.s.primary(), "Light", obj({{"intensity", j::Value(6.0)}}));
    f.s.select({lamp}, lamp);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Lamp")}})).ok && f.entity(lamp).prefab != nullptr);
    const auto prefab_light = [&] {
        sc::PrefabCache cache;
        const sc::Document* d = f.s.prefab_loader(cache)("prefabs/Lamp");
        return d != nullptr ? d->find(d->roots().front())->components.at("Light").find("intensity")->as_double() : -1.0;
    };
    const std::size_t steps = f.steps();
    JAGE_CHECK(f.s.run("play.start").ok && f.set(lamp, "Light", "intensity", j::Value(700.0)) && f.set(lamp, "Transform", "position.0", j::Value(8.0)));
    const sc::Entity* bulb = f.s.play_document()->find_name("Bulb");
    JAGE_CHECK(bulb != nullptr);
    if (bulb != nullptr) {
        const sc::LocalId part = bulb->id;
        JAGE_CHECK(f.set(part, "Light", "intensity", j::Value(9.0)) && f.keep(part) == -1 && f.why == "Bulb is a part of the prefab instance Lamp: change it in the prefab, or in Edit Mode");
    }
    JAGE_CHECK(f.keep(lamp) == 2 && f.s.run("play.stop").ok && f.s.kept_values().values == 2 && f.steps() == steps + 1);
    const std::map<std::string, j::Value> shown = ed::prefab_effective_root_components(f.s, f.entity(lamp));
    JAGE_CHECK(shown.at("Light").find("intensity")->as_double() == 700 && shown.at("Light").find("range")->as_double() == 10 && shown.at("Transform").find("position")->as_array()[0].as_double() == 8);
    JAGE_CHECK(!f.entity(lamp).components.contains("Light") && !f.entity(lamp).prefab->overrides.empty() && prefab_light() == 1);
}

JAGE_TEST(play_keep, the_inspector_marks_a_changed_value_and_its_menus_keep_it) {
    Game f("play-keep-inspector");
    const sc::LocalId lamp = f.lamp("Lamp", 1);
    const std::unique_ptr<ed::Panel> panel = ed::make_panel("inspector");
    jage::ui::Document doc;
    const auto has = [&](const char* name, const char* cls) {
        doc.root().clear_children();
        panel->build(f.s, doc.root());
        const jage::ui::Element* e = doc.root().find(name);
        return e != nullptr && e->has_class(cls);
    };
    const auto field_menu = [&](const char* field) { return ed::inspector_field_menu_items(f.s, {lamp}, "Light", field, false); };
    const auto component_menu = [&] { return ed::inspector_component_menu_items(f.s, {lamp}, "Light"); };
    f.s.select({lamp}, lamp);
    JAGE_CHECK(item(field_menu("intensity"), "play-keep") == nullptr && item(component_menu(), "play-keep") == nullptr && !has("field-Light-intensity", "jage-field--played"));
    JAGE_CHECK(f.s.run("play.start").ok && !has("field-Light-intensity", "jage-field--played"));
    JAGE_CHECK(f.set(lamp, "Light", "intensity", j::Value(700.0)) && f.set(lamp, "Light", "range", j::Value(20.0)));
    JAGE_CHECK(has("field-Light-intensity", "jage-field--played") && has("foldout-Light", "jage-foldout--played") && !has("field-Light-kind", "jage-field--played"));
    std::vector<jage::ui::MenuItem> menu = field_menu("intensity"), untouched = field_menu("kind");
    const jage::ui::MenuItem *keep = item(menu, "play-keep"), *none = item(untouched, "play-keep");
    JAGE_CHECK(keep != nullptr && keep->text == "Keep After Stop" && keep->enabled && !keep->checked && none != nullptr && !none->enabled);
    if (keep == nullptr) return;
    keep->run();
    JAGE_CHECK(has("field-Light-intensity", "jage-field--kept") && has("field-Light-range", "jage-field--played") && has("foldout-Light", "jage-foldout--played"));
    menu = component_menu();
    keep = item(menu, "play-keep");
    JAGE_CHECK(keep != nullptr && keep->enabled && !keep->checked);
    if (keep == nullptr) return;
    keep->run();
    JAGE_CHECK(has("field-Light-range", "jage-field--kept") && has("foldout-Light", "jage-foldout--kept") && f.s.play_kept() == 2);
    // chosen again it lets go
    menu = field_menu("range");
    keep = item(menu, "play-keep");
    JAGE_CHECK(keep != nullptr && keep->checked);
    if (keep != nullptr) keep->run();
    JAGE_CHECK(f.s.run("play.stop").ok && f.number(lamp, "Light", "intensity") == 700 && f.number(lamp, "Light", "range") == 10);
}

// Bug this keeps out: a project closed during Play would have lost what was marked, without a question.
JAGE_TEST(play_keep, closing_during_play_asks_about_the_kept_values) {
    Game f("play-keep-close");
    const sc::LocalId lamp = f.lamp("Lamp", 1);
    JAGE_CHECK(f.s.run("scene.save").ok && !f.s.active()->dirty);
    std::string asked, error;
    f.s.ask_unsaved = [&](const std::string& what) { asked = what; return ed::UnsavedAnswer::Cancel; };
    JAGE_CHECK(f.s.run("play.start").ok && f.set(lamp, "Light", "intensity", j::Value(700.0)));
    ed::Closing unmarked, marked;
    JAGE_CHECK(f.s.settle_unsaved(ed::UnsavedScope::Project, {}, unmarked, error) && asked.empty() && f.s.playing());
    JAGE_CHECK(f.keep(lamp) == 1 && !f.s.settle_unsaved(ed::UnsavedScope::Project, {}, marked, error));
    JAGE_CHECK(asked.find("main") != std::string::npos && !f.s.playing() && f.s.active()->dirty && f.number(lamp, "Light", "intensity") == 700);
    f.s.ask_unsaved = nullptr;
}

// The floating origin moved during the Play: a kept place is the one on the ground, not the numbers of the play's frame.
JAGE_TEST(play_keep, a_place_kept_after_the_origin_moved_is_the_same_place_in_the_scene) {
    Game f("play-keep-earth");
    const g::Geodetic at{54.5, 10.5, 0};
    const g::LocalFrame home = g::enu_frame_at(g::to_ecef(at));
    const auto ecef = [](const jage::core::Vec3d& v) { return vec({v.x, v.y, v.z}); };
    const sc::LocalId earth = f.lamp("Earth", 1), buoy = f.lamp("Buoy", 1, 20), post = f.lamp("Post", 1, -12);
    f.add(earth, "WorldOrigin", obj({{"ecef", ecef(home.origin)}}));
    f.add(buoy, "WorldPosition", obj({}));
    const auto on_ground = [&](sc::LocalId id) {
        const j::Array& e = f.entity(id).components.at("WorldPosition").find("ecef")->as_array();
        return g::to_local(home, {e[0].as_double(), e[1].as_double(), e[2].as_double()});
    };
    JAGE_CHECK(near(on_ground(buoy).x, 20));
    JAGE_CHECK(f.s.run("play.start").ok);
    const g::Geodetic there = g::to_geodetic(g::from_local(home, {100, 0, 0}));
    JAGE_CHECK(f.s.run("geo.origin", obj({{"lat", j::Value(there.lat)}, {"lon", j::Value(there.lon)}, {"height", j::Value(there.height)}})).ok && f.s.run("sim.step", obj({{"count", j::Value(2.0)}})).ok);
    JAGE_CHECK(f.set(buoy, "Transform", "position.1", j::Value(9.0)) && f.set(post, "Transform", "position.1", j::Value(5.0)));
    const double moved = f.s.play_document()->find(post)->components.at("Transform").find("position")->as_array()[0].as_double();
    std::printf("    the post stands at %.3f in the play's frame\n", moved);
    JAGE_CHECK(near(moved, -112) && f.keep(buoy, "Transform", "position") >= 2 && f.keep(post, "Transform", "position") == 1 && f.s.run("play.stop").ok);
    std::printf("    kept: the post at %.3f %.3f, the buoy at %.3f %.3f\n", f.at(post, 0), f.at(post, 1), f.at(buoy, 0), f.at(buoy, 1));
    JAGE_CHECK(near(f.at(post, 0), -12) && near(f.at(post, 1), 5) && near(f.at(buoy, 0), 20) && near(f.at(buoy, 1), 9));
    JAGE_CHECK(near(on_ground(buoy).x, 20) && near(on_ground(buoy).y, 9));
}
