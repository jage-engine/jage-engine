// Inspector attributes (manual 14, "Inspector attributes"): layout, conditions, tables, buttons and windows, from C++ and from C#.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/validators.hpp"
#include "jage/test/timing.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/project.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sim/sim.hpp"
#include "jage/scripting/host.hpp"
#include "jage/test/csharp.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/style.hpp"

namespace ed = jage::editor;
namespace j = jage::core::json;
namespace s = jage::schema;
namespace sc = jage::scripting;

enum class AttrMode : std::uint8_t { Melee = 0, Ranged = 1 };
JAGE_ENUM(AttrMode, {"Melee", 0}, {"Ranged", 1});
struct AttrLoot { std::int32_t count = 1; float weight = 0.5f; };
JAGE_STRUCT(AttrLoot, 1) { JAGE_FIELD(count); JAGE_FIELD(weight); }
struct AttrShowcase {
    AttrMode mode = AttrMode::Melee;
    float range = 10, min_damage = 1, max_damage = 4;
    s::Buffer<AttrLoot> loot;
    float luck = 0, cooldown = 0.5f;
    std::int32_t hits = 3;
    bool charged = false;
    std::int32_t seed = 7;
};
JAGE_COMPONENT(AttrShowcase, 1) {
    b.inspector("button=ResetHits|Reset hits|foldout:Advanced;button=Missing|");
    JAGE_FIELD(mode).inspector("tab=Tabs/Combat;group=Stats;order=-1");
    JAGE_FIELD(range).inspector("tab=Tabs/Combat;group=Stats;show_if=mode=Ranged");
    JAGE_FIELD(min_damage).inspector("tab=Tabs/Combat;row=Damage;label=Min");
    JAGE_FIELD(max_damage).inspector("tab=Tabs/Combat;row=Damage;label=Max");
    JAGE_FIELD(loot).inspector("tab=Tabs/Combat;table");
    JAGE_FIELD(luck).inspector("tab=Tabs/Extra");
    JAGE_FIELD(cooldown).inspector("foldout=Advanced;title=Tuning;warning=Seconds between attacks");
    JAGE_FIELD(hits).inspector("foldout=Advanced;read_only");
    JAGE_FIELD(charged).inspector("foldout=Advanced;enable_if=CanCharge();hide_label");
    JAGE_FIELD(seed).inspector("disable_if=play");
}

namespace {
std::thread::id g_condition_thread;
std::int32_t can_charge(void* v) {
    g_condition_thread = std::this_thread::get_id();
    return static_cast<AttrShowcase*>(v)->cooldown > 1 ? 1 : 0;
}
std::int32_t reset_hits(void* v) {
    auto* a = static_cast<AttrShowcase*>(v);
    a->hits = 0;
    a->cooldown = 2;
    return 0;
}

j::Value parse(const std::string& text) {
    j::Value v;
    j::ParseError e;
    (void)j::parse(text, v, e);
    return v;
}
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) {
    j::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

// a project with one entity holding `type` with `value`; its id
std::string entity_with(ed::Session& s, const std::string& root, const std::string& type, const std::string& value) {
    std::string error;
    (void)jage::scene::Project::create(root, "attrs", error);
    if (!s.open_project(root, error)) { std::printf("    open: %s\n", error.c_str()); return {}; }
    if (s.active() == nullptr && !s.run("scene.open", obj({{"name", j::Value("main")}})).ok) return {};
    const ed::CommandResult made = s.run("entity.create", obj({{"name", j::Value("Showcase")}}));
    const std::string id = made.value.find("created") != nullptr ? made.value.find("created")->as_string() : s.primary().str();
    if (!s.run("component.add", parse(R"({"id": ")" + id + R"(", "type": ")" + type + R"(", "value": )" + value + "}")).ok) return {};
    return id;
}
const j::Value& component(ed::Session& s, const std::string& id, const std::string& type) {
    return s.active()->doc->find(jage::scene::LocalId::parse(id))->components.at(type);
}
jage::ui::Element* field_input(jage::ui::Element* row) {
    jage::ui::Element* found = nullptr;
    if (row != nullptr) row->visit([&](jage::ui::Element& e) { if (found == nullptr && (e.type() == "TextField" || e.type() == "Toggle" || e.type() == "Dropdown")) found = &e; });
    return found;
}
const j::Value* row_named(const j::Value& rows, const std::string& name) {
    for (const j::Value& r : rows.as_array()) if (r.find("name") != nullptr && r.find("name")->as_string() == name) return &r;
    return nullptr;
}
}  // namespace

// Each attribute in the panel: tabs, a group, a row, a table, a foldout with title and warning, labels, read-only, a field and a
// method condition (run off the frame thread), play-mode lock, buttons; a tab choice, a fold, a button's undo step and the CLI twin.
JAGE_TEST(inspector_attributes, a_component_with_each_attribute_lays_out_and_its_conditions_hide_and_lock_fields) {
    sc::register_inspector_method("AttrShowcase", "CanCharge", &can_charge, 0);
    sc::register_inspector_method("AttrShowcase", "ResetHits", &reset_hits, 0);
    const jage::test::TempDir root("inspector-attributes", false);
    ed::Session s;
    s.autosave_enabled = false;
    const std::string id = entity_with(s, root.path(), "AttrShowcase", R"({"loot": [{"count": 2, "weight": 1.5}, {"count": 5, "weight": 0.25}]})");
    JAGE_CHECK(!id.empty());
    if (id.empty()) return;
    (void)s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(id)})}, {"primary", j::Value(id)}}));
    std::unique_ptr<ed::Panel> panel = ed::make_panel("inspector");
    jage::ui::Document doc;
    const auto build = [&] {
        doc.root().clear_children();
        panel->build(s, doc.root());
        doc.set_size(600, 4000);
        (void)doc.update();  // the table's virtual rows bind in the layout
    };
    build();
    const std::int64_t t0 = jage::platform::monotonic_ns();
    for (int i = 0; i < 100; ++i) build();
    std::printf("    the inspector of the component with every attribute builds in %.3f ms (mean of 100, answers cached)\n", static_cast<double>(jage::platform::monotonic_ns() - t0) / 1e8);
    jage::ui::Element& r = doc.root();
    // tabs: Combat shows, Extra does not; the group, the row with its labels, the table with its two rows
    JAGE_CHECK(r.find("tab-AttrShowcase-Tabs-Combat") != nullptr && r.find("tab-AttrShowcase-Tabs-Combat")->has_class("jage-tab--active"));
    JAGE_CHECK(r.find("tab-AttrShowcase-Tabs-Extra") != nullptr && r.find("field-AttrShowcase-luck") == nullptr);
    JAGE_CHECK(r.find("group-AttrShowcase-Stats") != nullptr && r.find("group-AttrShowcase-Stats")->find("field-AttrShowcase-mode") != nullptr);
    jage::ui::Element* row = r.find("row-AttrShowcase-Damage");
    JAGE_CHECK(row != nullptr && row->find("field-AttrShowcase-min_damage") != nullptr && row->find("field-AttrShowcase-max_damage") != nullptr);
    if (row != nullptr && row->find("field-AttrShowcase-min_damage") != nullptr) JAGE_CHECK(row->find("field-AttrShowcase-min_damage")->children()[0]->text() == "Min");
    JAGE_CHECK(r.find("table-row-AttrShowcase-loot.0") != nullptr && r.find("table-row-AttrShowcase-loot.1") != nullptr && r.find("table-row-AttrShowcase-loot.2") == nullptr);
    // a field condition: range shows only while mode is Ranged
    JAGE_CHECK(r.find("field-AttrShowcase-range") == nullptr);
    // the foldout: title, warning, a read-only field, a method condition answered on another thread, a hidden label
    JAGE_CHECK(r.find("foldout-AttrShowcase-Advanced") != nullptr && r.find("field-AttrShowcase-cooldown") != nullptr);
    bool title = false, warning = false;
    r.visit([&](const jage::ui::Element& e) { title = title || (e.has_class("jage-attr-title") && e.text() == "Tuning"); warning = warning || (e.has_class("jage-attr-info--warning") && e.text() == "Seconds between attacks"); });
    JAGE_CHECK(title && warning);
    JAGE_CHECK(field_input(r.find("field-AttrShowcase-hits")) != nullptr && !field_input(r.find("field-AttrShowcase-hits"))->enabled());
    JAGE_CHECK(field_input(r.find("field-AttrShowcase-charged")) != nullptr && !field_input(r.find("field-AttrShowcase-charged"))->enabled());
    JAGE_CHECK(g_condition_thread != std::thread::id{} && g_condition_thread != std::this_thread::get_id());
    if (jage::ui::Element* charged = r.find("field-AttrShowcase-charged")) {
        const auto& style = charged->children()[0]->inline_style();
        JAGE_CHECK(std::any_of(style.begin(), style.end(), [](const jage::ui::Declaration& d) { return d.property == "display" && d.value == "none"; }));
    }
    JAGE_CHECK(field_input(r.find("field-AttrShowcase-seed")) != nullptr && field_input(r.find("field-AttrShowcase-seed"))->enabled());
    // buttons: one whose method is loaded, one whose is not
    JAGE_CHECK(r.find("button-AttrShowcase-ResetHits") != nullptr && r.find("button-AttrShowcase-ResetHits")->enabled());
    JAGE_CHECK(r.find("button-AttrShowcase-Missing") != nullptr && !r.find("button-AttrShowcase-Missing")->enabled());
    // the field condition follows the value
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("AttrShowcase")}, {"field", j::Value("mode")}, {"value", j::Value("Ranged")}})).ok);
    build();
    JAGE_CHECK(r.find("field-AttrShowcase-range") != nullptr);
    // the table's + adds a row through property.set
    if (jage::ui::Element* add = r.find("table-add-AttrShowcase-loot")) add->on_click(*add);
    JAGE_CHECK(component(s, id, "AttrShowcase").find("loot")->as_array().size() == 3);
    build();
    // a cell of a virtual row edits its own path, one undo step
    jage::ui::Element* cell = field_input(r.find("field-AttrShowcase-loot.1.count"));
    JAGE_CHECK(cell != nullptr && cell->type() == "TextField");
    if (cell != nullptr && cell->on_change) {
        cell->set_text("9");
        cell->on_change(*cell);
    }
    JAGE_CHECK(component(s, id, "AttrShowcase").find("loot")->as_array()[1].find("count")->as_double() == 9);
    JAGE_CHECK(s.run("edit.undo").ok && component(s, id, "AttrShowcase").find("loot")->as_array()[1].find("count")->as_double() == 5);
    // a button: one undo step for every field the method changed; the method condition answers for the new value
    const ed::CommandResult pressed = s.run("inspector.invoke", obj({{"id", j::Value(id)}, {"type", j::Value("AttrShowcase")}, {"method", j::Value("ResetHits")}}));
    JAGE_CHECK(pressed.ok && pressed.value.find("changed")->as_array().size() == 2);
    JAGE_CHECK(component(s, id, "AttrShowcase").find("hits")->as_double() == 0 && component(s, id, "AttrShowcase").find("cooldown")->as_double() == 2);
    build();
    JAGE_CHECK(field_input(r.find("field-AttrShowcase-charged")) != nullptr && field_input(r.find("field-AttrShowcase-charged"))->enabled());
    JAGE_CHECK(s.run("edit.undo").ok && component(s, id, "AttrShowcase").find("hits")->as_double() == 3 && component(s, id, "AttrShowcase").find("cooldown")->as_double() == 0.5);
    const ed::CommandResult missing = s.run("inspector.invoke", obj({{"id", j::Value(id)}, {"type", j::Value("AttrShowcase")}, {"method", j::Value("Missing")}}));
    JAGE_CHECK(!missing.ok && missing.error.find("is not loaded") != std::string::npos);
    // a tab choice and a fold, kept per user
    JAGE_CHECK(s.run("inspector.tab", obj({{"type", j::Value("AttrShowcase")}, {"strip", j::Value("Tabs")}, {"tab", j::Value("Extra")}})).ok);
    JAGE_CHECK(s.run("inspector.fold", obj({{"type", j::Value("AttrShowcase/Advanced")}})).ok);
    build();
    JAGE_CHECK(r.find("field-AttrShowcase-luck") != nullptr && r.find("field-AttrShowcase-mode") == nullptr && r.find("field-AttrShowcase-cooldown") == nullptr);
    JAGE_CHECK(!s.run("inspector.tab", obj({{"type", j::Value("AttrShowcase")}, {"strip", j::Value("Tabs")}, {"tab", j::Value("Nowhere")}})).ok);
    // the twin: inspector.layout answers what the panel shows
    const ed::CommandResult layout = s.run("inspector.layout", obj({{"id", j::Value(id)}}));
    JAGE_CHECK(layout.ok);
    if (!layout.ok) return;
    const j::Value& rows = *layout.value.find("components")->find("AttrShowcase");
    std::printf("    layout: %s\n", j::write_line(rows).c_str());
    JAGE_CHECK(rows.as_array().size() == 12 && row_named(rows, "mode") == &rows.as_array()[0]);
    JAGE_CHECK(row_named(rows, "range")->find("visible")->as_bool() && !row_named(rows, "range")->find("in_view")->as_bool());
    JAGE_CHECK(row_named(rows, "luck")->find("in_view")->as_bool() && !row_named(rows, "cooldown")->find("in_view")->as_bool());
    JAGE_CHECK(!row_named(rows, "hits")->find("enabled")->as_bool() && !row_named(rows, "charged")->find("enabled")->as_bool());
    JAGE_CHECK(row_named(rows, "ResetHits")->find("loaded")->as_bool() && !row_named(rows, "Missing")->find("loaded")->as_bool());
    JAGE_CHECK(row_named(rows, "loot")->find("table") != nullptr && row_named(rows, "min_damage")->find("label")->as_string() == "Min");
    // cost with a 1000-row table and a method condition on the same value, its answer cached
    j::Array many;
    for (int i = 0; i < 1000; ++i) many.emplace_back(obj({{"count", j::Value(static_cast<std::int64_t>(i))}, {"weight", j::Value(0.5)}}));
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("AttrShowcase")}, {"field", j::Value("loot")}, {"value", j::Value(std::move(many))}})).ok);
    JAGE_CHECK(s.run("inspector.tab", obj({{"type", j::Value("AttrShowcase")}, {"strip", j::Value("Tabs")}, {"tab", j::Value("Combat")}})).ok);
    JAGE_CHECK(s.run("inspector.fold", obj({{"type", j::Value("AttrShowcase/Advanced")}, {"folded", j::Value(false)}})).ok);
    build();
    // only the rows in view hold widgets; scrolling binds the others
    jage::ui::Element* rows_view = r.find("table-rows-AttrShowcase-loot");
    JAGE_CHECK(rows_view != nullptr && rows_view->item_count() == 1000 && rows_view->child_count() < 200);
    JAGE_CHECK(r.find("table-row-AttrShowcase-loot.999") == nullptr);
    if (rows_view != nullptr) {
        rows_view->scroll_to_index(999);
        (void)doc.update();
        JAGE_CHECK(r.find("table-row-AttrShowcase-loot.999") != nullptr && r.find("field-AttrShowcase-loot.999.count") != nullptr);
    }
    const std::int64_t t1 = jage::platform::monotonic_ns();
    for (int i = 0; i < 20; ++i) build();
    std::printf("    with a 1000-row table it builds and lays out in %.3f ms (mean of 20, answers cached)\n", static_cast<double>(jage::platform::monotonic_ns() - t1) / 2e7);
}

// The inspector of a component with every attribute as the editor draws it (Metal; editor.shell compares the chrome on every backend).
JAGE_TEST(inspector_attributes, the_inspector_with_every_attribute_matches_its_reference_image) {
    sc::register_inspector_method("AttrShowcase", "CanCharge", &can_charge, 0);
    sc::register_inspector_method("AttrShowcase", "ResetHits", &reset_hits, 0);
    const jage::test::TempDir root("inspector-attributes-image", false);
    std::string error;
    (void)jage::scene::Project::create(root.path(), "attrs", error);
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    const bool started = app.init(error);
    if (!started) std::printf("    no editor app: %s\n", error.c_str());
    JAGE_CHECK(started);
    if (!started) return;
    app.set_size(1280, 1000);
    JAGE_CHECK(app.open_project(root.path(), error) && s.active() != nullptr);
    const ed::CommandResult made = s.run("entity.create", obj({{"name", j::Value("Showcase")}}));
    const std::string id = made.value.find("created") != nullptr ? made.value.find("created")->as_string() : s.primary().str();
    JAGE_CHECK(s.run("component.add", parse(R"({"id": ")" + id + R"(", "type": "AttrShowcase", "value": {"mode": "Ranged", "loot": [{"count": 2, "weight": 1.5}]}})")).ok);
    (void)s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(id)})}, {"primary", j::Value(id)}}));
    // Bug: a condition is answered on another thread, and on a loaded machine three frames ended before the answer: the picture showed the field enabled
    const auto answered = [&] {
        const ed::CommandResult layout = s.run("inspector.layout", obj({{"id", j::Value(id)}}));
        const j::Value* shown = layout.ok ? layout.value.find("components")->find("AttrShowcase") : nullptr;
        return shown != nullptr && std::none_of(shown->as_array().begin(), shown->as_array().end(), [](const j::Value& row) { return row.find("pending") != nullptr && row.find("pending")->as_bool(); });
    };
    const jage::test::HangDeadline deadline(30.0);
    do JAGE_CHECK(app.frame(0.016f)); while (!answered() && deadline.open());
    JAGE_CHECK(answered());
    const ed::CommandResult answers = s.run("inspector.layout", obj({{"id", j::Value(id)}}));
    JAGE_CHECK(answers.ok);
    if (const j::Value* rows = answers.ok ? answers.value.find("components")->find("AttrShowcase") : nullptr)
        for (const j::Value& row : rows->as_array())
            if (const j::Value* why = row.find("condition")) { std::printf("    a condition without an answer: %s\n", why->as_string().c_str()); JAGE_CHECK(false); }
    for (int i = 0; i < 3; ++i) JAGE_CHECK(app.frame(0.016f));
    jage::ui::Element* ins = app.main_window().doc->root().find("panel-inspector");
    JAGE_CHECK(ins != nullptr && ins->find("button-AttrShowcase-ResetHits") != nullptr && ins->find("field-AttrShowcase-range") != nullptr);
    if (ins == nullptr || !jage::test::require_native_backend("inspector attribute image")) return;
    if (app.device()->capabilities().backend != jage::rhi::Backend::Metal) return;
    std::vector<std::uint8_t> window, pixels, ref;
    JAGE_CHECK(app.screenshot(window, error));
    const std::size_t width = 1280;
    JAGE_CHECK(window.size() == width * 1000 * 4);
    const jage::ui::Rect box = ins->box().world;
    const auto x0 = static_cast<std::size_t>(box.x), y0 = static_cast<std::size_t>(box.y);
    const auto w = static_cast<std::size_t>(box.width), h = static_cast<std::size_t>(box.height);
    for (std::size_t y = y0; y < y0 + h && (y * width + x0 + w) * 4 <= window.size(); ++y)
        pixels.insert(pixels.end(), window.begin() + static_cast<std::ptrdiff_t>((y * width + x0) * 4), window.begin() + static_cast<std::ptrdiff_t>((y * width + x0 + w) * 4));
    std::printf("    the inspector panel: %zu x %zu\n", w, h);
    const std::string file = std::string(JAGE_EDITOR_REFS) + "/inspector-attributes.rgba";
    if (jage::test::load_reference(file, pixels, ref, true)) {
        const std::size_t diff = jage::rhi::compare_reference(pixels, ref, 3);
        if (diff != 0) { std::printf("    %zu bytes differ from the reference of %zu x %zu\n", diff, w, h); jage::test::keep_actual(file, pixels); }
        JAGE_CHECK(diff == 0);
    }
}

// The services fixture's C# IaShowcase and IaSpawner: their attributes reach the registry, their buttons and condition run through
// the generated thunks, a throw is reported, the window is a panel, and an unload takes the methods away.
JAGE_TEST(inspector_attributes, a_cs_component_and_window_reach_the_inspector_with_their_attributes_and_methods) {
    std::string dll;
    if (!jage::test::require_csharp_file("ServicesFixture.dll", dll)) return;
    jage::ecs::World w;
    jage::sim::Simulation sim(w, 30);
    sc::ScriptHost host(w, sim);
    s::set_owner_thread();
    std::string error;
    JAGE_CHECK(host.load_assembly(dll, error) && host.units().size() == 1);
    if (host.units().size() != 1) { std::printf("    load: %s\n", error.c_str()); return; }
    const s::Type* t = s::find_type("IaShowcase");
    const s::Type* win = s::find_type("IaSpawner");
    JAGE_CHECK(t != nullptr && win != nullptr);
    if (t == nullptr || win == nullptr) return;
    const auto field = [&](const char* name) -> const s::Field* { for (const s::Field& f : t->fields) if (f.name == name) return &f; return nullptr; };
    for (const s::Field& f : t->fields) std::printf("    %s: %s\n", std::string(f.name).c_str(), std::string(f.inspector).c_str());
    std::printf("    type: %s; window: %s\n", std::string(t->inspector).c_str(), std::string(win->inspector).c_str());
    JAGE_CHECK(field("mode")->inspector == "tab=Tabs/Combat;group=Stats;order=-1");
    JAGE_CHECK(field("range")->inspector == "tab=Tabs/Combat;group=Stats;show_if=mode=Ranged");
    JAGE_CHECK(field("minDamage")->inspector == "tab=Tabs/Combat;row=Damage;label=Min");
    JAGE_CHECK(field("loot")->inspector == "tab=Tabs/Loot;table");
    JAGE_CHECK(field("cooldown")->inspector == "foldout=Advanced;title=Tuning;warning=Seconds between attacks");
    JAGE_CHECK(field("hits")->inspector == "foldout=Advanced" && field("hits")->read_only);
    JAGE_CHECK(field("charged")->inspector == "foldout=Advanced;enable_if=CanCharge();hide_label");
    JAGE_CHECK(field("seed")->inspector == "disable_if=play");
    JAGE_CHECK(t->inspector == "button=ResetHits|Reset hits|foldout:Advanced;button=Throw|");
    JAGE_CHECK(win->inspector == "button=Double|;window=Tools/Spawner");
    const jage::test::TempDir root("inspector-attributes-cs", false);
    ed::Session s;
    s.autosave_enabled = false;
    const std::string id = entity_with(s, root.path(), "IaShowcase", R"({"mode": "Melee", "cooldown": 0.5, "hits": 4})");
    JAGE_CHECK(!id.empty());
    if (id.empty()) return;
    const auto rows = [&] { const ed::CommandResult l = s.run("inspector.layout", obj({{"id", j::Value(id)}, {"type", j::Value("IaShowcase")}})); return l.ok ? *l.value.find("components")->find("IaShowcase") : j::Value(j::Array{}); };
    j::Value now = rows();
    JAGE_CHECK(row_named(now, "range") != nullptr && !row_named(now, "range")->find("visible")->as_bool());
    JAGE_CHECK(row_named(now, "charged") != nullptr && !row_named(now, "charged")->find("enabled")->as_bool());
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("IaShowcase")}, {"field", j::Value("mode")}, {"value", j::Value("Ranged")}})).ok);
    now = rows();
    JAGE_CHECK(row_named(now, "range")->find("visible")->as_bool());
    // the C# button through its thunk: one undo step; the C# condition answers for the new value
    JAGE_CHECK(s.run("inspector.invoke", obj({{"id", j::Value(id)}, {"type", j::Value("IaShowcase")}, {"method", j::Value("ResetHits")}})).ok);
    JAGE_CHECK(component(s, id, "IaShowcase").find("hits")->as_double() == 0 && component(s, id, "IaShowcase").find("cooldown")->as_double() == 2);
    now = rows();
    JAGE_CHECK(row_named(now, "charged")->find("enabled")->as_bool());
    JAGE_CHECK(s.run("edit.undo").ok && component(s, id, "IaShowcase").find("hits")->as_double() == 4);
    const ed::CommandResult threw = s.run("inspector.invoke", obj({{"id", j::Value(id)}, {"type", j::Value("IaShowcase")}, {"method", j::Value("Throw")}}));
    JAGE_CHECK(!threw.ok && threw.error.find("threw") != std::string::npos);
    // the window: listed, a panel with its field and button, its value set and doubled by its button
    const ed::CommandResult windows = s.run("inspector.windows");
    JAGE_CHECK(windows.ok && j::write_line(*windows.value.find("windows")).find(R"({"panel":"window:IaSpawner","title":"Tools/Spawner"})") != std::string::npos);
    JAGE_CHECK(s.run("inspector.window", obj({{"type", j::Value("IaSpawner")}, {"field", j::Value("count")}, {"value", j::Value(std::int64_t{3})}})).ok);
    const ed::CommandResult doubled = s.run("inspector.invoke", obj({{"window", j::Value("IaSpawner")}, {"method", j::Value("Double")}}));
    JAGE_CHECK(doubled.ok && doubled.value.find("value")->find("count")->as_double() == 6);
    std::unique_ptr<ed::Panel> panel = ed::make_panel("window:IaSpawner");
    jage::ui::Document doc;
    panel->build(s, doc.root());
    JAGE_CHECK(doc.root().find("field-IaSpawner-count") != nullptr && doc.root().find("button-IaSpawner-Double") != nullptr && doc.root().find("button-IaSpawner-Double")->enabled());
    JAGE_CHECK(s.run("window.show", obj({{"panel", j::Value("window:IaSpawner")}})).ok);
    // an unload takes the methods away: the buttons stand disabled and a press names why
    JAGE_CHECK(host.unload(host.units()[0].id, error));
    JAGE_CHECK(!sc::has_inspector_method("IaShowcase", "ResetHits") && !sc::has_inspector_method("IaSpawner", "Double"));
    const ed::CommandResult gone = s.run("inspector.invoke", obj({{"id", j::Value(id)}, {"type", j::Value("IaShowcase")}, {"method", j::Value("ResetHits")}}));
    JAGE_CHECK(!gone.ok && gone.error.find("is not loaded") != std::string::npos);
    // a condition whose code is not loaded is no answer: the field stays editable and says why; a load asks again
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("IaShowcase")}, {"field", j::Value("cooldown")}, {"value", j::Value(3.0)}})).ok);
    now = rows();
    std::printf("    unloaded: %s\n", j::write_line(*row_named(now, "charged")).c_str());
    JAGE_CHECK(row_named(now, "charged")->find("enabled")->as_bool() && row_named(now, "charged")->find("visible")->as_bool());
    JAGE_CHECK(row_named(now, "charged")->find("condition") != nullptr && row_named(now, "charged")->find("condition")->as_string().find("not loaded") != std::string::npos);
    JAGE_CHECK(host.load_assembly(dll, error) && host.units().size() == 1);
    now = rows();
    std::printf("    loaded again: %s\n", j::write_line(*row_named(now, "charged")).c_str());
    JAGE_CHECK(row_named(now, "charged")->find("enabled")->as_bool() && row_named(now, "charged")->find("condition") == nullptr);
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("IaShowcase")}, {"field", j::Value("cooldown")}, {"value", j::Value(0.5)}})).ok);
    JAGE_CHECK(!row_named(rows(), "charged")->find("enabled")->as_bool());
}

// A condition that does not come back: the inspector waits for it at most its bound and shows the field editable, a changed type
// registers while the call runs (no read scope held), an unload waits only its bound and names it, and the session ends.
struct AttrSlow { float v = 1, w = 2; };
JAGE_COMPONENT(AttrSlow, 1) { JAGE_FIELD(v); JAGE_FIELD(w).inspector("enable_if=Slow()"); }
struct DrainOld { float a = 0; };
struct DrainNew { float a = 0, b = 0; };
namespace {
std::mutex g_latch_mutex;
std::condition_variable g_latch;
bool g_released = false;
std::atomic<bool> g_slow_entered{false};
std::int32_t slow(void*) {
    g_slow_entered = true;
    std::unique_lock lock(g_latch_mutex);
    (void)g_latch.wait_for(lock, std::chrono::seconds(20), [] { return g_released; });
    return 1;
}
void describe_drain_old(s::Builder<DrainOld>& b) { JAGE_FIELD(a); }
void describe_drain_new(s::Builder<DrainNew>& b) { JAGE_FIELD(a); JAGE_FIELD(b); }
}  // namespace
JAGE_TEST(inspector_attributes, a_condition_that_hangs_holds_up_neither_the_inspector_a_registration_nor_an_unload) {
    constexpr std::uint64_t kOwner = 0x1839;
    sc::register_inspector_method("AttrSlow", "Slow", &slow, kOwner);
    s::set_owner_thread();
    s::register_declared<DrainOld>("AttrDrain", 1, false, &describe_drain_old);
    const jage::test::TempDir root("inspector-attributes-slow", false);
    {
        ed::Session s;
        s.autosave_enabled = false;
        const std::string id = entity_with(s, root.path(), "AttrSlow", "{}");
        JAGE_CHECK(!id.empty());
        if (id.empty()) return;
        const std::int64_t t0 = jage::platform::monotonic_ns();
        const ed::CommandResult l = s.run("inspector.layout", obj({{"id", j::Value(id)}, {"type", j::Value("AttrSlow")}}));
        JAGE_CHECK(jage::test::hang_guard("inspector.layout with the condition running", static_cast<double>(jage::platform::monotonic_ns() - t0) / 1e6, 5000, "ms"));
        JAGE_CHECK(l.ok && g_slow_entered.load());
        if (!l.ok) return;
        const j::Value& rows = *l.value.find("components")->find("AttrSlow");
        JAGE_CHECK(row_named(rows, "w")->find("pending")->as_bool() && row_named(rows, "w")->find("enabled")->as_bool());
        // the worker holds no read scope while the game's code runs: a changed type drains and applies
        s::register_declared<DrainNew>("AttrDrain", 1, false, &describe_drain_new);
        JAGE_CHECK(s::find_type("AttrDrain") != nullptr && s::find_type("AttrDrain")->fields.size() == 2);
        // the unload waits its bound for the call, then says so and lets the code stay resident
        const std::uint64_t errors = jage::core::diagnostic_counts().error;
        const std::int64_t t1 = jage::platform::monotonic_ns();
        JAGE_CHECK(!sc::release_inspector_methods(kOwner));
        JAGE_CHECK(jage::test::hang_guard("the release of a method in flight", static_cast<double>(jage::platform::monotonic_ns() - t1) / 1e6, 5000, "ms"));
        JAGE_CHECK(jage::core::diagnostic_counts().error == errors + 1);
        JAGE_CHECK(!sc::has_inspector_method("AttrSlow", "Slow"));
    }
    // the session ended while the call still ran: nothing joined it
    {
        const std::lock_guard lock(g_latch_mutex);
        g_released = true;
    }
    g_latch.notify_all();
}

// A condition's thread held up (asleep, as on a machine without a free core) and a condition that computes: only the second is too slow.
struct AttrHeld { float v = 1, w = 2; };
JAGE_COMPONENT(AttrHeld, 1) { JAGE_FIELD(v); JAGE_FIELD(w).inspector("enable_if=Held()"); }
struct AttrBusy { float v = 1, w = 2; };
JAGE_COMPONENT(AttrBusy, 1) { JAGE_FIELD(v); JAGE_FIELD(w).inspector("enable_if=Busy()"); }
namespace {
std::atomic<int> g_held_calls{0}, g_busy_calls{0};
std::atomic<bool> g_hold{false};
std::int32_t held(void*) {
    ++g_held_calls;
    jage::platform::sleep_ns(120'000'000);
    while (g_hold) jage::platform::sleep_ns(1'000'000);
    return 0;
}
std::int32_t busy(void*) {
    ++g_busy_calls;
    const std::int64_t until = jage::platform::thread_cpu_ns() + 80'000'000;
    while (jage::platform::thread_cpu_ns() < until) {}
    return 0;
}
// the row of `w` once `done` takes it, as inspector.layout answers it
template <typename Done>
j::Value condition_row(ed::Session& s, const std::string& id, const std::string& type, Done&& done) {
    const jage::test::HangDeadline deadline(30.0);
    for (;;) {
        const ed::CommandResult l = s.run("inspector.layout", obj({{"id", j::Value(id)}, {"type", j::Value(type)}}));
        const j::Value row = l.ok ? *row_named(*l.value.find("components")->find(type), "w") : parse(R"({"pending": true, "enabled": true})");
        if (!l.ok || done(row) || !deadline.open()) { std::printf("    %s\n", j::write_line(row).c_str()); return row; }
        jage::platform::sleep_ns(2'000'000);
    }
}
std::string reason_of(const j::Value& row) { return row.find("condition") != nullptr ? row.find("condition")->as_string() : std::string(); }
bool answered(const j::Value& row) { return !row.find("pending")->as_bool() && reason_of(row).empty(); }
void collect_condition_warnings(const jage::core::Diagnostic& d, void* user) {
    if (d.severity == jage::core::Severity::Warning && d.subsystem == "inspector") static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
}
}  // namespace
// Bug: a call was timed by the clock on the wall: held up for over 50 ms it was never asked again and its field stood enabled
JAGE_TEST(inspector_attributes, a_short_condition_whose_thread_is_held_up_still_gets_its_answer_applied) {
    sc::register_inspector_method("AttrHeld", "Held", &held, 0);
    const jage::test::TempDir root("inspector-attributes-held", false);
    ed::Session s;
    s.autosave_enabled = false;
    const std::string id = entity_with(s, root.path(), "AttrHeld", "{}");
    JAGE_CHECK(!id.empty());
    if (id.empty()) return;
    const auto settled = [](const j::Value& row) { return !row.find("pending")->as_bool(); };
    JAGE_CHECK(answered(condition_row(s, id, "AttrHeld", settled)) && !condition_row(s, id, "AttrHeld", settled).find("enabled")->as_bool() && g_held_calls == 1);
    // away for over a second: the field says so, and the answer applies when the call comes back
    g_hold = true;
    JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("AttrHeld")}, {"field", j::Value("v")}, {"value", j::Value(3.0)}})).ok);
    JAGE_CHECK(reason_of(condition_row(s, id, "AttrHeld", [](const j::Value& row) { return !reason_of(row).empty(); })).find("has not come back") != std::string::npos);
    g_hold = false;
    JAGE_CHECK(!condition_row(s, id, "AttrHeld", &answered).find("enabled")->as_bool() && g_held_calls == 2);
}
JAGE_TEST(inspector_attributes, a_condition_that_computes_too_long_is_reported_once_and_asked_no_more) {
    sc::register_inspector_method("AttrBusy", "Busy", &busy, 0);
    const jage::test::TempDir root("inspector-attributes-busy", false);
    ed::Session s;
    s.autosave_enabled = false;
    const std::string id = entity_with(s, root.path(), "AttrBusy", "{}");
    JAGE_CHECK(!id.empty());
    if (id.empty()) return;
    std::vector<std::string> warnings;
    void* old_user = nullptr;
    const jage::core::DiagnosticSink old = jage::core::diagnostic_sink(&old_user);
    jage::core::replace_diagnostic_sink(&collect_condition_warnings, &warnings);
    const auto refused = [](const j::Value& row) { return !reason_of(row).empty(); };
    for (const double v : {2.0, 3.0, 4.0}) {
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("AttrBusy")}, {"field", j::Value("v")}, {"value", j::Value(v)}})).ok);
        const j::Value row = condition_row(s, id, "AttrBusy", refused);
        JAGE_CHECK(reason_of(row).find("runs too long") != std::string::npos && row.find("enabled")->as_bool() && !row.find("pending")->as_bool());
    }
    jage::core::replace_diagnostic_sink(old, old_user);
    for (const std::string& w : warnings) std::printf("    %s\n", w.c_str());
    JAGE_CHECK(g_busy_calls == 1 && warnings.size() == 1);
}

struct AttrWaits { float v = 1, w = 2; };
JAGE_COMPONENT(AttrWaits, 1) { JAGE_FIELD(v); JAGE_FIELD(w).inspector("enable_if=Waits()"); }
namespace {
std::atomic<int> g_waits_calls{0};
std::atomic<float> g_waits_value{0};
std::atomic<bool> g_waits{true};
std::int32_t waits(void* value) {
    ++g_waits_calls;
    while (g_waits) jage::platform::sleep_ns(1'000'000);
    g_waits_value = static_cast<const AttrWaits*>(value)->v;
    return 0;
}
}  // namespace
// Bug: while a condition waited, every value of a drag queued a call of its own, and other conditions stood behind them all
JAGE_TEST(inspector_attributes, a_value_a_drag_left_behind_is_not_asked_for_while_a_condition_waits) {
    sc::register_inspector_method("AttrWaits", "Waits", &waits, 0);
    const jage::test::TempDir root("inspector-attributes-waits", false);
    ed::Session s;
    s.autosave_enabled = false;
    const std::string id = entity_with(s, root.path(), "AttrWaits", "{}");
    JAGE_CHECK(!id.empty());
    if (id.empty()) return;
    (void)s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(id)})}, {"primary", j::Value(id)}}));
    s.frame_loop = true;
    std::unique_ptr<ed::Panel> panel = ed::make_panel("inspector");
    const auto build = [&] { jage::ui::Document doc; panel->build(s, doc.root()); };
    const jage::test::HangDeadline deadline(30.0);
    for (build(); g_waits_calls == 0 && deadline.open();) jage::platform::sleep_ns(1'000'000);
    constexpr float kNewest = 12;
    for (float v = 2; v <= kNewest; ++v) {
        JAGE_CHECK(s.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("AttrWaits")}, {"field", j::Value("v")}, {"value", j::Value(static_cast<double>(v))}})).ok);
        build();
    }
    g_waits = false;
    while (g_waits_value != kNewest && deadline.open()) { build(); jage::platform::sleep_ns(1'000'000); }
    std::printf("    %d calls for 12 values\n", g_waits_calls.load());
    // the first and the newest; one more where a slow machine took a second and the first was left to itself
    JAGE_CHECK(g_waits_value == kNewest && g_waits_calls <= 3);
}

// A struct-valued field that is read-only locks every field inside it, through the attribute layout and the plain one.
struct AttrLocked { AttrLoot inner; AttrLoot open; };
JAGE_COMPONENT(AttrLocked, 1) { JAGE_FIELD(inner).inspector("read_only"); JAGE_FIELD(open).inspector("label=Open"); }
JAGE_TEST(inspector_attributes, a_read_only_struct_field_locks_the_fields_inside_it) {
    const s::Type* t = s::find_type("AttrLocked");
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    jage::ui::Document doc;
    ed::build_component_widgets(doc.root(), *t, "AttrLocked", parse(R"({"inner": {"count": 2, "weight": 1}, "open": {"count": 3, "weight": 1}})"), nullptr, [](const ed::FieldRef&, const j::Value&, bool) {});
    jage::ui::Element* locked = field_input(doc.root().find("field-AttrLocked-inner.count"));
    jage::ui::Element* open = field_input(doc.root().find("field-AttrLocked-open.count"));
    JAGE_CHECK(locked != nullptr && !locked->enabled());
    JAGE_CHECK(open != nullptr && open->enabled());
}

// Selecting an entity with a large table and scrolling it: frame times of the headless editor (Metal), rows in view only.
JAGE_TEST(inspector_attributes, a_large_table_selects_and_scrolls_with_its_visible_rows_only) {
    sc::register_inspector_method("AttrShowcase", "CanCharge", &can_charge, 0);
    sc::register_inspector_method("AttrShowcase", "ResetHits", &reset_hits, 0);
    const jage::test::TempDir root("inspector-attributes-large", false);
    std::string error;
    (void)jage::scene::Project::create(root.path(), "attrs", error);
    ed::Session s;
    s.autosave_enabled = false;
    ed::EditorApp app(s, true);
    const bool started = app.init(error);
    if (!started) std::printf("    no editor app: %s\n", error.c_str());
    JAGE_CHECK(started);
    if (!started) return;
    app.set_size(1280, 1000);
    JAGE_CHECK(app.open_project(root.path(), error) && s.active() != nullptr);
    for (const std::size_t n : {std::size_t{1000}, std::size_t{50000}}) {
        const ed::CommandResult made = s.run("entity.create", obj({{"name", j::Value("Table " + std::to_string(n))}}));
        const std::string id = made.value.find("created") != nullptr ? made.value.find("created")->as_string() : s.primary().str();
        j::Array many;
        many.reserve(n);
        for (std::size_t i = 0; i < n; ++i) many.emplace_back(obj({{"count", j::Value(static_cast<std::int64_t>(i))}, {"weight", j::Value(0.5)}}));
        JAGE_CHECK(s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value("AttrShowcase")}, {"value", obj({{"loot", j::Value(std::move(many))}})}})).ok);
        JAGE_CHECK(s.run("selection.clear").ok && app.frame(0.016f) && app.frame(0.016f));
        const std::int64_t t0 = jage::platform::monotonic_ns();
        JAGE_CHECK(s.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(id)})}, {"primary", j::Value(id)}})).ok && app.frame(0.016f));
        const double select_ms = static_cast<double>(jage::platform::monotonic_ns() - t0) / 1e6;
        jage::ui::Element* rows = app.main_window().doc->root().find("table-rows-AttrShowcase-loot");
        JAGE_CHECK(rows != nullptr && rows->item_count() == n && rows->child_count() < 100);
        if (rows == nullptr) return;
        double total = 0, worst = 0;
        constexpr int kSteps = 30;
        for (int k = 1; k <= kSteps; ++k) {
            rows->scroll_to_index(n * static_cast<std::size_t>(k) / kSteps - 1);
            const std::int64_t f0 = jage::platform::monotonic_ns();
            JAGE_CHECK(app.frame(0.016f));
            const double ms = static_cast<double>(jage::platform::monotonic_ns() - f0) / 1e6;
            total += ms;
            worst = std::max(worst, ms);
            rows = app.main_window().doc->root().find("table-rows-AttrShowcase-loot");
            if (rows == nullptr) break;
        }
        JAGE_CHECK(rows != nullptr && rows->child_count() < 100 && app.main_window().doc->root().find("table-row-AttrShowcase-loot." + std::to_string(n - 1)) != nullptr);
        std::printf("    %zu rows: the selecting frame %.1f ms, scroll frames %.2f ms mean, %.2f ms worst (%d jumps), %zu rows built\n", n, select_ms, total / kSteps, worst, kSteps, rows != nullptr ? rows->child_count() : 0);
    }
}

struct ValidatedLimit { std::int32_t limit = 1; };
JAGE_COMPONENT(ValidatedLimit, 1) { JAGE_FIELD(limit); }

namespace {
void check_limit(const void* data, const ed::ValidationWriter& writer, void* context) {
    ++*static_cast<int*>(context);
    if (static_cast<const ValidatedLimit*>(data)->limit <= 0) writer.report("limit", "Set a positive limit.", "at least one");
}
}  // namespace

JAGE_TEST(inspector_attributes, a_validator_names_its_field_and_source_and_runs_only_after_a_change) {
    const jage::test::TempDir root("validate-limit", false);
    ed::Session session;
    session.autosave_enabled = false;
    const auto id = entity_with(session, root.path(), "ValidatedLimit", R"({"limit":0})");
    JAGE_CHECK(!id.empty());
    if (id.empty()) return;
    int calls = 0;
    const ed::Validator table[] = {{"Limits.Positive", "ValidatedLimit", &check_limit, &calls}};
    JAGE_CHECK(ed::set_validators(session, table));
    JAGE_CHECK(!ed::set_validators(session, table, ed::kValidationLayout ^ 1));
    const ed::Validator duplicate[] = {table[0], table[0]};
    JAGE_CHECK(!ed::set_validators(session, duplicate));
    const auto result = session.run("scene.validate");
    const auto* details = result.value.find("details");
    JAGE_CHECK(result.ok && details && calls == 1);
    if (!details) return;
    JAGE_CHECK(details->as_array().size() == result.value.find("issues")->as_array().size());
    bool found = false;
    for (const auto& issue : details->as_array()) if (issue.find("source")->as_string() == "Limits.Positive") {
        found = true;
        JAGE_CHECK(issue.find("field")->as_string() == "limit" && issue.find("component")->as_string() == "ValidatedLimit");
        JAGE_CHECK(issue.find("entity")->as_string() == "Showcase" && !issue.find("stable")->as_string().empty());
        JAGE_CHECK(issue.find("expected")->as_string() == "at least one");
    }
    JAGE_CHECK(found);
    JAGE_CHECK(session.run("selection.set", obj({{"ids", j::Value(j::Array{j::Value(id)})}})).ok);
    const auto invalid = [&] {
        const auto layout = session.run("inspector.layout", obj({{"id", j::Value(id)}}));
        JAGE_CHECK(layout.ok);
        if (!layout.ok) return false;
        const auto* row = row_named(*layout.value.find("components")->find("ValidatedLimit"), "limit");
        JAGE_CHECK(row && row->find("invalid"));
        return row && row->find("invalid") && row->find("invalid")->as_bool();
    };
    JAGE_CHECK(invalid());
    auto panel = ed::make_panel("inspector");
    jage::ui::Document doc;
    panel->build(session, doc.root());
    const auto* field = doc.root().find("field-ValidatedLimit-limit");
    JAGE_CHECK(field && field->has_class("jage-field--invalid"));
    JAGE_CHECK(session.run("scene.validate").ok && calls == 1);
    JAGE_CHECK(session.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("ValidatedLimit")}, {"field", j::Value("limit")}, {"value", j::Value(3.0)}})).ok);
    JAGE_CHECK(!invalid() && calls == 2);
    JAGE_CHECK(session.run("edit.undo").ok && invalid() && calls == 3);
    JAGE_CHECK(ed::set_validators(session, {}) && !invalid() && calls == 3);
    JAGE_CHECK(ed::set_validators(session, table) && invalid() && calls == 4);
    JAGE_CHECK(ed::set_validators(session, {}));
}

JAGE_TEST(inspector_attributes, ten_thousand_components_validate_on_load_and_reuse_the_results) {
    const jage::test::TempDir root("validate-many", false);
    ed::Session session;
    session.autosave_enabled = false;
    const auto id = entity_with(session, root.path(), "ValidatedLimit", R"({"limit":1})");
    JAGE_CHECK(!id.empty());
    if (id.empty()) return;
    auto& doc = *session.active()->doc;
    for (int i = 1; i < 10000; ++i)
        doc.create("Item", {}).components["ValidatedLimit"] = obj({{"limit", j::Value(static_cast<double>(i))}});
    ++session.active()->revision;
    std::string error;
    JAGE_CHECK(ed::edit_mirror(session).sync(error));
    int calls = 0;
    const ed::Validator table[] = {{"Limits.Positive", "ValidatedLimit", &check_limit, &calls}};
    const auto measure = [&] {
        std::array<double, 11> times{};
        for (auto& time : times) {
            JAGE_CHECK(ed::set_validators(session, table));
            calls = 0;
            const auto begin = jage::platform::monotonic_ns();
            const auto results = ed::validator_issues(session);
            time = static_cast<double>(jage::platform::monotonic_ns() - begin) / 1e6;
            JAGE_CHECK(results.empty() && calls == 10000);
            calls = 0;
            JAGE_CHECK(ed::validator_issues(session).empty() && calls == 0);
        }
        std::sort(times.begin(), times.end());
        return times[times.size()/2];
    };
    jage::test::timing_bound("10000 validators", jage::test::Bound::AtMost, 5, "ms", measure);
    JAGE_CHECK(session.run("property.set", obj({{"id", j::Value(id)}, {"type", j::Value("ValidatedLimit")}, {"field", j::Value("limit")}, {"value", j::Value(0.0)}})).ok);
    JAGE_CHECK(ed::validator_issues(session).size() == 1 && calls == 1);
    JAGE_CHECK(ed::validator_issues(session).size() == 1 && calls == 1);
    JAGE_CHECK(ed::set_validators(session, {}));
}

JAGE_TEST(inspector_attributes, inherited_limits_mark_the_instance_but_child_errors_only_name_the_child) {
    const jage::test::TempDir root("validate-prefab", false);
    ed::Session session;
    session.autosave_enabled = false;
    const auto id = entity_with(session, root.path(), "ValidatedLimit", R"({"limit":0})");
    const auto owner = jage::scene::LocalId::parse(id);
    JAGE_CHECK(owner.valid());
    if (!owner.valid()) return;
    JAGE_CHECK(session.run("entity.create", obj({{"name", "LowChild"}, {"parent", id}})).ok);
    JAGE_CHECK(session.run("component.add", obj({{"id", session.primary().str()}, {"type", "ValidatedLimit"}, {"value", parse(R"({"limit":0})")}})).ok);
    session.select({owner}, owner);
    JAGE_CHECK(session.run("prefab.create", obj({{"name", "Limits"}})).ok);
    const auto instance = session.primary();
    JAGE_CHECK(instance.valid() && !session.active()->doc->find(instance)->components.contains("ValidatedLimit"));
    int calls = 0;
    const ed::Validator table[] = {{"Positive", "ValidatedLimit", &check_limit, &calls}};
    JAGE_CHECK(ed::set_validators(session, table));
    const auto marked = [&] { return !ed::invalid_field(session, {&instance,1}, "ValidatedLimit", "limit").empty(); };
    JAGE_CHECK(marked());
    const auto layout = session.run("inspector.layout", obj({{"id", instance.str()}, {"type", "ValidatedLimit"}}));
    JAGE_CHECK(layout.ok);
    if (layout.ok) {
        const auto* row = row_named(*layout.value.find("components")->find("ValidatedLimit"), "limit");
        JAGE_CHECK(row && row->find("invalid") && row->find("invalid")->as_bool());
    }
    JAGE_CHECK(session.run("property.set", obj({{"id", instance.str()}, {"type", "ValidatedLimit"}, {"field", "limit"}, {"value", 3}})).ok);
    const auto issues = ed::validator_issues(session);
    JAGE_CHECK(issues.size() == 1 && issues.front().issue.message.find("LowChild") != std::string::npos);
    JAGE_CHECK(!marked());
}

struct ValidatedList { s::Buffer<float> points; };
JAGE_COMPONENT(ValidatedList, 1) { JAGE_FIELD(points); }

JAGE_TEST(inspector_attributes, bracket_indices_mark_the_list_and_only_the_bad_element) {
    const jage::test::TempDir root("validate-array", false);
    ed::Session session;
    session.autosave_enabled = false;
    const auto id = entity_with(session, root.path(), "ValidatedList", R"({"points":[1,2,-1]})");
    const auto owner = jage::scene::LocalId::parse(id);
    JAGE_CHECK(owner.valid());
    if (!owner.valid()) return;
    session.select({owner}, owner);
    const ed::Validator table[] = {{"Positive", "ValidatedList", [](const void*, const ed::ValidationWriter& writer, void*) {
        writer.report("points[2]", "Choose a positive point.");
    }}};
    JAGE_CHECK(ed::set_validators(session, table));
    auto panel = ed::make_panel("inspector");
    jage::ui::Document doc;
    panel->build(session, doc.root());
    const auto marked = [&](const char* path) {
        const auto* row = doc.root().find(std::string("field-ValidatedList-") + path);
        JAGE_CHECK(row != nullptr);
        return row && row->has_class("jage-field--invalid");
    };
    JAGE_CHECK(marked("points"));
    JAGE_CHECK(!marked("points.1"));
    JAGE_CHECK(marked("points.2"));
}
