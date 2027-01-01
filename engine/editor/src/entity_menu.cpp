// The right button's menu on an entity and on the empty ground (manual 14, "The entity menu").
#include "jage/editor/entity_menu.hpp"
#include "jage/editor/preferences.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <string_view>

#include "jage/assets/assets.hpp"
#include "jage/editor/asset_drop.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/edit_marks.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/viewport.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

// the components that name the materials an entity draws with: a mesh, a greybox, a carved body
constexpr std::array<std::string_view, 3> kDraws{"MeshRenderer", "CsgCombine", "CsgBody"};

struct Rows {
    Session& s;
    const EntityMenu& menu;
    std::string document = s.active() != nullptr ? s.active()->name : std::string();

    // The ids of the rows belong to one scene: one that is no longer the active one gets no edit.
    static bool still(Session& session, const std::string& opened_in) {
        if (session.active() != nullptr && session.active()->name == opened_in) return true;
        session.log(core::Severity::Warning, "editor", "the menu was opened in " + opened_in + ", which is no longer the active scene: open it again");
        return false;
    }
    // The same for rows made elsewhere.
    void guard(std::vector<ui::MenuItem>& items) const {
        for (ui::MenuItem& m : items) {
            guard(m.items);
            if (m.run) m.run = [&to = s, at = document, run = std::move(m.run)] { if (still(to, at)) run(); };
        }
    }
    // A row of one command: its shortcut, and grey with the reason when it cannot run now.
    ui::MenuItem row(std::string name, std::string text, std::string_view command, Value params = Value(Object{}), std::string refusal = {}) const {
        ui::MenuItem m;
        m.name = std::move(name);
        m.text = std::move(text);
        const EditorCommand* c = find_editor_command(command);
        if (c == nullptr) { m.enabled = false; return m; }
        m.shortcut = shortcut_label(command_shortcut(s, c->name));
        m.tooltip = refusal.empty() ? command_refusal(s, *c) : std::move(refusal);
        m.enabled = m.tooltip.empty();
        m.run = [&to = s, at = document, name = std::string(command), params = std::move(params)] { if (still(to, at)) (void)to.run(name, person_params(name, params)); };
        return m;
    }
    // One that asks for a parameter ends in dots.
    ui::MenuItem asking(std::string name, std::string text, std::string_view command, Value params = Value(Object{})) const {
        ui::MenuItem m = row(std::move(name), std::move(text) + "...", command, params);
        m.run = [&to = s, at = document, choose = menu.choose, name = std::string(command), params = std::move(params)] { if (choose && still(to, at)) choose(name, params); };
        return m;
    }
    static ui::MenuItem submenu(std::string name, std::string text, std::vector<ui::MenuItem> items) {
        ui::MenuItem m;
        m.name = std::move(name);
        m.text = std::move(text);
        m.items = std::move(items);
        return m;
    }
    // to the millimetre, as a dropped asset stands
    void place(Value& params) const {
        if (!menu.at) return;
        Array p;
        for (const float v : *menu.at) p.emplace_back(std::round(static_cast<double>(v) * 1000) / 1000 + 0.0);
        params.set("position", Value(std::move(p)));
    }
    void make(const Value& params, bool child) const {
        when_answered(s, s.run("object.create", params), [created = menu.created, child](Session&, const CommandResult& r) {
            if (r.ok && created) created(scene::LocalId::parse(r.value.find("created")->as_string()), child);
        });
    }

    // The game from the point under the pointer (Scene view).
    void play_here(std::vector<ui::MenuItem>& out) const {
        if (!menu.at) return;
        Value where{Object{}};
        place(where);
        out.push_back(ui::MenuItem::line());
        out.push_back(row("play-here", "Play From Here", "play.from_view", where));
        out.back().shortcut.clear();  // its key starts at the view's camera
    }

    // What can be made: the rows of Entity > Create, a prefab, the copied entities.
    std::vector<ui::MenuItem> create() const {
        std::vector<ui::MenuItem> out = menu_items(s, DockLayout{}, "Entity/Create", [rows = *this, kept = menu](std::string_view, const Value& params) {
            if (!still(rows.s, rows.document)) return;
            Value placed = params;
            const Rows here{rows.s, kept};
            here.place(placed);
            const Value* kind = params.find("kind");
            if (kind != nullptr && kind->as_string() == "empty") here.make(placed, false);
            else (void)here.s.run("object.create", placed);
        });
        if (!out.empty()) out.front().text = "Create Empty";
        Value where{Object{}};
        place(where);
        out.push_back(ui::MenuItem::line());
        out.push_back(asking("prefab.instantiate", "Place Prefab", "prefab.instantiate", where));
        out.push_back(row("paste", menu.at ? "Paste Here" : "Paste", "entity.paste", where));
        play_here(out);
        return out;
    }

    ui::MenuItem material(const scene::Entity& e) const {
        const std::vector<std::string> paths = editable_materials(s, e);
        const auto open = [](const std::string& path) { return Value(Object{{"path", Value(path)}}); };
        if (paths.empty()) return row("material", "Edit Material", "material.inspect", Value(Object{}), std::any_of(kDraws.begin(), kDraws.end(), [&](std::string_view c) { return e.components.contains(std::string(c)); }) ? "its material belongs to the model or a package: assign one of the project" : "the object draws no mesh of its own");
        if (paths.size() == 1) return row("material", "Edit Material", "material.inspect", open(paths.front()));
        std::vector<ui::MenuItem> each;
        for (const std::string& p : paths) {
            const std::string file = p.substr(p.find_last_of('/') + 1);
            each.push_back(row("material-" + p, file.substr(0, file.find('.')), "material.inspect", open(p)));
        }
        return submenu("material", "Edit Material", std::move(each));
    }

    std::vector<ui::MenuItem> entity(const scene::Document& doc, const scene::Entity& e) const {
        const std::string id = e.id.str();
        std::vector<ui::MenuItem> out;
        ui::MenuItem child = row("create", "Create Child", "object.create");
        child.shortcut.clear();  // its key makes one at the root
        child.run = [rows = *this, kept = menu, id] { if (still(rows.s, rows.document)) Rows{rows.s, kept}.make(Value(Object{{"kind", Value("empty")}, {"parent", Value(id)}, {"position", Value(Array{Value(0.0), Value(0.0), Value(0.0)})}}), true); };
        out.push_back(std::move(child));
        if (menu.at) out.push_back(submenu("create-here", "Create Here", create()));
        out.push_back(ui::MenuItem::line());
        if (menu.rename) { out.push_back(row("rename", "Rename", "entity.rename")); out.back().run = [&to = s, at = document, rename = menu.rename] { if (still(to, at)) rename(); }; }
        else out.push_back(asking("rename", "Rename", "entity.rename"));
        out.push_back(row("duplicate", "Duplicate", "entity.duplicate"));
        out.push_back(row("cut", "Cut", "entity.cut"));
        out.push_back(row("copy", "Copy", "entity.copy"));
        out.push_back(row("paste", "Paste", "entity.paste"));
        out.push_back(row("delete", "Delete", "entity.delete"));
        out.push_back(row("group", "Group", "entity.group"));
        out.push_back(ui::MenuItem::line());
        const scene::LocalId first = s.selection().empty() ? e.id : s.selection().front();  // the one the marks' commands follow
        out.push_back(row("why", "Why?", "object.why", Value(Object{{"id", Value(e.id.str())}})));
        out.push_back(row("focus", "Focus", "view.focus"));
        out.push_back(row("hide", mark_of(s.edit_marks.hidden, doc, first) == Mark::Own ? "Show" : "Hide", "view.hide"));
        out.push_back(row("isolate", "Show Only This", "view.isolate"));
        out.push_back(row("lock", mark_of(s.edit_marks.locked, doc, first) == Mark::Own ? "Unlock Picking" : "Lock Picking", "view.lock"));
        out.push_back(ui::MenuItem::line());
        out.push_back(row("drop", "Drop to Ground", "transform.drop"));
        out.push_back(row("align", "Align to View", "transform.align_to_view"));
        out.push_back(submenu("prefab", "Prefab", prefab_hierarchy_menu_items(s, e.id, menu.choose)));
        guard(out.back().items);
        out.push_back(material(e));
        out.push_back(ui::MenuItem::line());
        if (menu.at) out.push_back(row("reveal", "Show in Hierarchy", "hierarchy.reveal", Value(Object{{"id", Value(id)}})));
        out.push_back(row("properties", "Properties", "window.show", Value(Object{{"panel", Value("inspector")}})));
        if (const PanelInfo* p = panel_info("inspector")) out.back().shortcut = shortcut_label(p->shortcut);
        play_here(out);
        return out;
    }
};
}  // namespace

std::vector<std::string> editable_materials(Session& s, const scene::Entity& e) {
    std::vector<std::string> out;
    if (s.assets() == nullptr) return out;
    const auto add = [&](const Value* v) {
        if (v == nullptr || v->type() != Type::String || v->as_string().empty()) return;
        const assets::AssetId id = assets::AssetId::parse(v->as_string());
        const auto rec = id.valid() ? s.assets()->find(id) : s.assets()->find_path(v->as_string());
        if (rec == nullptr || !rec->path.ends_with(".material.json") || s.assets()->package_asset(rec->path)) return;
        if (std::find(out.begin(), out.end(), rec->path) == out.end()) out.push_back(rec->path);
    };
    const std::map<std::string, Value> components = e.prefab != nullptr ? prefab_effective_root_components(s, e) : e.components;
    for (const std::string_view type : kDraws) {
        const auto c = components.find(std::string(type));
        if (c == components.end()) continue;
        for (const std::string_view field : {"material", "interior_material"}) add(c->second.find(field));
        if (const Value* all = c->second.find("materials"); all != nullptr && all->type() == Type::Array) for (const Value& v : all->as_array()) add(&v);
    }
    return out;
}

std::vector<ui::MenuItem> entity_menu_items(Session& s, const EntityMenu& menu) {
    const OpenDocument* d = s.active();
    const scene::Entity* e = d != nullptr && menu.id.valid() ? d->doc->find(menu.id) : nullptr;
    const Rows rows{s, menu};
    return e != nullptr ? rows.entity(*d->doc, *e) : rows.create();
}

std::vector<ui::MenuItem> scene_menu_items(Session& s, const ui::Rect& canvas, float x, float y, const CommandChoice& choose, bool* reading) {
    const float k = scene_view(s).scale();
    const auto pixel = [k](float at) { return Value(static_cast<double>(std::floor(std::max(0.0f, at) * k))); };
    const auto pick = [&s](const std::string& document, const std::string& id) {
        if (s.active() == nullptr || s.active()->name != document) {
            const Session::AtOnce now(s);  // the selection is made in that scene
            (void)s.run("scene.activate", Value(Object{{"name", Value(document)}}));
        }
        (void)s.run("selection.set", Value(Object{{"ids", Value(Array{Value(id)})}, {"primary", Value(id)}}));
    };
    EntityMenu menu;
    menu.choose = choose;
    Array under;
    if (s.active() != nullptr)
        if (const CommandResult seen = s.run("viewport.pick", Value(Object{{"x", pixel(x - canvas.x)}, {"y", pixel(y - canvas.y)}, {"mode", Value("none")}, {"through", Value(true)}})); seen.ok) {
            const Value* there = seen.value.find("under");
            if (there == nullptr) { if (reading != nullptr) *reading = true; return {}; }
            under = there->as_array();
        }
    if (!under.empty()) {
        const std::string document = under.front().find("document")->as_string();
        const scene::LocalId id = scene::LocalId::parse(under.front().find("id")->as_string());
        const bool selected = s.active()->name == document && std::find(s.selection().begin(), s.selection().end(), id) != s.selection().end();
        if (selected) { const std::vector<scene::LocalId> kept = s.selection(); if (s.primary() != id) s.select(kept, id); }
        else pick(document, id.str());
        if (s.primary() == id) menu.id = id;
    }
    menu.at = scene_point(s, canvas, x, y);
    std::vector<ui::MenuItem> items = entity_menu_items(s, menu);
    if (under.size() < 2) return items;
    std::vector<ui::MenuItem> each;
    for (const Value& u : under) {
        const std::string id = u.find("id")->as_string(), document = u.find("document")->as_string();
        ui::MenuItem m;
        m.name = "select-" + id;
        m.text = u.find("name")->as_string();
        m.checked = s.active()->name == document && std::find(s.selection().begin(), s.selection().end(), scene::LocalId::parse(id)) != s.selection().end();
        m.run = [pick, id, document] { pick(document, id); };
        each.push_back(std::move(m));
    }
    items.insert(items.begin(), {Rows::submenu("select", "Select", std::move(each)), ui::MenuItem::line()});
    return items;
}

}  // namespace jage::editor
