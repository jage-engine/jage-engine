#include <algorithm>
#include <cstdlib>
#include <array>
#include <cmath>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/inspector_ops.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/renderer/components.hpp"

namespace {
namespace ed = jage::editor;
namespace sc = jage::scene;
namespace j = jage::core::json;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) {
    j::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

j::Value arr_str(std::initializer_list<std::string> items) {
    j::Array a;
    for (const std::string& s : items) a.emplace_back(s);
    return j::Value(std::move(a));
}

j::Value vec3(double x, double y, double z) {
    return j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)});
}

j::Value light_val(double intensity, double range = 10.0) {
    return obj({
        {"$v", j::Value(static_cast<std::int64_t>(2))},
        {"kind", j::Value("Point")},
        {"color", j::Value(j::Array{j::Value(1.0), j::Value(0.8), j::Value(0.6), j::Value(1.0)})},
        {"intensity", j::Value(intensity)},
        {"range", j::Value(range)},
    });
}

bool near(double a, double b, double eps = 1e-4) { return std::fabs(a - b) <= eps; }

sc::LocalId created_id(const ed::CommandResult& r) {
    const j::Value* c = r.value.find("created");
    if (c == nullptr) c = r.value.find("id");
    return c != nullptr ? sc::LocalId::parse(c->as_string()) : sc::LocalId{};
}

struct MenuFixture {
    jage::test::TempDir dir;
    ed::Session s;
    bool ok = false;

    explicit MenuFixture(const char* tag) : dir(tag) {
        std::string err;
        s.autosave_enabled = false;
        ok = sc::Project::create(dir.path(), tag, err) && s.open_project(dir.path(), err) && s.open_scene("main", err) != nullptr;
    }

    sc::LocalId add_entity(const std::string& name, double x, double intensity = -1.0, double range = 10.0) {
        const ed::CommandResult r = s.run("entity.create", obj({{"name", j::Value(name)}}));
        const sc::LocalId id = created_id(r);
        if (!id.valid()) return {};
        (void)s.run("component.add", obj({
            {"id", j::Value(id.str())},
            {"type", j::Value("Transform")},
            {"value", obj({{"position", vec3(x, 2.0, 3.0)}})},
        }));
        if (intensity >= 0.0) {
            (void)s.run("component.add", obj({
                {"id", j::Value(id.str())},
                {"type", j::Value("Light")},
                {"value", light_val(intensity, range)},
            }));
        }
        return id;
    }
};

}  // namespace

JAGE_TEST(inspector_menu, copy_paste_new_paste_values_and_reset_with_undo) {
    MenuFixture f("im-copy");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    const sc::LocalId a = f.add_entity("LampA", 1.0, 75.0, 18.0);
    const sc::LocalId b = f.add_entity("BareB", 2.0);
    const sc::LocalId c = f.add_entity("LampC", 3.0, 12.0, 5.0);

    // Copy Light from A, Paste as New onto B (lacking Light).
    JAGE_CHECK(f.s.run("component.copy", obj({{"id", j::Value(a.str())}, {"type", j::Value("Light")}})).ok);
    JAGE_CHECK(ed::inspector_clipboard_component_type(f.s) == "Light");

    const ed::CommandResult pnew = f.s.run("component.paste_new", obj({{"id", j::Value(b.str())}}));
    JAGE_CHECK(pnew.ok);
    const sc::Entity* eb = f.s.active()->doc->find(b);
    JAGE_CHECK(eb != nullptr && eb->components.contains("Light"));
    JAGE_CHECK(near(eb->components.at("Light").find("intensity")->as_double(), 75.0));
    JAGE_CHECK(near(eb->components.at("Light").find("range")->as_double(), 18.0));

    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(!f.s.active()->doc->find(b)->components.contains("Light"));
    JAGE_CHECK(f.s.run("edit.redo").ok);
    JAGE_CHECK(f.s.active()->doc->find(b)->components.contains("Light"));

    // Paste as New refused when target already has the component.
    JAGE_CHECK(!f.s.run("component.paste_new", obj({{"id", j::Value(c.str())}})).ok);

    // Paste Values onto C with matching type succeeds, mismatched type refuses.
    JAGE_CHECK(!f.s.run("component.paste_values", obj({{"id", j::Value(c.str())}, {"type", j::Value("Transform")}})).ok);
    JAGE_CHECK(f.s.run("component.paste_values", obj({{"id", j::Value(c.str())}, {"type", j::Value("Light")}})).ok);
    JAGE_CHECK(near(f.s.active()->doc->find(c)->components.at("Light").find("intensity")->as_double(), 75.0));
    JAGE_CHECK(near(f.s.active()->doc->find(c)->components.at("Light").find("range")->as_double(), 18.0));
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(near(f.s.active()->doc->find(c)->components.at("Light").find("intensity")->as_double(), 12.0));

    // Reset Transform and Light back to schema defaults in one step with undo.
    JAGE_CHECK(f.s.run("component.reset", obj({{"id", j::Value(a.str())}, {"type", j::Value("Transform")}})).ok);
    const j::Value* pos = f.s.active()->doc->find(a)->components.at("Transform").find("position");
    JAGE_CHECK(pos != nullptr);
    JAGE_CHECK(pos != nullptr && near(pos->as_array()[0].as_double(), 0.0) && near(pos->as_array()[1].as_double(), 0.0) && near(pos->as_array()[2].as_double(), 0.0));
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(near(f.s.active()->doc->find(a)->components.at("Transform").find("position")->as_array()[0].as_double(), 1.0));
}

JAGE_TEST(inspector_menu, move_component_up_down_persists_renders_and_undoes) {
    MenuFixture f("im-move");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    const sc::LocalId e = f.add_entity("Lamp", 0.0, 50.0, 12.0);
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(e.str())}, {"type", j::Value("MeshRenderer")}})).ok);
    f.s.select({e}, e);

    // Default order: Transform first, the rest by name.
    std::vector<std::string> ord0 = ed::inspector_component_order(f.s, *f.s.active()->doc->find(e));
    JAGE_CHECK(ord0.size() == 3 && ord0[0] == "Transform" && ord0[1] == "Light" && ord0[2] == "MeshRenderer");
    JAGE_CHECK(!f.s.run("component.move_up", obj({{"id", j::Value(e.str())}, {"type", j::Value("Light")}})).ok);
    JAGE_CHECK(!f.s.run("component.move_down", obj({{"id", j::Value(e.str())}, {"type", j::Value("MeshRenderer")}})).ok);
    // Transform stays first: neither it nor a card above it moves.
    JAGE_CHECK(!f.s.run("component.move_down", obj({{"id", j::Value(e.str())}, {"type", j::Value("Transform")}})).ok);
    JAGE_CHECK(!f.s.run("component.move_up", obj({{"id", j::Value(e.str())}, {"type", j::Value("Transform")}})).ok);
    JAGE_CHECK(f.s.active()->doc->find(e)->component_order.empty());

    // Move MeshRenderer up and down and up -> Transform, MeshRenderer, Light.
    JAGE_CHECK(f.s.run("component.move_up", obj({{"id", j::Value(e.str())}, {"type", j::Value("MeshRenderer")}})).ok);
    JAGE_CHECK(f.s.run("component.move_down", obj({{"id", j::Value(e.str())}, {"type", j::Value("MeshRenderer")}})).ok);
    JAGE_CHECK(f.s.run("component.move_up", obj({{"id", j::Value(e.str())}, {"type", j::Value("MeshRenderer")}})).ok);
    std::vector<std::string> ord1 = ed::inspector_component_order(f.s, *f.s.active()->doc->find(e));
    JAGE_CHECK(ord1.size() == 3 && ord1[0] == "Transform" && ord1[1] == "MeshRenderer" && ord1[2] == "Light");

    // Save and reload from disk: custom component order persists.
    JAGE_CHECK(f.s.run("scene.save").ok);
    sc::Document reloaded;
    std::vector<sc::Issue> iss;
    std::string err;
    JAGE_CHECK(f.s.project()->load_document("main", reloaded, iss, err));
    const sc::Entity* re = reloaded.find(e);
    JAGE_CHECK(re != nullptr && re->component_order.size() == 3 && re->component_order[0] == "Transform" && re->component_order[1] == "MeshRenderer");

    // Verify Inspector panel renders components in the new order and shows menu buttons.
    ed::Session ui_s;
    ui_s.autosave_enabled = false;
    ed::EditorApp app(ui_s, true);
    JAGE_CHECK(app.init(err));
    JAGE_CHECK(app.open_project(f.dir.path(), err));
    app.session().select({e}, e);
    app.frame(0.016f);
    std::vector<std::string> rendered_comps;
    app.main_window().doc->root().visit([&](const jage::ui::Element& el) {
        if (el.name().starts_with("component-")) rendered_comps.push_back(el.name().substr(10));
    });
    JAGE_CHECK(rendered_comps.size() == 3 && rendered_comps[0] == "Transform" && rendered_comps[1] == "MeshRenderer" && rendered_comps[2] == "Light");
    JAGE_CHECK(app.main_window().doc->root().find("menu-Transform") != nullptr);
    JAGE_CHECK(app.main_window().doc->root().find("menu-Light") != nullptr);

    // Undo restores original order cleanly.
    for (int i = 0; i < 3; ++i) JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(f.s.active()->doc->find(e)->component_order.empty());
}

JAGE_TEST(inspector_menu, field_copy_paste_reset_and_type_rejection) {
    MenuFixture f("im-field");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    const sc::LocalId a = f.add_entity("A", 5.0, 120.0, 22.0);
    const sc::LocalId b = f.add_entity("B", 0.0, 10.0, 4.0);

    // Copy scalar intensity from A and paste into B.range (both numeric F32).
    JAGE_CHECK(f.s.run("property.copy", obj({{"id", j::Value(a.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}})).ok);
    JAGE_CHECK(ed::inspector_clipboard_property_compatible(f.s, "Light", "range"));
    JAGE_CHECK(!ed::inspector_clipboard_property_compatible(f.s, "Transform", "position"));
    JAGE_CHECK(!f.s.run("property.paste", obj({{"id", j::Value(b.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}})).ok);

    JAGE_CHECK(f.s.run("property.paste", obj({{"id", j::Value(b.str())}, {"type", j::Value("Light")}, {"field", j::Value("range")}})).ok);
    JAGE_CHECK(near(f.s.active()->doc->find(b)->components.at("Light").find("range")->as_double(), 120.0));
    JAGE_CHECK(near(f.s.active()->doc->find(b)->components.at("Light").find("intensity")->as_double(), 10.0));
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(near(f.s.active()->doc->find(b)->components.at("Light").find("range")->as_double(), 4.0));

    // Copy Vec3 position from A and paste into B.position.
    JAGE_CHECK(f.s.run("property.copy", obj({{"id", j::Value(a.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}})).ok);
    JAGE_CHECK(ed::inspector_clipboard_property_compatible(f.s, "Transform", "position"));
    JAGE_CHECK(!ed::inspector_clipboard_property_compatible(f.s, "Light", "intensity"));
    JAGE_CHECK(f.s.run("property.paste", obj({{"id", j::Value(b.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}})).ok);
    JAGE_CHECK(near(f.s.active()->doc->find(b)->components.at("Transform").find("position")->as_array()[0].as_double(), 5.0));

    // Reset single field B.Transform.position without disturbing Light.
    JAGE_CHECK(f.s.run("property.reset", obj({{"id", j::Value(b.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}})).ok);
    JAGE_CHECK(near(f.s.active()->doc->find(b)->components.at("Transform").find("position")->as_array()[0].as_double(), 0.0));
    JAGE_CHECK(near(f.s.active()->doc->find(b)->components.at("Light").find("intensity")->as_double(), 10.0));
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(near(f.s.active()->doc->find(b)->components.at("Transform").find("position")->as_array()[0].as_double(), 5.0));
}

JAGE_TEST(inspector_menu, multi_selection_single_undo_across_plain_and_prefab_entities) {
    MenuFixture f("im-multi");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    const sc::LocalId src = f.add_entity("LampSrc", 0.0, 50.0, 10.0);
    f.s.select({src}, src);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Lamp")}})).ok);
    const sc::LocalId p2 = created_id(f.s.run("prefab.instantiate", obj({{"name", j::Value("Lamp2")}, {"path", j::Value("prefabs/Lamp")}})));
    const sc::LocalId plain = f.add_entity("PlainLamp", 4.0, 30.0, 8.0);
    JAGE_CHECK(p2.valid() && plain.valid());

    const j::Value ids = arr_str({src.str(), p2.str(), plain.str()});
    f.s.select({src, p2, plain}, src);

    // Copy Light from plain (30/8) and Paste Values onto all 3 (2 prefab instances + 1 plain) in ONE undo step.
    JAGE_CHECK(f.s.run("component.copy", obj({{"id", j::Value(plain.str())}, {"type", j::Value("Light")}})).ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(plain.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(95.0)}})).ok);
    const std::size_t undo_before = f.s.active()->undo->undo_count();
    JAGE_CHECK(f.s.run("component.paste_values", obj({{"ids", ids}, {"type", j::Value("Light")}})).ok);
    JAGE_CHECK(f.s.active()->undo->undo_count() == undo_before + 1);

    // All three now hold intensity 30 (prefab instances via overrides, plain directly).
    JAGE_CHECK(near(f.s.active()->doc->find(plain)->components.at("Light").find("intensity")->as_double(), 30.0));
    JAGE_CHECK(ed::prefab_component_has_overrides(f.s, *f.s.active()->doc->find(src), "Light"));
    JAGE_CHECK(ed::prefab_component_has_overrides(f.s, *f.s.active()->doc->find(p2), "Light"));

    // ONE edit.undo reverts ALL three entities at once.
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(near(f.s.active()->doc->find(plain)->components.at("Light").find("intensity")->as_double(), 95.0));
    JAGE_CHECK(!ed::prefab_component_has_overrides(f.s, *f.s.active()->doc->find(src), "Light"));
    JAGE_CHECK(!ed::prefab_component_has_overrides(f.s, *f.s.active()->doc->find(p2), "Light"));

    // Multi-select property.paste across 2 prefab instances + 1 plain in ONE undo step.
    JAGE_CHECK(f.s.run("property.copy", obj({{"id", j::Value(plain.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}})).ok);
    const std::size_t undo_before_p = f.s.active()->undo->undo_count();
    JAGE_CHECK(f.s.run("property.paste", obj({{"ids", ids}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}})).ok);
    JAGE_CHECK(f.s.active()->undo->undo_count() == undo_before_p + 1);
    JAGE_CHECK(ed::prefab_component_has_overrides(f.s, *f.s.active()->doc->find(src), "Light"));
    JAGE_CHECK(ed::prefab_component_has_overrides(f.s, *f.s.active()->doc->find(p2), "Light"));
    JAGE_CHECK(f.s.run("edit.undo").ok);
    JAGE_CHECK(!ed::prefab_component_has_overrides(f.s, *f.s.active()->doc->find(src), "Light"));
    JAGE_CHECK(!ed::prefab_component_has_overrides(f.s, *f.s.active()->doc->find(p2), "Light"));
}

JAGE_TEST(inspector_menu, prefab_overrides_list_bold_mark_and_single_apply_revert) {
    MenuFixture f("im-prefab");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    const sc::LocalId lamp1 = f.add_entity("Lamp1", 0.0, 50.0, 10.0);
    f.s.select({lamp1}, lamp1);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Lamp")}})).ok);
    const sc::LocalId lamp2 = created_id(f.s.run("prefab.instantiate", obj({{"name", j::Value("Lamp2")}, {"path", j::Value("prefabs/Lamp")}})));
    JAGE_CHECK(lamp2.valid());

    // Override TWO fields on Lamp1: Light.intensity=240 and Light.range=35.
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(lamp1.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(240.0)}})).ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(lamp1.str())}, {"type", j::Value("Light")}, {"field", j::Value("range")}, {"value", j::Value(35.0)}})).ok);
    JAGE_CHECK(f.s.run("scene.save").ok);

    // Verify overrides list, field override mark, component menu and field context menu in Inspector UI.
    ed::Session ui_s;
    ui_s.autosave_enabled = false;
    ed::EditorApp app(ui_s, true);
    std::string err;
    JAGE_CHECK(app.init(err));
    JAGE_CHECK(app.open_project(f.dir.path(), err));
    app.session().select({lamp1}, lamp1);
    app.frame(0.016f);

    const jage::ui::Element* field_row = app.main_window().doc->root().find("field-Light-intensity");
    JAGE_CHECK(field_row != nullptr && field_row->has_class("jage-field--override"));
    JAGE_CHECK(field_row != nullptr && field_row->child_count() > 0 && field_row->children()[0]->has_class("jage-field__label--override"));
    const jage::ui::Element* ov_box = app.main_window().doc->root().find("inspector-overrides");
    JAGE_CHECK(ov_box != nullptr && ov_box->find("override-row-0") != nullptr && ov_box->find("override-row-1") != nullptr);
    JAGE_CHECK(ov_box != nullptr && ov_box->find("override-apply-0") != nullptr && ov_box->find("override-revert-0") != nullptr);
    const jage::ui::Element* ov_btn = app.main_window().doc->root().find("prefab-overrides-btn");
    JAGE_CHECK(ov_btn != nullptr && ov_btn->text() == "Overrides (2)");

    const std::vector<jage::ui::MenuItem> cmenu = ed::inspector_component_menu_items(app.session(), {lamp1}, "Light");
    auto has_menu = [](const std::vector<jage::ui::MenuItem>& items, std::string_view name) {
        return std::any_of(items.begin(), items.end(), [&](const jage::ui::MenuItem& m) { return m.name == name; });
    };
    JAGE_CHECK(has_menu(cmenu, "component-reset") && has_menu(cmenu, "component-copy") && has_menu(cmenu, "component-paste-new") &&
               has_menu(cmenu, "component-paste-values") && has_menu(cmenu, "component-move-up") && has_menu(cmenu, "component-move-down") &&
               has_menu(cmenu, "prefab-apply-component") && has_menu(cmenu, "prefab-revert-component") && has_menu(cmenu, "component-remove"));

    const std::vector<jage::ui::MenuItem> fmenu = ed::inspector_field_menu_items(app.session(), {lamp1}, "Light", "intensity", true);
    JAGE_CHECK(has_menu(fmenu, "property-copy") && has_menu(fmenu, "property-paste") && has_menu(fmenu, "property-reset") &&
               has_menu(fmenu, "prefab-revert-field") && has_menu(fmenu, "prefab-apply-field"));

    // Apply ONLY Light.intensity to prefab via existing FileTransaction path; Light.range stays overridden on Lamp1.
    const ed::CommandResult a_one = app.session().run("prefab.apply", obj({{"id", j::Value(lamp1.str())}, {"component", j::Value("Light")}, {"field", j::Value("intensity")}}));
    JAGE_CHECK(a_one.ok);
    {
        sc::Document on_disk;
        std::vector<sc::Issue> iss;
        JAGE_CHECK(app.session().project()->load_document("Lamp", on_disk, iss, err));
        const sc::Entity* pr = on_disk.find(on_disk.roots().front());
        JAGE_CHECK(near(pr->components.at("Light").find("intensity")->as_double(), 240.0));
        JAGE_CHECK(near(pr->components.at("Light").find("range")->as_double(), 10.0));
        // Lamp2 inherits 240 while Lamp1 keeps range=35 as its sole override.
        const auto eff2 = ed::prefab_effective_root_components(app.session(), *app.session().active()->doc->find(lamp2));
        JAGE_CHECK(near(eff2.at("Light").find("intensity")->as_double(), 240.0));
        JAGE_CHECK(ed::prefab_instance_overrides(app.session(), *app.session().active()->doc->find(lamp1)).size() == 1);
    }

    // Undo single-field apply restores prefab disk intensity back to 50 and restores both overrides on Lamp1.
    JAGE_CHECK(app.session().run("edit.undo").ok);
    {
        sc::Document on_disk;
        std::vector<sc::Issue> iss;
        JAGE_CHECK(app.session().project()->load_document("Lamp", on_disk, iss, err));
        const sc::Entity* pr = on_disk.find(on_disk.roots().front());
        JAGE_CHECK(near(pr->components.at("Light").find("intensity")->as_double(), 50.0));
        JAGE_CHECK(ed::prefab_instance_overrides(app.session(), *app.session().active()->doc->find(lamp1)).size() == 2);
    }

    // Revert ONLY Light.range via prefab.revert, leaving Light.intensity=240 overridden.
    JAGE_CHECK(app.session().run("prefab.revert", obj({{"id", j::Value(lamp1.str())}, {"component", j::Value("Light")}, {"field", j::Value("range")}})).ok);
    JAGE_CHECK(ed::prefab_instance_overrides(app.session(), *app.session().active()->doc->find(lamp1)).size() == 1);
}

JAGE_TEST(inspector_menu, mcp_and_palette_register_all_component_and_property_commands) {
    MenuFixture f("im-mcp");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    ed::McpServer server(f.s);
    const std::string reply = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
    const char* const required[] = {
        "component.copy", "component.paste_new", "component.paste_values",
        "component.reset", "component.move_up", "component.move_down",
        "property.copy", "property.paste", "property.reset",
    };
    for (const char* name : required) {
        const ed::EditorCommand* cmd = ed::find_editor_command(name);
        JAGE_CHECK(cmd != nullptr && !cmd->title.empty() && !cmd->doc.empty());
        JAGE_CHECK(reply.find(std::string("\"") + name + "\"") != std::string::npos);
    }
}

JAGE_TEST(inspector_menu, ui_clicks_open_component_and_field_context_menus) {
    MenuFixture f("im-ui");
    JAGE_CHECK(f.ok);
    if (!f.ok) return;

    // Build a lit 3D scene with floor, lamp posts (prefab instances) and a plain crate.
    JAGE_CHECK(f.s.run("object.create", obj({{"kind", j::Value("directional-light")}})).ok);
    JAGE_CHECK(f.s.run("object.create", obj({{"kind", j::Value("plane")}})).ok);
    const sc::LocalId floor_id = f.s.primary();
    (void)f.s.run("entity.rename", obj({{"id", j::Value(floor_id.str())}, {"name", j::Value("Ground")}}));
    (void)f.s.run("property.set", obj({{"id", j::Value(floor_id.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec3(0.0, 0.0, 0.0)}}));
    (void)f.s.run("property.set", obj({{"id", j::Value(floor_id.str())}, {"type", j::Value("Transform")}, {"field", j::Value("scale")}, {"value", vec3(6.0, 1.0, 6.0)}}));

    JAGE_CHECK(f.s.run("object.create", obj({{"kind", j::Value("cylinder")}})).ok);
    const sc::LocalId lamp1 = f.s.primary();
    (void)f.s.run("entity.rename", obj({{"id", j::Value(lamp1.str())}, {"name", j::Value("LampPost_A")}}));
    (void)f.s.run("property.set", obj({{"id", j::Value(lamp1.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec3(-1.4, 0.75, 0.0)}}));
    (void)f.s.run("property.set", obj({{"id", j::Value(lamp1.str())}, {"type", j::Value("Transform")}, {"field", j::Value("scale")}, {"value", vec3(0.45, 1.5, 0.45)}}));
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(lamp1.str())}, {"type", j::Value("Light")}, {"value", light_val(50.0, 10.0)}})).ok);

    f.s.select({lamp1}, lamp1);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("LampPost")}})).ok);
    const sc::LocalId lamp2 = created_id(f.s.run("prefab.instantiate", obj({{"name", j::Value("LampPost_B")}, {"path", j::Value("prefabs/LampPost")}})));
    JAGE_CHECK(lamp2.valid());
    (void)f.s.run("property.set", obj({{"id", j::Value(lamp2.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec3(1.4, 0.75, 0.0)}}));

    JAGE_CHECK(f.s.run("object.create", obj({{"kind", j::Value("cube")}})).ok);
    const sc::LocalId crate = f.s.primary();
    (void)f.s.run("entity.rename", obj({{"id", j::Value(crate.str())}, {"name", j::Value("Crate")}}));
    (void)f.s.run("property.set", obj({{"id", j::Value(crate.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec3(0.0, 0.5, 1.6)}}));
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(crate.str())}, {"type", j::Value("Light")}, {"value", light_val(30.0, 8.0)}})).ok);

    // Override two fields on LampPost_A.
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(lamp1.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(240.0)}})).ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(lamp1.str())}, {"type", j::Value("Light")}, {"field", j::Value("range")}, {"value", j::Value(35.0)}})).ok);
    JAGE_CHECK(f.s.run("scene.save").ok);

    ed::Session ui_s;
    ui_s.autosave_enabled = false;
    ed::EditorApp app(ui_s, true);
    std::string err;
    JAGE_CHECK(app.init(err));
    app.set_dpi(2.0f);
    app.set_size(1440, 900);
    JAGE_CHECK(app.open_project(f.dir.path(), err));
    ui_s.camera.x = 0.0f;
    ui_s.camera.y = 2.8f;
    ui_s.camera.z = 5.4f;
    ui_s.camera.yaw = 0.0f;
    ui_s.camera.pitch = -0.38f;
    ui_s.camera.focus = 5.6f;
    ui_s.select({lamp1}, lamp1);
    for (int i = 0; i < 4; ++i) JAGE_CHECK(app.frame(0.016f));

    // The element of that name; a row of the Inspector outside its visible part is scrolled to first, as a person does.
    auto in_view = [&](const char* name) -> const jage::ui::Element* {
        jage::ui::Document& doc = *app.main_window().doc;
        const jage::ui::Element* const el = doc.root().find(name);
        jage::ui::Element* const view = doc.root().find("inspector-scroll");
        const jage::ui::Element* above = el;
        while (above != nullptr && above != view) above = above->parent();
        if (above == nullptr) return el;
        const jage::ui::Rect r = el->box().world, v = view->box().world;
        if (r.y >= v.y && r.y + r.height <= v.y + v.height) return el;
        doc.scroll_by(*view, r.y + r.height * 0.5f - v.y - v.height * 0.5f);
        (void)app.frame(0.016f);
        return doc.root().find(name);
    };

    auto click_el = [&](const char* name, jage::platform::MouseButton btn) {
        const jage::ui::Element* el = in_view(name);
        JAGE_CHECK(el != nullptr);
        if (el == nullptr) return;
        const jage::ui::Rect r = el->box().world;
        jage::platform::Event e;
        e.x = r.x + r.width * 0.5f;
        e.y = r.y + r.height * 0.5f;
        e.type = jage::platform::EventType::MouseMove;
        app.handle_event(e);
        e.type = jage::platform::EventType::MouseDown;
        e.button = btn;
        app.handle_event(e);
        e.type = jage::platform::EventType::MouseUp;
        app.handle_event(e);
        (void)app.frame(0.016f);
        (void)app.frame(0.016f);
    };

    auto hover_el = [&](const char* name) {
        const jage::ui::Element* el = app.main_window().doc->root().find(name);
        JAGE_CHECK(el != nullptr);
        if (el == nullptr) return;
        const jage::ui::Rect r = el->box().world;
        jage::platform::Event e;
        e.x = r.x + r.width * 0.5f;
        e.y = r.y + r.height * 0.5f;
        e.type = jage::platform::EventType::MouseMove;
        app.handle_event(e);
        for (int i = 0; i < 5; ++i) (void)app.frame(0.15f);
    };

    // 1. Copy Light first so Paste Component Values is enabled, then click menu-Light to open the component menu.
    JAGE_CHECK(ui_s.run("component.copy", obj({{"id", j::Value(crate.str())}, {"type", j::Value("Light")}})).ok);
    (void)app.frame(0.016f);
    click_el("menu-Light", jage::platform::MouseButton::Left);
    JAGE_CHECK(app.main_window().doc->menu().is_open());
    JAGE_CHECK(app.main_window().doc->root().find("menu-item-component-reset") != nullptr);
    JAGE_CHECK(app.main_window().doc->root().find("menu-item-component-copy") != nullptr);
    JAGE_CHECK(app.main_window().doc->root().find("menu-item-component-paste-values") != nullptr);
    JAGE_CHECK(app.main_window().doc->root().find("menu-item-prefab-apply-component") != nullptr);
    // Disabled menu rows must visibly show their reason tooltip when hovered.
    hover_el("menu-item-component-paste-new");
    const jage::ui::Element* paste_tip = app.main_window().doc->tooltip_element();
    JAGE_CHECK(paste_tip != nullptr && paste_tip->tooltip() == "selected entities already have Light");
    hover_el("menu-item-component-remove");
    const jage::ui::Element* rm_tip = app.main_window().doc->tooltip_element();
    JAGE_CHECK(rm_tip != nullptr && rm_tip->tooltip() == "inherited from prefab: cannot remove");

    // Use the colour picker and the field context menu.
    app.main_window().doc->menu().close();
    (void)app.frame(0.016f);
    const jage::ui::Element* color_row = app.main_window().doc->root().find("field-Light-color");
    const jage::ui::Element* color_swatch = app.main_window().doc->root().find("color-swatch-Light-color");
    JAGE_CHECK(color_row != nullptr && color_swatch != nullptr);
    bool has_xyzw = false;
    if (color_row != nullptr) {
        color_row->visit([&](const jage::ui::Element& el) {
            if (el.text() == "x" || el.text() == "y" || el.text() == "z" || el.text() == "w") has_xyzw = true;
        });
    }
    JAGE_CHECK(!has_xyzw);
    click_el("color-swatch-Light-color", jage::platform::MouseButton::Left);
    bool has_r = false, has_g = false, has_b = false, has_a = false;
    app.main_window().doc->root().visit([&](const jage::ui::Element& el) {
        if (el.text() == "R") has_r = true;
        if (el.text() == "G") has_g = true;
        if (el.text() == "B") has_b = true;
        if (el.text() == "A") has_a = true;
    });
    JAGE_CHECK(has_r && has_g && has_b && has_a);
    click_el("color-swatch-Light-color", jage::platform::MouseButton::Left);
    click_el("color-swatch-Light-color", jage::platform::MouseButton::Right);
    JAGE_CHECK(app.main_window().doc->menu().is_open());
    const jage::ui::Element* color_copy = app.main_window().doc->root().find("menu-item-property-copy");
    JAGE_CHECK(color_copy != nullptr && color_copy->tooltip() == "Copy Light/color");
    app.main_window().doc->menu().close();
    (void)app.frame(0.016f);

    // 3. Right-click overridden field-Light-intensity to open the field context menu with prefab override actions.
    JAGE_CHECK(ui_s.run("property.copy", obj({{"id", j::Value(crate.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}})).ok);
    click_el("field-Light-intensity", jage::platform::MouseButton::Right);
    JAGE_CHECK(app.main_window().doc->menu().is_open());
    JAGE_CHECK(app.main_window().doc->root().find("menu-item-property-copy") != nullptr);
    JAGE_CHECK(app.main_window().doc->root().find("menu-item-property-paste") != nullptr);
    JAGE_CHECK(app.main_window().doc->root().find("menu-item-property-reset") != nullptr);
    JAGE_CHECK(app.main_window().doc->root().find("menu-item-prefab-revert-field") != nullptr);
    JAGE_CHECK(app.main_window().doc->root().find("menu-item-prefab-apply-field") != nullptr);

    // 4. Transform is first already and stays; multi-select LampPost_A + LampPost_B + Crate.
    app.main_window().doc->menu().close();
    JAGE_CHECK(!ui_s.run("component.move_up", obj({{"id", j::Value(lamp1.str())}, {"type", j::Value("Transform")}})).ok);
    ui_s.select({lamp1, lamp2, crate}, lamp1);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(app.frame(0.016f));

    // 5. Select LampPost_A and apply ONLY Light.intensity to prefab -> 1 override (range) remains.
    ui_s.select({lamp1}, lamp1);
    JAGE_CHECK(ui_s.run("prefab.apply", obj({{"id", j::Value(lamp1.str())}, {"component", j::Value("Light")}, {"field", j::Value("intensity")}})).ok);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(app.frame(0.016f));
    const jage::ui::Element* ov_btn = app.main_window().doc->root().find("prefab-overrides-btn");
    JAGE_CHECK(ov_btn != nullptr && ov_btn->text() == "Overrides (1)");

    // 6. A locked Inspector's menu row edits the locked object, though another scene is active by the time the row runs.
    const std::string home = ui_s.active()->name;
    ui_s.select({crate}, crate);
    JAGE_CHECK(ui_s.run("inspector.lock", obj({{"on", j::Value(true)}})).ok && ui_s.inspector_lock() != nullptr);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(app.frame(0.016f));
    JAGE_CHECK(ui_s.run("scene.new", obj({{"name", j::Value("elsewhere")}, {"camera_and_light", j::Value(false)}})).ok);
    ui_s.set_active("elsewhere");
    for (int i = 0; i < 3; ++i) JAGE_CHECK(app.frame(0.016f));
    click_el("menu-Light", jage::platform::MouseButton::Left);
    JAGE_CHECK(app.main_window().doc->menu().is_open());
    click_el("menu-item-component-remove", jage::platform::MouseButton::Left);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(app.frame(0.016f));
    const sc::Entity* locked = ui_s.document(home) != nullptr ? ui_s.document(home)->doc->find(crate) : nullptr;
    JAGE_CHECK(locked != nullptr && !locked->components.contains("Light") && ui_s.active()->name == "elsewhere");
    JAGE_CHECK(ui_s.run("inspector.lock", obj({{"on", j::Value(false)}})).ok);
}

JAGE_TEST(inspector_menu, paste_commands_replay_and_work_from_cli_and_per_seat_clipboard) {
    const jage::test::TempDir dir("im-replay");
    const std::string log_path = jage::platform::join(dir.path(), "cache/paste.log");
    std::string err;
    JAGE_CHECK(sc::Project::create(dir.path(), "im-replay", err));
    std::string dst_str, other_str;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(dir.path(), err));
        s.set_command_log(log_path);
        JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
        const sc::LocalId src = created_id(s.run("entity.create", obj({{"name", j::Value("Src")}})));
        const sc::LocalId dst = created_id(s.run("entity.create", obj({{"name", j::Value("Dst")}})));
        const sc::LocalId other = created_id(s.run("entity.create", obj({{"name", j::Value("Other")}})));
        JAGE_CHECK(src.valid() && dst.valid() && other.valid());
        dst_str = dst.str();
        other_str = other.str();
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(src.str())}, {"type", j::Value("Light")}, {"value", light_val(6.5, 19.0)}})).ok);
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(other.str())}, {"type", j::Value("Light")}, {"value", light_val(1.0, 4.0)}})).ok);
        JAGE_CHECK(s.run("component.copy", obj({{"id", j::Value(src.str())}, {"type", j::Value("Light")}})).ok);
        JAGE_CHECK(s.run("component.paste_new", obj({{"id", j::Value(dst.str())}})).ok);
        JAGE_CHECK(s.run("component.paste_values", obj({{"id", j::Value(other.str())}, {"type", j::Value("Light")}})).ok);
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(src.str())}, {"type", j::Value("Light")}, {"field", j::Value("range")}, {"value", j::Value(33.0)}})).ok);
        JAGE_CHECK(s.run("property.copy", obj({{"id", j::Value(src.str())}, {"type", j::Value("Light")}, {"field", j::Value("range")}})).ok);
        JAGE_CHECK(s.run("property.paste", obj({{"id", j::Value(dst.str())}, {"type", j::Value("Light")}, {"field", j::Value("range")}})).ok);
        JAGE_CHECK(s.run("scene.save").ok);
        s.set_command_log("");
    }
    // Replay the recorded log in a fresh project and fresh session with an empty clipboard.
    const jage::test::TempDir replay_dir("im-replay-out");
    JAGE_CHECK(sc::Project::create(replay_dir.path(), "im-replay", err));
    {
        ed::Session rs;
        rs.autosave_enabled = false;
        JAGE_CHECK(rs.open_project(replay_dir.path(), err));
        std::size_t applied = 0;
        JAGE_CHECK(rs.replay(log_path, applied, err));
        JAGE_CHECK(applied > 0 && rs.active() != nullptr);
        const sc::Entity* dst_e = rs.active()->doc->find(sc::LocalId::parse(dst_str));
        const sc::Entity* other_e = rs.active()->doc->find(sc::LocalId::parse(other_str));
        JAGE_CHECK(dst_e != nullptr && dst_e->components.contains("Light"));
        JAGE_CHECK(other_e != nullptr && other_e->components.contains("Light"));
        JAGE_CHECK(near(dst_e->components.at("Light").find("intensity")->as_double(), 6.5));
        JAGE_CHECK(near(dst_e->components.at("Light").find("range")->as_double(), 33.0));
        JAGE_CHECK(near(other_e->components.at("Light").find("intensity")->as_double(), 6.5));
        JAGE_CHECK(near(other_e->components.at("Light").find("range")->as_double(), 19.0));
    }
    // CLI twins with explicit value= work without an in-session clipboard.
    const jage::test::TempDir cli_dir("im-cli");
    JAGE_CHECK(sc::Project::create(cli_dir.path(), "im-cli", err));
    std::string target_id;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(cli_dir.path(), err) && s.open_scene("main", err) != nullptr);
        target_id = created_id(s.run("entity.create", obj({{"name", j::Value("CliTarget")}}))).str();
        JAGE_CHECK(s.run("scene.save").ok);
    }
    jage::platform::ProcessResult pr;
    const std::string id_arg = "id=" + target_id;
    const std::string val_arg = "value=" + j::write_line(light_val(8.5, 22.0));
    const std::array<std::string_view, 8> paste_new_args{"edit", "component.paste_new", "--project", cli_dir.path(), "--scene", "main", id_arg, val_arg};
    // missing type with value must fail cleanly
    JAGE_CHECK(jage::platform::run_process(jage::platform::ProgramClass::Engine, JAGE_CLI_BINARY, paste_new_args, pr) && pr.exit_code != 0);
    const std::array<std::string_view, 9> paste_new_ok{"edit", "component.paste_new", "--project", cli_dir.path(), "--scene", "main", id_arg, "type=Light", val_arg};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, paste_new_ok, pr, 0));
    const std::array<std::string_view, 10> prop_paste_ok{"edit", "property.paste", "--project", cli_dir.path(), "--scene", "main", id_arg, "type=Light", "field=range", "value=41.0"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, prop_paste_ok, pr, 0));
    {
        ed::Session check;
        check.autosave_enabled = false;
        JAGE_CHECK(check.open_project(cli_dir.path(), err) && check.open_scene("main", err) != nullptr);
        const sc::Entity* e = check.active()->doc->find(sc::LocalId::parse(target_id));
        JAGE_CHECK(e != nullptr && e->components.contains("Light"));
        JAGE_CHECK(near(e->components.at("Light").find("intensity")->as_double(), 8.5));
        JAGE_CHECK(near(e->components.at("Light").find("range")->as_double(), 41.0));
    }
    // Each seat has its own clipboard.
    MenuFixture seat_f("im-seat");
    JAGE_CHECK(seat_f.ok);
    const sc::LocalId sa = seat_f.add_entity("SeatA", 0.0, 2.0, 8.0);
    const sc::LocalId sb = seat_f.add_entity("SeatB", 1.0, 9.0, 20.0);
    JAGE_CHECK(seat_f.s.run("component.copy", obj({{"id", j::Value(sa.str())}, {"type", j::Value("Light")}})).ok);
    ed::Seat remote;
    remote.name = "peer";
    {
        const ed::SeatScope scope(seat_f.s, &remote);
        JAGE_CHECK(ed::inspector_clipboard_component_type(seat_f.s).empty());
        JAGE_CHECK(seat_f.s.run("component.copy", obj({{"id", j::Value(sb.str())}, {"type", j::Value("Transform")}})).ok);
        JAGE_CHECK(ed::inspector_clipboard_component_type(seat_f.s) == "Transform");
    }
    JAGE_CHECK(ed::inspector_clipboard_component_type(seat_f.s) == "Light");
}

JAGE_TEST(inspector_menu, prefab_single_component_path_child_multi_revert_placement_and_multi_property_set) {
    MenuFixture f("im-prefab-paths");
    JAGE_CHECK(f.ok);
    const sc::LocalId root_src = f.add_entity("LampRoot", 0.0, 2.0, 10.0);
    const sc::LocalId child_src = created_id(f.s.run("entity.create", obj({{"name", j::Value("Bulb")}, {"parent", j::Value(root_src.str())}})));
    JAGE_CHECK(child_src.valid());
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(child_src.str())}, {"type", j::Value("Light")}, {"value", light_val(1.0, 5.0)}})).ok);
    f.s.select({root_src}, root_src);
    JAGE_CHECK(f.s.run("prefab.create", obj({{"name", j::Value("Lamp")}})).ok);
    const sc::LocalId inst1 = f.s.primary();
    const sc::LocalId inst2 = created_id(f.s.run("prefab.instantiate", obj({{"path", j::Value("prefabs/Lamp")}})));
    JAGE_CHECK(inst1.valid() && inst2.valid());

    // Applying overrides keeps the instance placement.
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(inst1.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec3(9.0, 2.0, 3.0)}})).ok);
    const ed::CommandResult tf_apply = f.s.run("prefab.apply", obj({{"id", j::Value(inst1.str())}, {"component", j::Value("Transform")}}));
    JAGE_CHECK(!tf_apply.ok);
    const std::vector<jage::ui::MenuItem> tf_menu = ed::inspector_component_menu_items(f.s, {inst1}, "Transform");
    JAGE_CHECK(std::none_of(tf_menu.begin(), tf_menu.end(), [](const jage::ui::MenuItem& m) { return m.name == "prefab-apply-component"; }));

    // Each instance keeps its Light inherited.
    JAGE_CHECK(f.s.run("property.set", obj({
        {"ids", arr_str({inst1.str(), inst2.str()})},
        {"type", j::Value("Light")},
        {"field", j::Value("intensity")},
        {"value", j::Value(7.0)},
    })).ok);
    const sc::Entity* e1 = f.s.active()->doc->find(inst1);
    const sc::Entity* e2 = f.s.active()->doc->find(inst2);
    JAGE_CHECK(e1 != nullptr && e2 != nullptr && !e1->components.contains("Light") && !e2->components.contains("Light"));
    JAGE_CHECK(near(ed::prefab_effective_root_components(f.s, *e1).at("Light").find("intensity")->as_double(), 7.0));
    JAGE_CHECK(near(ed::prefab_effective_root_components(f.s, *e2).at("Light").find("intensity")->as_double(), 7.0));

    // Multi-id prefab.revert (single-field and revert-all) reverts both instances in one step.
    JAGE_CHECK(f.s.run("property.set", obj({
        {"ids", arr_str({inst1.str(), inst2.str()})},
        {"type", j::Value("Light")},
        {"field", j::Value("range")},
        {"value", j::Value(25.0)},
    })).ok);
    JAGE_CHECK(f.s.run("prefab.revert", obj({{"ids", arr_str({inst1.str(), inst2.str()})}, {"component", j::Value("Light")}, {"field", j::Value("intensity")}})).ok);
    JAGE_CHECK(near(ed::prefab_effective_root_components(f.s, *f.s.active()->doc->find(inst1)).at("Light").find("intensity")->as_double(), 2.0));
    JAGE_CHECK(near(ed::prefab_effective_root_components(f.s, *f.s.active()->doc->find(inst2)).at("Light").find("intensity")->as_double(), 2.0));
    JAGE_CHECK(near(ed::prefab_effective_root_components(f.s, *f.s.active()->doc->find(inst1)).at("Light").find("range")->as_double(), 25.0));
    JAGE_CHECK(f.s.run("prefab.revert", obj({{"ids", arr_str({inst1.str(), inst2.str()})}})).ok);
    JAGE_CHECK(near(ed::prefab_effective_root_components(f.s, *f.s.active()->doc->find(inst1)).at("Light").find("range")->as_double(), 10.0));
    JAGE_CHECK(near(ed::prefab_effective_root_components(f.s, *f.s.active()->doc->find(inst2)).at("Light").find("range")->as_double(), 10.0));

    // Single-component apply (prefab.apply component=Light) pushes both intensity and range to the prefab.
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(inst1.str())}, {"type", j::Value("Light")}, {"field", j::Value("intensity")}, {"value", j::Value(4.5)}})).ok);
    JAGE_CHECK(f.s.run("property.set", obj({{"id", j::Value(inst1.str())}, {"type", j::Value("Light")}, {"field", j::Value("range")}, {"value", j::Value(18.0)}})).ok);
    JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", j::Value(inst1.str())}, {"component", j::Value("Light")}})).ok);
    JAGE_CHECK(near(ed::prefab_effective_root_components(f.s, *f.s.active()->doc->find(inst2)).at("Light").find("intensity")->as_double(), 4.5));
    JAGE_CHECK(near(ed::prefab_effective_root_components(f.s, *f.s.active()->doc->find(inst2)).at("Light").find("range")->as_double(), 18.0));

    // Per-field apply of an instance's own added component via path=.
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(inst1.str())}, {"type", j::Value("Camera")}, {"value", obj({{"fov", j::Value(75.0)}})}})).ok);
    JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", j::Value(inst1.str())}, {"path", j::Value("Camera/fov")}})).ok);
    const auto eff2_cam = ed::prefab_effective_root_components(f.s, *f.s.active()->doc->find(inst2));
    JAGE_CHECK(eff2_cam.contains("Camera") && near(eff2_cam.at("Camera").find("fov")->as_double(), 75.0));

    // Child override path (<prefab_child_id>/<Comp>/<field>) apply updates the child inside the prefab.
    sc::PrefabCache cache;
    const sc::Document* pdoc = f.s.prefab_loader(cache)("prefabs/Lamp");
    JAGE_CHECK(pdoc != nullptr && pdoc->roots().size() == 1);
    const sc::Entity* proot = pdoc->find(pdoc->roots().front());
    JAGE_CHECK(proot != nullptr && proot->children.size() == 1);
    if (proot == nullptr || proot->children.empty()) return;
    const std::string child_ov = proot->children.front().str() + "/Light/intensity";
    JAGE_CHECK(f.s.apply(sc::cmd_set_override(inst1, child_ov, j::Value(9.5))).ok);
    JAGE_CHECK(f.s.run("prefab.apply", obj({{"id", j::Value(inst1.str())}, {"path", j::Value(child_ov)}})).ok);
    sc::PrefabCache cache2;
    const sc::Document* pdoc2 = f.s.prefab_loader(cache2)("prefabs/Lamp");
    JAGE_CHECK(pdoc2 != nullptr);
    const sc::Entity* pchild2 = pdoc2->find(proot->children.front());
    JAGE_CHECK(pchild2 != nullptr && near(pchild2->components.at("Light").find("intensity")->as_double(), 9.5));
}
