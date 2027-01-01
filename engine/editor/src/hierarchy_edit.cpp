// Editing entities in the Hierarchy, and the commands behind it (manual 14, "Editing in the Hierarchy").
#include "jage/editor/hierarchy_edit.hpp"

#include <algorithm>
#include <utility>

#include "brush_box.hpp"
#include "jage/editor/asset_drop.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/entity_menu.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/texture_sets.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/scene/transform.hpp"
#include "jage/ui/document.hpp"

namespace jage::editor {

core::json::Value transform_json(const scene::Mat4& w);  // editor_commands.cpp

namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

void walk(const scene::Document& doc, scene::LocalId id, const std::function<bool(scene::LocalId)>& visit) {
    if (!visit(id)) return;
    if (const scene::Entity* e = doc.find(id)) for (const scene::LocalId c : e->children) walk(doc, c, visit);
}
std::vector<scene::LocalId> siblings(const scene::Document& doc, scene::LocalId parent) {
    const scene::Entity* p = parent.valid() ? doc.find(parent) : nullptr;
    return p != nullptr ? p->children : doc.roots();
}
Value ids_value(const std::vector<scene::LocalId>& ids) { Array a; for (const scene::LocalId id : ids) a.emplace_back(id.str()); return Value(std::move(a)); }

// `ids`, else `id`, else the selection; each in the active scene, none below another.
bool read_ids(Session& s, const CommandArgs& a, std::vector<scene::LocalId>& out, std::string& error) {
    const scene::Document& doc = *s.active()->doc;
    std::vector<scene::LocalId> given;
    if (const Value* list = a.get("ids"); list != nullptr && list->type() == Type::Array) { for (const Value& v : list->as_array()) if (v.type() == Type::String) given.push_back(scene::LocalId::parse(v.as_string())); }
    else given = s.selection();
    for (const scene::LocalId id : given) if (doc.find(id) == nullptr) { error = "no entity " + id.str() + " in the scene"; return false; }
    out = topmost(doc, given);
    if (out.empty()) error = "no entities: pass ids or select some";
    return !out.empty();
}

constexpr CommandParam kMove[] = {
    {"ids", "array", "local ids (default: the selection)", false},
    {"parent", "string", "the new parent's local id ('' for roots)", false},
    {"before", "string", "the sibling they go in front of (default: after all siblings)", false}};
CommandResult entity_move(Session& s, const CommandArgs& a) {
    std::vector<scene::LocalId> ids;
    std::string error;
    if (!read_ids(s, a, ids, error)) return CommandResult::fail(error);
    const scene::Document& doc = *s.active()->doc;
    const scene::LocalId parent = a.str("parent").empty() ? scene::LocalId{} : scene::LocalId::parse(a.str("parent"));
    if (parent.valid() && doc.find(parent) == nullptr) return CommandResult::fail("no parent " + a.str("parent") + " in the scene");
    for (const scene::LocalId id : ids) if (id == parent || (parent.valid() && doc.is_ancestor(id, parent))) return CommandResult::fail("an entity does not go below itself");
    const std::vector<scene::LocalId> there = siblings(doc, parent);
    const auto moved = [&](scene::LocalId id) { return std::find(ids.begin(), ids.end(), id) != ids.end(); };
    const scene::LocalId before = a.str("before").empty() ? scene::LocalId{} : scene::LocalId::parse(a.str("before"));
    auto stop = before.valid() ? std::find(there.begin(), there.end(), before) : there.end();
    if (before.valid() && stop == there.end()) return CommandResult::fail("before names no child of the new parent");
    std::uint32_t base = 0, in_front = 0;  // the siblings that stay in front, and the ones that go away from there
    for (auto it = there.begin(); it != stop; ++it) ++(moved(*it) ? in_front : base);
    const scene::Mat4 to_parent = parent.valid() ? prefab_world_matrix(s, doc, parent).inverse() : scene::Mat4{};
    std::vector<scene::Command> batch;
    std::map<std::string, Value> room;
    for (const scene::LocalId id : ids) {
        const scene::Entity* e = doc.find(id);
        if (std::find(there.begin(), stop, id) != stop) --in_front;
        batch.push_back(scene::cmd_reparent(id, parent, base++ + in_front));
        append_part(batch, doc, *e, parent);
        if (e->parent == parent || !placed_components(s, *e, room).contains("Transform")) continue;
        const scene::Mat4 world = prefab_world_matrix(s, doc, id);
        append_transform(batch, *e, transform_json(parent.valid() ? to_parent * world : world));
    }
    const scene::Result r = s.apply(scene::cmd_batch(std::move(batch)));
    if (!r.ok) return CommandResult::fail(r.reason);
    return CommandResult::success(Value(Object{{"ids", ids_value(ids)}}));
}

JAGE_EDITOR_COMMAND("entity.move", "Move Entities", "Entity", "", "moves entities under a parent and between its children as one undo step; world positions stay", kMove, &entity_move, true, true, true, None);

struct Reveal final : CommandState { std::uint64_t count = 0; scene::LocalId id; bool rename = false; };

constexpr CommandParam kReveal[] = {{"id", "string", "local id in the active scene (default: the primary selection)", false}};
CommandResult reveal(Session& s, const CommandArgs& a) {
    const std::string given = a.str("id");
    const scene::LocalId id = given.empty() || given == "primary" ? s.primary() : scene::LocalId::parse(given);
    if (s.active()->doc->find(id) == nullptr) return CommandResult::fail(given.empty() ? "nothing is selected" : "no entity " + given + " in the scene");
    std::unique_ptr<CommandState>& state = s.command_state("hierarchy.reveal");
    if (state == nullptr) state = std::make_unique<Reveal>();
    auto& r = static_cast<Reveal&>(*state);
    ++r.count;
    r.id = id;
    r.rename = false;
    s.window_request = "show:hierarchy";
    s.touch("window");
    return CommandResult::success(Value(Object{{"id", Value(id.str())}}));
}
JAGE_EDITOR_COMMAND("hierarchy.reveal", "Show in Hierarchy", "Entity", "", "shows the Hierarchy, opens the rows above an entity and scrolls to it", kReveal, &reveal, true, true, false, None);
}  // namespace

std::string scene_move_refusal(Session& s, std::string_view from, std::string_view to) {
    if (s.playing()) return "Stop the game to move between scenes";
    if (from == to) return "they are in " + std::string(to) + " already";
    for (const std::string_view name : {from, to}) {
        const OpenDocument* d = s.document(name);
        if (d == nullptr) return "no open scene " + std::string(name);
        if (d->doc->kind() == scene::DocumentKind::World || d->doc->kind() == scene::DocumentKind::Chunk) return "The chunks of a streamed world give and take by position";
        if (d->doc->is_prefab()) return std::string(name) + " is a prefab: copy and paste";
    }
    return {};
}

std::uint64_t hierarchy_reveal(Session& s, scene::LocalId& id) {
    const auto* r = static_cast<const Reveal*>(s.command_state("hierarchy.reveal").get());
    if (r == nullptr) return 0;
    id = r->id;
    return r->count;
}

void reveal_for_rename(Session& s, scene::LocalId id) {
    if (s.run("hierarchy.reveal", Value(Object{{"id", Value(id.str())}})).ok) static_cast<Reveal*>(s.command_state("hierarchy.reveal").get())->rename = true;
}

bool take_reveal_rename(Session& s) {
    auto* r = static_cast<Reveal*>(s.command_state("hierarchy.reveal").get());
    return r != nullptr && std::exchange(r->rename, false);
}

std::vector<scene::LocalId> topmost(const scene::Document& doc, const std::vector<scene::LocalId>& ids) {
    std::vector<scene::LocalId> out;
    for (const scene::LocalId root : doc.roots())
        walk(doc, root, [&](scene::LocalId id) {
            if (std::find(ids.begin(), ids.end(), id) == ids.end()) return true;
            out.push_back(id);
            return false;
        });
    return out;
}

void HierarchyEdit::activate(Session& s, const std::string& document) {
    if (document.empty() || (s.active() != nullptr && s.active()->name == document)) return;
    const Session::AtOnce now(s);  // what follows works in that scene
    (void)s.run("scene.activate", Value(Object{{"name", Value(document)}}));
}

void HierarchyEdit::select(Session& s, const std::string& id, bool shift, bool ctrl) {
    Array ids;
    bool ranged = false;
    if (shift && active_order) {
        std::vector<scene::LocalId> shown;
        active_order(shown);
        const auto from = std::find(shown.begin(), shown.end(), scene::LocalId::parse(anchor_));
        const auto to = std::find(shown.begin(), shown.end(), scene::LocalId::parse(id));
        if (from != shown.end() && to != shown.end()) {
            for (auto it = std::min(from, to); it <= std::max(from, to); ++it) ids.emplace_back(it->str());
            ranged = true;
        }
    } else if (shift) {
        const auto from = std::find(order.begin(), order.end(), anchor_), to = std::find(order.begin(), order.end(), id);
        if (from != order.end() && to != order.end()) {
            for (auto it = std::min(from, to); it <= std::max(from, to); ++it) ids.emplace_back(*it);
            ranged = true;
        }
    }
    if (!ranged) {
        if (ctrl) {
            bool was = false;
            for (const scene::LocalId x : s.selection()) if (x.str() == id) was = true; else ids.emplace_back(x.str());
            if (!was) ids.emplace_back(id);
            anchor_ = id;
        } else { ids.emplace_back(id); anchor_ = id; }
    }
    const std::string primary = ids.empty() ? std::string() : std::any_of(ids.begin(), ids.end(), [&](const Value& v) { return v.as_string() == id; }) ? id : ids.back().as_string();
    (void)s.run("selection.set", Value(Object{{"ids", Value(std::move(ids))}, {"primary", Value(primary)}}));
}

void HierarchyEdit::rename(Session& s, const std::string& id) {
    if (s.active() == nullptr || s.active()->doc->find(scene::LocalId::parse(id)) == nullptr) return;
    renaming_ = id;
    name_ = s.active()->doc->find(scene::LocalId::parse(id))->name;
    focus_name_ = true;
    if (changed) changed();
}

void HierarchyEdit::build_name_field(Session& s, ui::Element& row, std::string_view) {
    ui::Element& field = add_child(row, "TextField", "hierarchy-rename", "jage-grow jage-rename", name_);
    field.on_text_changed = [this](ui::Element& e) { name_ = e.text(); };
    const auto finish = [this, &s](ui::Element& e) {
        const std::string id = std::exchange(renaming_, {}), name = e.text();
        if (id.empty()) return;
        const scene::Entity* entity = s.active() != nullptr ? s.active()->doc->find(scene::LocalId::parse(id)) : nullptr;
        if (entity != nullptr && !name.empty() && name != entity->name) (void)s.run("entity.rename", Value(Object{{"id", Value(id)}, {"name", Value(name)}}));
        if (changed) changed();
    };
    field.on_confirm = finish;
    field.on_blur = finish;
    field.on_key_trickle = [this](ui::Element&, ui::KeyboardEvent& k) { if (k.key == ui::Key::Escape) { renaming_.clear(); if (changed) changed(); } };
}

void HierarchyEdit::focus_name_field(ui::Element& list) {
    if (!std::exchange(focus_name_, false) || list.document() == nullptr) return;
    if (ui::Element* field = list.find("hierarchy-rename")) { list.document()->focus(field); field->set_selection(name_.size(), 0); }
}

void HierarchyEdit::drop(Session& s, const ui::DragEvent& e, const std::string& parent, const std::string& before) {
    if (e.data.type == "entities") {
        if (s.active() == nullptr) return;
        Array ids;
        for (const std::string& id : e.data.items) ids.emplace_back(id);
        if (e.data.origin != s.active()->name) {
            (void)s.run("entity.to_scene", Value(Object{{"ids", Value(std::move(ids))}, {"from", Value(e.data.origin)}, {"to", Value(s.active()->name)}, {"parent", Value(parent)}, {"before", Value(before)}}));
            return;
        }
        (void)s.run("entity.move", Value(Object{{"ids", Value(std::move(ids))}, {"parent", Value(parent)}, {"before", Value(before)}}));
        return;
    }
    const Placeables things = placeables(s, e.data, true);
    if (!things.any()) return;
    Array paths, prefabs;
    for (const std::string& p : things.models) paths.emplace_back(p);
    for (const std::string& p : things.images) paths.emplace_back(p);
    for (const std::string& p : things.prefabs) prefabs.emplace_back(p);
    Value args(Object{{"paths", Value(std::move(paths))}, {"prefabs", Value(std::move(prefabs))}, {"parent", Value(parent)}});
    if (!before.empty()) {
        const std::vector<scene::LocalId> there = siblings(*s.active()->doc, parent.empty() ? scene::LocalId{} : scene::LocalId::parse(parent));
        args.set("index", Value(static_cast<std::int64_t>(std::find(there.begin(), there.end(), scene::LocalId::parse(before)) - there.begin())));
    }
    (void)s.run("asset.place", args);
}

void HierarchyEdit::attach(Session& s, ui::Element& row, const Row& r) {
    row.on_pointer = nullptr;  // a pointer handler would take the press from the click and the drag
    row.on_click = [this, &s, r](ui::Element& e) {
        const ui::PointerEvent mods = e.document() != nullptr ? e.document()->last_pointer() : ui::PointerEvent{};
        activate(s, r.document);
        const std::int64_t now = platform::monotonic_ns();
        const bool twice = clicked_ == r.id && clicked_document_ == r.document && now - clicked_at_ < 500'000'000 && !mods.shift && !mods.ctrl;
        clicked_ = r.id;
        clicked_document_ = r.document;
        clicked_at_ = twice ? 0 : now;
        if (twice) {
            if (s.primary().str() != r.id) select(s, r.id, false, false);
            (void)s.run("view.focus");
            return;
        }
        select(s, r.id, mods.shift, mods.ctrl);
    };
    row.on_context_menu = [this, &s, r](ui::Element& e, const ui::PointerEvent& at) {
        activate(s, r.document);
        if (std::none_of(s.selection().begin(), s.selection().end(), [&](scene::LocalId id) { return id.str() == r.id; })) select(s, r.id, false, false);
        else if (const std::vector<scene::LocalId> kept = s.selection(); s.primary().str() != r.id) s.select(kept, scene::LocalId::parse(r.id));  // the rows act for the clicked one
        if (e.document() != nullptr) e.document()->menu().open_at(at.x, at.y, menu(s, r.id));
    };
    // the scene of the row; a drop stays inside it, and one into a scene that is not the active one moves its own entities only
    const auto scene_of = [&s, r]() { return r.document.empty() ? s.active() : s.document(r.document); };
    // the drag leaves the active scene and the selection as they are: a row of another scene is carried from its own scene
    row.on_drag_start = [&s, r](ui::Element&, ui::DragData& d) {
        OpenDocument* from = r.document.empty() ? s.active() : s.document(r.document);
        if (from == nullptr) return false;
        const scene::Entity* e = from->doc->find(scene::LocalId::parse(r.id));
        if (e == nullptr) return false;
        d.type = "entities";
        d.origin = from->name;
        const bool active = from == s.active();
        // a row outside the selection goes alone and leaves the selection, so the Inspector keeps the field it is dropped on
        if (!active || std::none_of(s.selection().begin(), s.selection().end(), [&](scene::LocalId id) { return id.str() == r.id; })) d.items.push_back(r.id);
        else for (const scene::LocalId id : topmost(*from->doc, s.selection())) d.items.push_back(id.str());
        d.label = d.items.size() == 1 ? e->name : std::to_string(d.items.size()) + " entities";
        const bool prefab = e->prefab != nullptr;
        d.dress = [prefab](ui::Element& ghost) { add_icon(ghost, prefab ? Icon::Prefab : Icon::Entity, "jage-row__icon"); };
        return !d.items.empty();
    };
    // the upper quarter of a row is in front of it, the lower one behind it, the middle below it
    const auto place = [r](const ui::Element& e, float y) {
        const ui::Rect box = e.box().world;
        const float t = (y - box.y) / std::max(1.0f, box.height);
        return t < 0.25f ? ui::DropPlace::Before : t > 0.75f ? ui::DropPlace::After : ui::DropPlace::Into;
    };
    // the parent and the next sibling a place means; an open row's lower edge is in front of its first child
    const auto meaning = [r, scene_of](ui::DropPlace where, std::string& parent, std::string& before) {
        const OpenDocument* od = scene_of();
        if (od == nullptr) return false;
        const scene::Document& doc = *od->doc;
        const scene::LocalId id = scene::LocalId::parse(r.id);
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) return false;
        if (where == ui::DropPlace::Into) { parent = r.id; return true; }
        if (where == ui::DropPlace::After && r.open && !e->children.empty()) { parent = r.id; before = e->children.front().str(); return true; }
        parent = e->parent.valid() ? e->parent.str() : std::string();
        if (where == ui::DropPlace::Before) { before = r.id; return true; }
        const std::vector<scene::LocalId> there = siblings(doc, e->parent);
        const auto next = std::find(there.begin(), there.end(), id) + 1;
        if (next < there.end()) before = next->str();
        return true;
    };
    row.on_drag_over = [this, &s, r, place, meaning, scene_of](ui::Element& e, ui::DragEvent& ev) {
        const OpenDocument* od = scene_of();
        if (od == nullptr) return;
        const scene::Entity* on = od->doc->find(scene::LocalId::parse(r.id));
        if (on == nullptr) return;
        if (ev.rest > 0.7 && r.children && !r.open && unfold) unfold(r.id);
        if (od != s.active() && ev.data.type != "entities") return;
        if (!material_drop(s, ev.data).empty()) {
            std::string why;
            const scene::LocalId target = material_target(*od->doc, on->id, why);
            if (target.valid()) { ev.accepted = true; ev.verb = "Set the material of " + od->doc->find(target)->name; }
            else { ev.refused = true; ev.verb = std::move(why); }
            return;
        }
        if (!texture_set_drop(s, ev.data).empty()) {
            std::string why;
            if (!texture_set_objects(s, on->id, why).empty()) { ev.accepted = true; ev.verb = "Put the texture set on " + on->name; }
            else { ev.refused = true; ev.verb = std::move(why); }
            return;
        }
        std::string parent, before;
        const ui::DropPlace where = place(e, ev.y);
        if (!meaning(where, parent, before)) return;
        if (ev.data.type == "entities") {
            if (ev.data.origin != od->name) {
                if (std::string why = scene_move_refusal(s, ev.data.origin, od->name); !why.empty()) { ev.refused = true; ev.verb = std::move(why); return; }
                ev.accepted = true;
                ev.place = where;
                ev.indent = r.indent;
                ev.verb = where == ui::DropPlace::Into ? "Below " + on->name + " in " + od->name : "Into " + od->name;
                return;
            }
            for (const std::string& id : ev.data.items) if (id == parent || (!parent.empty() && od->doc->is_ancestor(scene::LocalId::parse(id), scene::LocalId::parse(parent)))) return;
            if (ev.data.items.size() == 1 && ev.data.items.front() == r.id) return;
        } else if (!placeables(s, ev.data, true).any()) return;
        ev.accepted = true;
        ev.place = where;
        ev.indent = r.indent + (where == ui::DropPlace::After && r.open && r.children ? 12.0f : 0.0f);
        if (where == ui::DropPlace::Into) ev.verb = "Below " + on->name;
    };
    row.on_drop = [this, &s, r, meaning](ui::Element&, ui::DragEvent& ev) {
        activate(s, r.document);
        if (const std::string material = material_drop(s, ev.data); !material.empty()) { (void)s.run("material.assign", Value(Object{{"id", Value(r.id)}, {"path", Value(material)}})); return; }
        if (const std::vector<std::string> pictures = texture_set_drop(s, ev.data); !pictures.empty()) { bring_in_on(s, pictures, scene::LocalId::parse(r.id), 0); return; }
        std::string parent, before;
        if (s.active() != nullptr && meaning(ev.place, parent, before)) drop(s, ev, parent, before);
    };
}

void HierarchyEdit::attach_list(Session& s, ui::Element& list) {
    list.set_focusable(true);
    list.on_key = [this, &s](ui::Element& e, ui::KeyboardEvent& k) {
        const ui::Element* focused = e.document() != nullptr ? e.document()->focused() : nullptr;
        if ((focused == nullptr || !focused->text_field()) && key(s, k)) k.prevented = true;  // a name field keeps its own keys
    };
    list.on_click = [&s](ui::Element& e) { if (e.document() == nullptr || (!e.document()->last_pointer().shift && !e.document()->last_pointer().ctrl)) (void)s.run("selection.clear"); };
    list.on_context_menu = [this, &s](ui::Element& e, const ui::PointerEvent& at) { if (e.document() != nullptr && s.active() != nullptr) e.document()->menu().open_at(at.x, at.y, menu(s, {})); };
    list.on_drag_over = [&s](ui::Element&, ui::DragEvent& ev) {
        if (s.active() == nullptr || (ev.data.type != "entities" && !placeables(s, ev.data, true).any())) return;
        if (ev.data.type == "entities" && ev.data.origin != s.active()->name) {
            std::string why = scene_move_refusal(s, ev.data.origin, s.active()->name);
            ev.accepted = why.empty();
            ev.refused = !ev.accepted;
            ev.verb = ev.accepted ? "Into " + s.active()->name : std::move(why);
            return;
        }
        ev.accepted = true;
        ev.verb = "Into the scene";
    };
    list.on_drop = [this, &s](ui::Element&, ui::DragEvent& ev) { drop(s, ev, {}, {}); };
}

std::vector<ui::MenuItem> HierarchyEdit::menu(Session& s, const std::string& id) {
    EntityMenu m;
    m.id = id.empty() ? scene::LocalId{} : scene::LocalId::parse(id);
    m.choose = choose;
    m.rename = [this, &s, id] { rename(s, id); };
    m.created = [this, &s, id](scene::LocalId made, bool child) {
        if (child && unfold) unfold(id);
        rename(s, made.str());
    };
    return entity_menu_items(s, m);
}

bool HierarchyEdit::key(Session& s, const ui::KeyboardEvent& k) {
    if (s.active() == nullptr) return false;
    const std::string primary = s.primary().valid() ? s.primary().str() : std::string();
#if defined(__APPLE__)
    const bool rename_key = k.key == ui::Key::F2 || k.key == ui::Key::Enter;
#else
    const bool rename_key = k.key == ui::Key::F2;
#endif
    if (rename_key && !primary.empty()) { rename(s, primary); return true; }
    if (k.ctrl) return false;
    if ((k.key == ui::Key::Left || k.key == ui::Key::Right) && !primary.empty() && !k.shift) {
        const bool open = k.key == ui::Key::Right;
        if (fold && fold(primary, open, k.alt)) return true;
        const scene::Entity* e = s.active()->doc->find(s.primary());
        if (e == nullptr) return true;
        if (!open && e->parent.valid()) select(s, e->parent.str(), false, false);
        if (open && !e->children.empty()) select(s, e->children.front().str(), false, false);
        return true;
    }
    if (k.alt) return false;
    if (k.key != ui::Key::Up && k.key != ui::Key::Down && k.key != ui::Key::Home && k.key != ui::Key::End) return false;
    if (active_order) {
        std::vector<scene::LocalId> shown;
        active_order(shown);
        if (shown.empty()) return false;
        const auto at = std::find(shown.begin(), shown.end(), s.primary());
        const auto index = static_cast<std::size_t>(at - shown.begin());
        std::size_t to = index;
        if (k.key == ui::Key::Up) to = at == shown.end() ? shown.size() - 1 : index > 0 ? index - 1 : 0;
        else if (k.key == ui::Key::Down) to = at == shown.end() ? 0 : std::min(shown.size() - 1, index + 1);
        else if (k.key == ui::Key::Home) to = 0;
        else if (k.key == ui::Key::End) to = shown.size() - 1;
        if (to != index) select(s, shown[to].str(), k.shift, false);
        return true;
    }
    if (order.empty()) return false;
    const auto at = std::find(order.begin(), order.end(), primary);
    const auto index = static_cast<std::size_t>(at - order.begin());
    std::size_t to = index;
    if (k.key == ui::Key::Up) to = at == order.end() ? order.size() - 1 : index > 0 ? index - 1 : 0;
    else if (k.key == ui::Key::Down) to = at == order.end() ? 0 : std::min(order.size() - 1, index + 1);
    else if (k.key == ui::Key::Home) to = 0;
    else if (k.key == ui::Key::End) to = order.size() - 1;
    if (to != index) select(s, order[to], k.shift, false);
    return true;
}

}  // namespace jage::editor
