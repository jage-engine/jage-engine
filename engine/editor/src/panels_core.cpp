// Hierarchy, console, validation and session panels.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>

#include "jage/editor/validators.hpp"
#include "jage/editor/held_read.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/hierarchy.hpp"
#include "jage/editor/hierarchy_edit.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/tour.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/diff.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/validation.hpp"
#include "jage/ui/layout.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

Value ids_json(std::initializer_list<std::string> ids) { Array a; for (const std::string& i : ids) a.emplace_back(i); Object o; o.emplace_back("ids", Value(std::move(a))); return Value(std::move(o)); }
Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }

}  // namespace

std::string document_folder(Session& s, std::string_view name, std::string& error) {
    std::string full;
    if (s.project() == nullptr) { error = "no project open"; return {}; }
    if (!s.project()->scene_path(name, "", full, error)) return {};
    if (!platform::exists(full)) { error = std::string(name) + " has no folder yet: save it first"; return {}; }
    return full;
}

std::string console_summary(std::string_view message) {
    const std::string_view line = message.substr(0, message.find_first_of("\r\n"));
    const std::size_t head = line.find(": ");
    if (head == std::string_view::npos) return std::string(line);
    // "head: name: reason; name: reason; ...": the reasons in the order they come up, each with its count
    const std::string_view body = line.substr(head + 2);
    std::vector<std::pair<std::string_view, std::size_t>> reasons;
    std::size_t items = 0;
    for (std::size_t at = 0; at < body.size();) {
        std::size_t end = body.find("; ", at);
        if (end == std::string_view::npos) end = body.size();
        std::string_view item = body.substr(at, end - at);
        at = end + 2;
        if (!item.empty() && item.back() == ';') item.remove_suffix(1);
        if (item.empty()) continue;
        const std::size_t colon = item.rfind(": ");
        if (colon == std::string_view::npos) return std::string(line);
        const std::string_view reason = item.substr(colon + 2);
        const auto known = std::ranges::find_if(reasons, [&](const auto& r) { return r.first == reason; });
        if (known == reasons.end()) reasons.emplace_back(reason, 1); else ++known->second;
        ++items;
    }
    if (items < 3) return std::string(line);
    std::string out = std::string(line.substr(0, head)) + ": " + std::to_string(items) + " objects: ";
    for (std::size_t i = 0; i < reasons.size(); ++i) out += (i == 0 ? "" : "; ") + (reasons.size() > 1 ? std::to_string(reasons[i].second) + " " : std::string()) + std::string(reasons[i].first);
    return out;
}

namespace {
// ---- hierarchy ------------------------------------------------------------
class HierarchyPanel : public Panel {
public:
    std::string_view id() const noexcept override { return "hierarchy"; }
    bool shows_values() const noexcept override { return false; }
    void build(Session& s, ui::Element& root) override {
        ui::Element& bar = add_child(root, "VisualElement", "", "jage-panelbar");
        ui::Element& create = add_icon_button(bar, "hierarchy-create", Icon::Plus, "Create");
        create.on_click = [&s, this](ui::Element& e) {
            if (e.document() == nullptr) return;
            // the rows of Entity > Create, then the UI document, which asks for its name
            std::vector<ui::MenuItem> items = menu_items(s, DockLayout{}, "Entity/Create", [&s](std::string_view command, const Value& params) { (void)s.run(command, params); });
            items.push_back(ui::MenuItem::line());
            ui::MenuItem document;
            document.name = "ui-document";
            document.text = "UI Document...";
            document.enabled = s.has_project();
            document.run = [&s, this] { prompt_.open(s, UiFileKind::Document); dirty = true; };
            items.push_back(std::move(document));
            e.document()->menu().open(e.box().world, std::move(items));
        };
        ui::Element& field = add_child(bar, "VisualElement", "", "jage-search jage-grow");
        ui::Element& search = add_child(field, "TextField", "hierarchy-search", "jage-search__field jage-grow");
        add_icon(field, Icon::Search, "jage-search__icon");
        search.set_attribute("placeholder", "Search");
        open_reveal(s);
        filter_ = state.find("filter") != nullptr ? state.find("filter")->as_string() : std::string();
        search.set_text(filter_);
        search.on_text_changed = [this, &s](ui::Element& e) {
            filter_ = e.text();
            state.set("filter", Value(filter_));
            if (ui::Element* rows = find_panel_rows(e)) {
                rebuild_flat(s);
                (void)rows->configure_list(flat_.rows.size(), kRowHeight);
            } else {
                dirty = true;
            }
        };
        built_prompt_ = prompt_.active();
        built_playing_ = s.playing();
        built_empty_ = s.documents().empty();
        built_renaming_ = edit_.renaming();
        built_world_ = s.world_editing() != nullptr ? s.world_editing()->world : std::string();
        if (prompt_.active()) prompt_.build(s, root, [this] { dirty = true; }, [this](const std::string&) { dirty = true; });
        if (s.documents().empty()) {
            flat_.heads.clear();
            flat_.rows.clear();
            collapsed_cache_.clear();
            built_docs_.clear();
            add_child(root, "Label", "", "jage-hint", "No scene open");
            return;
        }
        if (s.playing()) add_child(root, "Label", "hierarchy-playing", "jage-play-note", "Play mode: changes are lost on Stop, except values kept in the Inspector");
        rebuild_flat(s);  // only the rows in view have an element
        sync_selection(s);
        capture_stamps(s);
        edit_.changed = [this] { dirty = true; };
        edit_.choose = choose;
        edit_.order.clear();
        edit_.active_order = [this](std::vector<scene::LocalId>& out) {
            out.clear();
            out.reserve(flat_.rows.size());
            for (const HierarchyFlatRow& r : flat_.rows) if (!r.head() && r.active()) out.push_back(r.id);
        };
        edit_.unfold = [this, &s](const std::string& id) {
            const scene::LocalId lid = scene::LocalId::parse(id);
            for (std::size_t i = 0; i < flat_.rows.size(); ++i)
                if (!flat_.rows[i].head() && flat_.rows[i].active() && flat_.rows[i].id == lid && flat_.rows[i].folded()) { toggle(s, nullptr, i, flat_.rows[i]); break; }
        };
        edit_.fold = [this, &s](const std::string& id, bool open, bool branch) {
            const OpenDocument* d = s.active();
            const scene::LocalId lid = scene::LocalId::parse(id);
            if (d == nullptr || d->doc->find(lid) == nullptr || d->doc->find(lid)->children.empty()) return false;
            std::size_t at = 0;
            while (at < flat_.rows.size() && (flat_.rows[at].head() || !flat_.rows[at].active() || flat_.rows[at].id != lid)) ++at;
            if (at == flat_.rows.size() || (!branch && flat_.rows[at].folded() != open)) return false;
            if (!branch) { toggle(s, nullptr, at, flat_.rows[at]); return true; }
            std::vector<std::string> keys;
            const auto add = [&](auto& self, scene::LocalId one) -> void {
                const scene::Entity* e = d->doc->find(one);
                if (e == nullptr || e->children.empty()) return;
                keys.push_back(d->name + ":" + one.str());
                for (const scene::LocalId child : e->children) self(self, child);
            };
            add(add, lid);
            for (const char* list : {"collapsed", "expanded"}) {
                const std::set<std::string> ours(keys.begin(), keys.end());
                Array kept;
                if (const Value* v = state.find(list)) for (const Value& x : v->as_array()) if (!ours.contains(x.as_string())) kept.push_back(x);
                if ((std::string_view(list) == "expanded") == open) for (const std::string& k : keys) kept.emplace_back(k);
                state.set(list, Value(std::move(kept)));
            }
            dirty = true;
            return true;
        };
        const OpenDocument* act = s.active();
        built_prefab_ = act != nullptr && act->doc->is_prefab();
        built_prefab_name_ = built_prefab_ ? act->name : std::string();
        built_prefab_back_ = built_prefab_ && s.prefab_return_top() != nullptr ? s.prefab_return_top()->document : std::string();
        if (built_prefab_) {
            ui::Element& pfbar = add_child(root, "VisualElement", "hierarchy-prefab-bar", "jage-panelbar");
            add_child(pfbar, "Label", "", "jage-grow jage-dim", "Prefab: " + act->name);
            const SelectionMark* ret = s.prefab_return_top();
            ui::Element& back = add_child(pfbar, "Button", "hierarchy-prefab-back", "", ret != nullptr ? "Back to " + ret->document : "Return to Scene");
            back.on_click = [&s](ui::Element&) { (void)s.run("prefab.back"); };
        }
        ui::Element& list = add_child(root, "ScrollView", "hierarchy-list", "jage-grow");
        edit_.attach_list(s, list);
        ui::Element& rows = add_child(list, "ListView", "hierarchy-rows", "jage-rows");
        rows.set_focusable(false);  // the list around it takes the keys
        rows.on_bind_row = [this, &s](ui::Element& row, std::size_t index) { if (index < flat_.rows.size()) fill(s, row, index, flat_.rows[index]); };
        (void)rows.configure_list(flat_.rows.size(), kRowHeight);
        reveal_primary(s, rows);
    }
    bool follow(Session& s, ui::Element& root) override {
        ui::Element* rows = root.find("hierarchy-rows");
        if (rows == nullptr || prompt_.active() != built_prompt_ || s.playing() != built_playing_ || s.documents().empty() != built_empty_) return false;
        if (edit_.name_waits() || edit_.renaming() != built_renaming_) return false;
        if (scene::LocalId id; hierarchy_reveal(s, id) != reveals_seen_) return false;
        const std::string world_name = s.world_editing() != nullptr ? s.world_editing()->world : std::string();
        if (world_name != built_world_) return false;
        const OpenDocument* act = s.active();
        const bool is_prefab = act != nullptr && act->doc->is_prefab();
        const std::string pf_name = is_prefab ? act->name : std::string();
        const std::string pf_back = is_prefab && s.prefab_return_top() != nullptr ? s.prefab_return_top()->document : std::string();
        if (is_prefab != built_prefab_ || pf_name != built_prefab_name_ || pf_back != built_prefab_back_) return false;
        if (!docs_match(s)) return false;
        sync_selection(s);
        (void)rows->configure_list(flat_.rows.size(), kRowHeight);
        reveal_primary(s, *rows);
        return true;
    }
    void restored(Session&, ui::Element& root) override {
        ui::Element* list = root.find("hierarchy-list");
        if (list == nullptr || list->document() == nullptr || !edit_.name_waits()) return;
        // the row to rename has an element once it is in view and bound
        ui::Element* rows = root.find("hierarchy-rows");
        const scene::LocalId target = scene::LocalId::parse(edit_.renaming());
        for (std::size_t i = 0; rows != nullptr && i < flat_.rows.size(); ++i)
            if (!flat_.rows[i].head() && flat_.rows[i].active() && flat_.rows[i].id == target) { rows->scroll_to_index(i); break; }
        (void)list->document()->update();
        edit_.focus_name_field(*list);
    }
    // the chunk count follows the flight without a rebuild
    void tick(Session& s, ui::Element& content, float) override {
        // the pressed eye scrolled out of the list or its press ended elsewhere: the rows show their own marks again
        if (sweep_.to != sweep_.from && content.document() != nullptr)
            if (const ui::Element* held = content.document()->captured(); held == nullptr || held->id() != sweep_.eye) { sweep_ = {}; dirty = true; }
        std::size_t loaded = 0, units = 0;
        if (!world_chunks(s, loaded, units)) return;
        if (ui::Element* e = content.find("scene-chunks"))
            if (const std::string text = chunks_text(loaded, units); e->text() != text) e->set_text(text);
    }
private:
    struct DocStamp {
        std::uint64_t opened = 0;
        std::string name;
        std::uint64_t revision = 0;
        std::size_t entity_count = 0;
        bool unsaved = false;
        bool active = false;
        bool prefab = false;
    };
    NewUiPrompt prompt_;
    static ui::Element* find_rows_ancestor(ui::Element& e) {
        for (ui::Element* p = e.parent(); p != nullptr; p = p->parent()) if (p->name() == "hierarchy-rows") return p;
        return nullptr;
    }
    static ui::Element* find_panel_rows(ui::Element& e) {
        for (ui::Element* p = e.parent(); p != nullptr; p = p->parent())
            if (ui::Element* rows = p->find("hierarchy-rows")) return rows;
        return nullptr;
    }
    // folds go by a document's name: one that got another name keeps them
    void follow_names(Session& s) {
        for (const DocStamp& st : built_docs_) {
            const auto now = std::find_if(s.documents().begin(), s.documents().end(), [&](const auto& d) { return d->opened == st.opened; });
            if (now == s.documents().end() || (*now)->name == st.name) continue;
            for (const char* list : {"collapsed", "expanded"}) {
                const Value* v = state.find(list);
                if (v == nullptr || v->type() != core::json::Type::Array) continue;
                Array keys;
                for (const Value& x : v->as_array()) {
                    const std::string& key = x.as_string();
                    keys.emplace_back(key == "scene:" + st.name ? "scene:" + (*now)->name : key.starts_with(st.name + ":") ? (*now)->name + key.substr(st.name.size()) : key);
                }
                state.set(list, Value(std::move(keys)));
            }
        }
    }
    void rebuild_flat(Session& s) {
        follow_names(s);
        hierarchy_flat_rows(s, state, filter_, flat_);
        collapsed_cache_.clear();
        collapsed_cache_.resize(flat_.heads.size());
        for (std::size_t i = 0; i < flat_.heads.size(); ++i) collapsed_cache_[i] = hierarchy_collapsed_ids(flat_.heads[i].document, state);
    }
    void sync_selection(Session& s) {
        selected_.clear();
        for (const scene::LocalId id : s.selection()) selected_.insert(id.value);
        primary_ = s.primary();
        if (!selected_.empty() || s.terrain_selected()) head_.clear();
    }
    void capture_stamps(Session& s) {
        const OpenDocument* act = s.active();
        built_docs_.clear();
        built_docs_.reserve(s.documents().size());
        for (const auto& d : s.documents())
            built_docs_.push_back({d->opened, d->name, d->revision, d->doc->entity_count(), s.has_unsaved_changes(d->name), act == d.get(), d->doc->is_prefab()});
        built_world_unsaved_ = !built_world_.empty() && s.has_unsaved_changes(built_world_);
    }
    bool docs_match(Session& s) const {
        if (s.documents().size() != built_docs_.size()) return false;
        if (!built_world_.empty() && s.has_unsaved_changes(built_world_) != built_world_unsaved_) return false;
        const OpenDocument* act = s.active();
        for (std::size_t i = 0; i < built_docs_.size(); ++i) {
            const OpenDocument& d = *s.documents()[i];
            const DocStamp& st = built_docs_[i];
            if (d.name != st.name || d.revision != st.revision || d.doc->entity_count() != st.entity_count || s.has_unsaved_changes(d.name) != st.unsaved || (act == &d) != st.active || d.doc->is_prefab() != st.prefab) return false;
        }
        return true;
    }
    // hierarchy.reveal: no search in the way and every row above the entity open
    void open_reveal(Session& s) {
        scene::LocalId id;
        const std::uint64_t asked = hierarchy_reveal(s, id);
        const OpenDocument* d = s.active();
        if (std::exchange(reveals_seen_, asked) == asked || d == nullptr) return;
        const scene::Entity* e = d->doc->find(id);
        if (e == nullptr) return;
        std::vector<std::string> keys{"scene:" + d->name};
        if (s.world_editing() != nullptr) keys.push_back("scene:" + s.world_editing()->world);
        for (scene::LocalId p = e->parent; p.valid(); p = d->doc->find(p)->parent) keys.push_back(d->name + ":" + p.str());
        for (const char* list : {"collapsed", "expanded"}) {
            Array kept;
            if (const Value* v = state.find(list)) for (const Value& x : v->as_array()) if (std::find(keys.begin(), keys.end(), x.as_string()) == keys.end()) kept.push_back(x);
            if (std::string_view(list) == "expanded") for (const std::string& k : keys) kept.emplace_back(k);
            state.set(list, Value(std::move(kept)));
        }
        state.set("filter", Value(std::string()));
        reveal_ = id;
        revealed_.clear();
        if (take_reveal_rename(s)) edit_.rename(s, id.str());
    }
    void reveal_primary(Session& s, ui::Element& rows) {
        // the primary, or the head of a scene activated from elsewhere, comes into view when it changed, not when the list was only built again
        const std::string active = s.active() != nullptr ? s.active()->name : std::string();
        const std::string shown = active + (s.primary().valid() ? ":" + s.primary().str() : std::string());
        if (shown == revealed_) return;
        revealed_ = shown;
        const scene::LocalId wanted = reveal_.valid() ? std::exchange(reveal_, {}) : s.primary();
        for (std::size_t i = 0; i < flat_.rows.size(); ++i) {
            const HierarchyFlatRow& fr = flat_.rows[i];
            if (wanted.valid() ? (!fr.head() && fr.active() && fr.id == wanted) : (fr.head() && flat_.heads[fr.doc_index].document == active)) {
                rows.scroll_to_index(i);
                break;
            }
        }
    }
    // a row's fold key moves in or out of the list that says the opposite of how it stands
    void toggle(Session& s, ui::Element* rows, std::size_t index, const HierarchyFlatRow& row) {
        if (row.doc_index >= flat_.heads.size()) return;
        const std::string& doc_name = flat_.heads[row.doc_index].document;
        const std::string key = row.head() ? "scene:" + doc_name : doc_name + ":" + row.id.str();
        const auto has = [this](const char* list, const std::string& k) { const Value* v = state.find(list); if (v != nullptr) for (const Value& x : v->as_array()) if (x.as_string() == k) return true; return false; };
        const auto put = [this](const char* list, const std::string& k, bool in) {
            Array keys;
            if (const Value* v = state.find(list)) for (const Value& x : v->as_array()) if (x.as_string() != k) keys.push_back(x);
            if (in) keys.emplace_back(k);
            state.set(list, Value(std::move(keys)));
        };
        const bool was_folded = row.folded();
        put("collapsed", key, !was_folded);
        if (was_folded || has("expanded", key)) put("expanded", key, was_folded);
        if (!row.head() && filter_.empty() && rows != nullptr && index < flat_.rows.size() && flat_.rows[index].id == row.id && flat_.rows[index].doc_index == row.doc_index) {
            if (row.doc_index < collapsed_cache_.size()) {
                if (!was_folded) collapsed_cache_[row.doc_index].insert(row.id.value);
                else collapsed_cache_[row.doc_index].erase(row.id.value);
            }
            flat_.rows[index].set_folded(!was_folded);
            if (!was_folded) {
                const std::uint16_t d0 = flat_.rows[index].depth;
                std::size_t end = index + 1;
                while (end < flat_.rows.size() && !flat_.rows[end].head() && flat_.rows[end].doc_index == row.doc_index && flat_.rows[end].depth > d0) ++end;
                if (end > index + 1) flat_.rows.erase(flat_.rows.begin() + static_cast<std::ptrdiff_t>(index + 1), flat_.rows.begin() + static_cast<std::ptrdiff_t>(end));
            } else if (const OpenDocument* d = s.document(doc_name); d != nullptr && row.doc_index < collapsed_cache_.size()) {
                std::vector<HierarchyFlatRow> sub;
                hierarchy_subtree_rows(*d, row.doc_index, row.id, row.depth, row.enabled(), row.active(), collapsed_cache_[row.doc_index], sub);
                if (!sub.empty()) flat_.rows.insert(flat_.rows.begin() + static_cast<std::ptrdiff_t>(index + 1), sub.begin(), sub.end());
            }
            (void)rows->configure_list(flat_.rows.size(), kRowHeight);
            return;
        }
        if (rows != nullptr) {
            rebuild_flat(s);
            (void)rows->configure_list(flat_.rows.size(), kRowHeight);
            return;
        }
        dirty = true;
    }
    // A control inside a row: the row's pointer handler would take its press and the click would never come.
    static void own_click(ui::Element& e, std::function<void(ui::Element&)> run) {
        e.on_click = run;
        e.on_pointer = [run = std::move(run)](ui::Element& at, const ui::PointerEventRef& ev) { if (ev.kind == "up" && at.box().world.contains(ev.x, ev.y)) { const auto chosen = run; chosen(at); } };
    }
    // Makes `r` the element of one row, whatever row it showed before.
    void fill(Session& s, ui::Element& r, std::size_t index, const HierarchyFlatRow& row) {
        if (row.doc_index >= flat_.heads.size()) return;
        const HierarchyHeadInfo& head = flat_.heads[row.doc_index];
        r.clear_children();
        r.on_click = nullptr;
        r.on_pointer = nullptr;
        r.on_context_menu = nullptr;
        r.on_drag_start = nullptr;
        r.on_drag_over = nullptr;
        r.on_drop = nullptr;
        r.set_name(row.head() ? "scene-" + head.document : row.active() ? "row-" + row.id.str() : "row-" + head.document + ":" + row.id.str());
        r.set_attribute("tooltip", "");
        r.set_inline_property("padding-left", std::to_string(4 + static_cast<int>(row.depth) * 12));  // the row gutter and one --indent step per depth
        r.set_picking(true);
        ui::Element& arrow = add_icon(r, row.folded() ? Icon::ChevronRight : Icon::ChevronDown, row.has_children() ? "jage-tree-arrow" : "jage-tree-arrow jage-tree-arrow--leaf");
        if (row.has_children()) {
            arrow.set_picking(true);
            own_click(arrow, [this, &s, index, row](ui::Element& el) { toggle(s, find_rows_ancestor(el), index, row); });
        }
        if (row.head()) fill_head(s, r, head); else fill_entity(s, r, index, row, head);
    }
    void fill_head(Session& s, ui::Element& r, const HierarchyHeadInfo& head) {
        const bool world = head.kind == HierarchyRow::Kind::World;
        r.set_attribute("class", "jage-row jage-scene-row");
        const OpenDocument* doc = s.document(head.document);
        const bool terrain = doc && doc->doc->terrain().survey.set;
        r.toggle_class("jage-row--selected", head_ == head.document || (terrain && doc == s.active() && s.terrain_selected()));
        r.toggle_class("jage-scene-row--active", head.active);
        r.toggle_class("jage-scene-row--play", head.active && s.playing());
        (void)add_icon(r, world ? Icon::Global : Icon::Scene, "jage-row__icon");
        add_child(r, "Label", "", "jage-row__name", head.unsaved ? head.name + " *" : head.name).set_attribute("tooltip", head.unsaved ? head.document + ": unsaved changes" : head.document);
        add_child(r, "VisualElement", "", "jage-grow").set_picking(false);
        if (terrain) {
            auto& ground = add_child(r, "Label", "terrain-" + head.document, "jage-meta", "Terrain");
            ground.set_picking(true);
            ground.toggle_class("jage-scene-row__terrain", doc == s.active() && s.terrain_selected());
            ground.set_attribute("tooltip", "Select the surveyed ground. Press F to frame it.");
            own_click(ground, [&s, name = head.document](ui::Element&) { s.set_active(name); s.select_terrain(); });
        }
        if (world && head.units > 0) add_child(r, "Label", "scene-chunks", "jage-meta", chunks_text(head.loaded, head.units));
        if (head.active && s.playing()) add_child(r, "Label", "", "jage-meta jage-play-mark", "Play");
        ui::Element& more = add_icon_button(r, "scene-menu-" + head.document, Icon::More, "Scene menu", "jage-ghost jage-eye");
        own_click(more, [this, &s, head](ui::Element& e) { if (e.document() != nullptr) e.document()->menu().open(e.box().world, head_menu(s, head)); });
        r.on_pointer = [this, &s, head](ui::Element& e, const ui::PointerEventRef& ev) {
            if (ev.kind == "down" && ev.button == static_cast<int>(ui::PointerButton::Right)) { if (e.document() != nullptr) e.document()->menu().open_at(ev.x, ev.y, head_menu(s, head)); return; }
            if (ev.kind != "up" || ev.button != static_cast<int>(ui::PointerButton::Left)) return;
            if (head_clicks_.click(head.document, ev.clicks)) { (void)s.run("scene.activate", obj({{"name", Value(head.document)}})); return; }
            if (head.active) {
                s.inspected_material.clear();
                s.inspected_materials.clear();
                s.inspected_volume.clear();
                s.graph_choice.shown = false;
                s.inspected_content.clear();
                s.clear_selection();
            }
            head_ = head.document;
            s.touch("selection");
        };
    }
    std::vector<ui::MenuItem> head_menu(Session& s, const HierarchyHeadInfo& head) {
        const bool world = head.kind == HierarchyRow::Kind::World, chunk = !world && s.in_edited_world(head.document);
        const std::string name = head.document;
        const auto item = [&s](std::string id, std::string text, std::string refusal, std::function<void(Session&)> run) {
            ui::MenuItem m;
            m.name = std::move(id);
            m.text = std::move(text);
            m.enabled = refusal.empty();
            m.tooltip = std::move(refusal);
            m.run = [&s, run = std::move(run)] { run(s); };
            return m;
        };
        std::vector<ui::MenuItem> out;
        out.push_back(item("scene-activate", "Set Active", s.active() != nullptr && s.active()->name == name ? "the scene is active" : "", [name](Session& to) { (void)to.run("scene.activate", obj({{"name", Value(name)}})); }));
        out.push_back(item("scene-play", "Play Scene", chunk ? "a chunk plays with its world" : s.playing() ? "play mode runs" : "", [name](Session& to) { (void)to.run("play.scene", obj({{"name", Value(name)}})); }));
        out.push_back(item("scene-save", "Save", head.unsaved ? "" : "no unsaved changes", [name](Session& to) { (void)to.run("scene.save", obj({{"name", Value(name)}})); }));
        out.push_back(item("scene-close", "Close", chunk ? "a chunk closes with its world" : "", [name, world](Session& to) { (void)(world ? to.run("world.close") : to.run("scene.close", obj({{"name", Value(name)}}))); }));
        out.push_back(ui::MenuItem::line());
        out.push_back(item("scene-reveal", kShowFolder, "", [name](Session& to) { show_folder(to, name); }));
        return out;
    }
#if defined(__APPLE__)
    static constexpr const char* kShowFolder = "Show in Finder";
#elif defined(_WIN32)
    static constexpr const char* kShowFolder = "Show in Explorer";
#else
    static constexpr const char* kShowFolder = "Show in File Manager";
#endif
    static void show_folder(Session& s, const std::string& name) {
        std::string error;
        const std::string full = document_folder(s, name, error);
        if (full.empty()) { s.log(core::Severity::Warning, "editor", error); return; }
        const RefusalWatch refusals;
        if (start_tool(s, ToolStart{"the system's default application", {}, ToolProgram::DefaultApp, {}, {full}}, error) == 0 && !refusals.shown(error)) s.log(core::Severity::Warning, "editor", error);
    }
    void fill_entity(Session& s, ui::Element& r, std::size_t index, const HierarchyFlatRow& row, const HierarchyHeadInfo& head) {
        const OpenDocument* d = s.document(head.document);
        if (d == nullptr || d->doc == nullptr) return;
        const scene::Entity* e = d->doc->find(row.id);
        if (e == nullptr) return;
        const std::string sid = row.id.str();
        const bool selected = row.active() && selected_.contains(row.id.value);
        const bool primary = row.active() && row.id == primary_;
        const bool prefab = e->prefab != nullptr;
        r.set_attribute("class", selected ? "jage-row jage-row--selected" : "jage-row");
        // an entity of another open scene makes its scene the active one first
        const auto activate = [&s, document = head.document] {
            if (s.active() != nullptr && s.active()->name == document) return;
            const Session::AtOnce now(s);  // what follows works in that scene
            (void)s.run("scene.activate", obj({{"name", Value(document)}}));
        };
        edit_.attach(s, r, {sid, head.document, row.has_children(), row.has_children() && !row.folded(), static_cast<float>(4 + static_cast<int>(row.depth) * 12 + 16)});
        // a greybox entity shows its CSG role: the combine, or the brush's operation
        std::string csg;
        if (e->components.contains("CsgCombine")) csg = "Combine";
        else if (const auto brush = e->components.find("CsgBrush"); brush != e->components.end()) {
            const Value* op = brush->second.find("operation");
            csg = op != nullptr && op->type() == core::json::Type::String ? op->as_string() : "Add";
        }
        Icon icon = prefab ? Icon::Prefab : Icon::Entity;
        if (csg == "Combine") icon = Icon::CsgCombine;
        else if (!csg.empty()) icon = csg == "Subtract" ? Icon::CsgSubtract : csg == "Intersect" ? Icon::CsgIntersect : Icon::CsgAdd;
        ui::Element& glyph = add_icon(r, icon, prefab ? "jage-row__icon jage-icon--prefab" : "jage-row__icon");
        if (!csg.empty() && csg != "Combine") glyph.set_attribute("tooltip", "CSG " + csg);
        if (row.active() && edit_.renaming() == sid) { edit_.build_name_field(s, r, e->name); return; }
        ui::Element& name = add_child(r, "Label", "", row.enabled() ? "jage-grow jage-row__name" : "jage-grow jage-row__name jage-row__name--disabled", e->name);
        if (row.ancestor()) name.add_class("jage-row__name--ancestor");
        if (prefab) name.add_class("jage-row--prefab");
        if (primary) name.add_class("jage-row--primary");
        // lock and eye: marks for editing alone (manual 14, "Hide and lock")
        const std::string key = row.active() ? sid : head.document + ":" + sid;
        const Mark locked = mark_of(s.edit_marks.locked, *d->doc, row.id);
        // neither set: shown on the row under the pointer and on a selected one
        constexpr const char* const* tone = kEyeTone;
        ui::Element& lock = add_icon_button(r, "lock-" + key, locked == Mark::None ? Icon::Unlock : Icon::Lock,
                                            locked == Mark::None ? "Lock against clicks in the Scene view" : locked == Mark::Own ? "Unlock" : "Locked with its parent", tone[static_cast<std::size_t>(locked)]);
        own_click(lock, [&s, id = row.id, activate, locked](ui::Element&) { activate(); set_locked(s, id, locked != Mark::Own); });
        const EyeState look = eye_of(s, *d->doc, row.id);
        ui::Element& eye = add_icon_button(r, "eye-" + key, look.open ? Icon::Eye : Icon::EyeOff, look.tooltip, tone[look.open ? 0 : look.inherited ? 2 : 1]);
        own_click(eye, [this, &s, id = row.id, activate](ui::Element&) { activate(); press_eye(s, id, sweep_.alt); });
        eye.on_pointer = [this, &s, index, click = eye.on_pointer](ui::Element& el, const ui::PointerEventRef& ev) {
            if (ev.kind == "down") sweep_ = {el.id(), index, index, ev.alt};  // the release carries no Alt
            else if (ev.kind == "move") sweep_eyes(s, el, ev.y);
            else if (sweep_.eye == el.id() && sweep_.to != sweep_.from) {
                if (ev.kind == "up") end_sweep(s); else show_sweep(s, el, sweep_.from);
                sweep_ = {};
                return;
            }
            const auto chosen = click;
            chosen(el, ev);
        };
    }
    // An eye that is pressed and dragged over other rows: at the release every row from the pressed one to the one under the pointer takes
    // the state a click gives the pressed one, in one step.
    struct EyeSweep { std::uint64_t eye = 0; std::size_t from = 0, to = 0; bool alt = false; };
    static constexpr const char* kEyeTone[] = {"jage-ghost jage-eye jage-eye--idle", "jage-ghost jage-eye jage-eye--off", "jage-ghost jage-eye jage-eye--inherited"};
    const scene::Entity* entity_at(Session& s, std::size_t index) const {
        if (index >= flat_.rows.size() || flat_.rows[index].head() || flat_.rows[index].doc_index >= flat_.heads.size()) return nullptr;
        const OpenDocument* d = s.document(flat_.heads[flat_.rows[index].doc_index].document);
        return d != nullptr && d->doc != nullptr ? d->doc->find(flat_.rows[index].id) : nullptr;
    }
    bool sweep_hides(Session& s) const { const scene::Entity* e = entity_at(s, sweep_.from); return e != nullptr && !s.edit_marks.hidden.contains(e->stable); }
    void sweep_eyes(Session& s, ui::Element& eye, float y) {
        const ui::Element* list = eye.document() != nullptr ? eye.document()->root().find("hierarchy-list") : nullptr;
        if (!kEyeHides || sweep_.eye != eye.id() || sweep_.alt || eye.parent() == nullptr || list == nullptr || flat_.rows.empty()) return;
        const ui::Rect& seen = list->box().world;
        const float rows = std::floor((std::clamp(y, seen.y, seen.y + std::max(0.0f, seen.height - 1)) - eye.parent()->box().world.y) / kRowHeight);
        show_sweep(s, eye, static_cast<std::size_t>(std::clamp(static_cast<double>(sweep_.from) + static_cast<double>(rows), 0.0, static_cast<double>(flat_.rows.size() - 1))));
    }
    // The rows a hiding sweep reaches through a parent take no mark of their own: a parent shown again shows them too.
    std::set<std::size_t> swept_with_parent(Session& s, std::size_t first, std::size_t last) const {
        std::set<std::size_t> out;
        std::set<std::pair<std::size_t, scene::LocalId>> above;
        for (std::size_t i = first; i <= last; ++i) {
            const scene::Entity* const row = entity_at(s, i);
            if (row == nullptr) continue;
            const std::size_t at = flat_.rows[i].doc_index;
            const scene::Document& doc = *s.document(flat_.heads[at].document)->doc;
            bool under = mark_of(s.edit_marks.hidden, doc, row->id) == Mark::Parent;
            for (const scene::Entity* e = row; !under && e != nullptr && e->parent.valid(); e = doc.find(e->parent)) under = above.contains({at, e->parent});
            if (under) out.insert(i);
            above.insert({at, row->id});
        }
        return out;
    }
    // The rows in sight show what the release will do; the marks change with it alone.
    void show_sweep(Session& s, ui::Element& eye, std::size_t to) {
        ui::Element* rows = find_rows_ancestor(eye);
        if (rows == nullptr || to == sweep_.to) return;
        const std::size_t first = std::min({sweep_.from, sweep_.to, to}), last = std::max({sweep_.from, sweep_.to, to});
        sweep_.to = to;
        const bool hides = sweep_hides(s);
        const std::size_t top = std::min(sweep_.from, to), bottom = std::max(sweep_.from, to);
        const std::set<std::size_t> with_parent = hides && to != sweep_.from ? swept_with_parent(s, top, bottom) : std::set<std::size_t>();
        for (std::size_t i = first; i <= last; ++i) {
            const scene::Entity* e = entity_at(s, i);
            if (e == nullptr) continue;
            const std::string id = flat_.rows[i].id.str(), document = flat_.heads[flat_.rows[i].doc_index].document;
            ui::Element* other = rows->find("eye-" + (flat_.rows[i].active() ? id : document + ":" + id));
            if (other == nullptr) continue;
            EyeState look = eye_of(s, *s.document(document)->doc, e->id);
            if (with_parent.contains(i)) look = {false, true};
            else if (to != sweep_.from && i >= top && i <= bottom && !look.inherited) look.open = !hides;
            set_icon(*other, look.open ? Icon::Eye : Icon::EyeOff);
            for (std::size_t t = 0; t < std::size(kEyeTone); ++t) other->toggle_class(std::string_view(kEyeTone[t]).substr(std::string_view(kEyeTone[t]).rfind(' ') + 1), t == (look.open ? 0u : look.inherited ? 2u : 1u));
        }
    }
    void end_sweep(Session& s) {
        const bool hides = sweep_hides(s);
        const std::size_t first = std::min(sweep_.from, sweep_.to), last = std::max(sweep_.from, sweep_.to);
        const std::set<std::size_t> with_parent = hides ? swept_with_parent(s, first, last) : std::set<std::size_t>();
        Array stables;
        for (std::size_t i = first; i <= last; ++i)
            if (const scene::Entity* e = entity_at(s, i); e != nullptr && e->stable != 0 && !with_parent.contains(i)) stables.emplace_back(scene::stable_ref_text(e->stable));
        if (!s.run("view.hide", obj({{"stables", Value(std::move(stables))}, {"on", Value(hides)}})).ok) dirty = true;
    }
    std::string head_;           // the scene head a click selected, empty for none
    DoubleClick head_clicks_;
    static constexpr float kRowHeight = 22;  // --row-h
    HierarchyFlatList flat_;     // compact flat list of heads and entities in display order
    std::vector<std::unordered_set<std::uint64_t>> collapsed_cache_;
    std::unordered_set<std::uint64_t> selected_;
    scene::LocalId primary_;
    std::vector<DocStamp> built_docs_;
    std::string built_world_, built_renaming_, built_prefab_name_, built_prefab_back_;
    bool built_prompt_ = false, built_playing_ = false, built_empty_ = false, built_prefab_ = false, built_world_unsaved_ = false;
    std::uint64_t reveals_seen_ = 0;  // of hierarchy.reveal
    scene::LocalId reveal_;      // what it asked for, until the list scrolled there
    std::string revealed_;       // the active scene and the primary the list scrolled to last
    std::string filter_;
    EyeSweep sweep_;
    HierarchyEdit edit_;
};

// ---- console and validation ---------------------------------------------------------
class ValidationPanel : public Panel {
    HeldRead<std::vector<scene::Issue>> references_;
    std::uint64_t refresh_ = 0;
public:
    std::string_view id() const noexcept override { return "validation"; }
    void build(Session& s, ui::Element& root) override {
        ui::Element& bar = add_child(root, "VisualElement", "", "jage-panelbar");
        ui::Element& run = add_icon_text_button(bar, "validation-run", Icon::Refresh, "Validate", "validate the active scene");
        run.on_click = [this](ui::Element&) { ++refresh_; dirty = true; };
        ui::Element& list = add_child(root, "ScrollView", "validation-list", "jage-grow");
        OpenDocument* d = s.active();
        if (d == nullptr) { add_child(list, "Label", "", "jage-hint", "No scene open"); return; }
        std::vector<scene::Issue> issues;
        d->doc->validate(issues);
        for (scene::Issue& i : scene::take_unknown_fields(issues)) issues.push_back(std::move(i));
        const auto turn = std::to_string(d->revision) + "/" + std::to_string(s.assets_revision()) + "/" + std::to_string(refresh_);
        const auto* refs = references_.now(s, d->name, turn, [doc = std::make_shared<scene::Document>(d->doc->copy()), root = s.resolved_root()] {
            scene::Project project;
            std::string error;
            std::vector<scene::Issue> result;
            if (project.open(root, error)) scene::ProjectChecks(project).validate(*doc, result);
            else result.push_back({{}, {}, {}, {}, {}, error});
            return result;
        }, [this] { dirty = true; });
        if (refs) issues.insert(issues.end(), refs->begin(), refs->end());
        else add_child(list, "Label", "", "jage-hint", "Checking project references");
        const auto checks = validator_issues(s);
        const auto show = [&](const scene::Issue& i, std::string_view source) {
            auto& row = add_child(list, "VisualElement", "", "jage-row jage-console--warning");
            add_child(row, "Label", "", "jage-grow jage-selectable", std::string(source) + " - " + i.text());
            if (!i.stable && i.entity.empty()) return;
            auto& select = add_child(row, "Button", "", "", "select");
            select.on_click = [&s, name = i.entity, stable = i.stable, scene = d->name](ui::Element&) {
                const auto* active = s.active();
                if (!active || active->name != scene) return;
                const auto& doc = *active->doc;
                const auto* entity = stable ? nullptr : doc.find_name(name);
                if (stable) for (const auto id : doc.all()) if (doc.find(id)->stable == stable) { entity = doc.find(id); break; }
                if (entity) (void)s.run("selection.set", ids_json({entity->id.str()}));
            };
        };
        for (const auto& i : issues) show(i, "schema");
        for (const auto& item : checks) show(item.issue, item.source);
        if (refs && issues.empty() && checks.empty()) add_child(list, "Label", "", "jage-hint", "scene valid");
    }
};

// ---- session ------------------------------------------------------------------
class SessionPanel : public Panel {
public:
    std::string_view id() const noexcept override { return "session"; }
    void build(Session& s, ui::Element& root) override {
        add_child(root, "Label", "", "jage-title", s.has_project() ? "Project " + s.project()->title() : "No project");
        if (s.has_project()) add_child(root, "Label", "", "jage-dim", s.project_folder());
        ui::Element& row = add_child(root, "VisualElement", "", "jage-toolbar");
        ui::Element& play = add_child(row, "Button", "session-play", "", s.playing() ? "Stop" : "Play");
        play.on_click = [&s](ui::Element&) { (void)s.run(s.playing() ? "play.stop" : "play.start"); };
        ui::Element& pause = add_child(row, "Button", "session-pause", "", s.paused() ? "Resume" : "Pause");
        pause.set_enabled(s.playing());
        pause.on_click = [&s](ui::Element&) { (void)s.run("play.pause"); };
        ui::Element& step = add_child(row, "Button", "session-step", "", "Step");
        step.set_enabled(s.playing());
        step.on_click = [&s](ui::Element&) { (void)s.run("play.step"); };
        if (s.playing()) add_child(root, "Label", "", "jage-hint", "playing, frame " + std::to_string(s.play_frames()) + ", " + std::to_string(s.play_discarded().size()) + " play-mode edits, " + std::to_string(s.play_kept()) + " values kept after Stop");
        if (const sim::Simulation* sim = s.simulation()) {
            // the time domain's clock (manual chapter 17): step, simulated UTC, rate, pace and scale, and the speed buttons
            const std::string scale = std::to_string(sim->scale_num()) + (sim->scale_den() == 1 ? std::string() : "/" + std::to_string(sim->scale_den()));
            add_child(root, "Label", "session-clock", "jage-dim",
                      "step " + std::to_string(sim->step()) + ", " + sim::format_utc(sim->now_ns()) + ", " + std::to_string(sim->clock().base_hz) + " Hz, " +
                          (sim->pace() == sim::Pace::Unbounded ? std::string("unbounded") : "real time x" + scale));
            ui::Element& speed = add_child(root, "VisualElement", "", "jage-toolbar");
            struct Speed { const char* name; const char* label; const char* scale; const char* pace; };
            for (const Speed& sp : {Speed{"session-speed-1", "1x", "1", "realtime"}, Speed{"session-speed-10", "10x", "10", "realtime"}, Speed{"session-speed-max", "Max", "1", "unbounded"}}) {
                ui::Element& button = add_child(speed, "Button", sp.name, "", sp.label);
                const std::string sc = sp.scale, pc = sp.pace;
                button.on_click = [&s, sc, pc](ui::Element&) { (void)s.run("sim.speed", obj({{"scale", Value(sc)}, {"pace", Value(pc)}})); };
            }
            ui::Element& run = add_child(root, "VisualElement", "", "jage-toolbar");
            if (sim::Replay* r = s.replay()) {
                add_child(root, "Label", "session-run", "jage-dim",
                          "playback step " + std::to_string(sim->step()) + " of " + std::to_string(r->first_step()) + " to " + std::to_string(r->last_step()) +
                              (r->diverged() ? ", diverged at step " + std::to_string(r->divergence().step) : ", identical so far") +
                              (r->differences().empty() ? std::string() : ", " + std::to_string(r->differences().size()) + " version differences"));
                const std::uint64_t first = r->first_step(), last = r->last_step();
                ui::Element& start = add_child(run, "Button", "session-run-start", "", "Seek start");
                start.on_click = [&s, first](ui::Element&) { (void)s.run("run.seek", obj({{"step", Value(static_cast<std::int64_t>(first))}})); };
                ui::Element& end = add_child(run, "Button", "session-run-end", "", "Seek end");
                end.on_click = [&s, last](ui::Element&) { (void)s.run("run.seek", obj({{"step", Value(static_cast<std::int64_t>(last))}})); };
            } else if (s.replay_waits() || s.recording_waits()) {
                add_child(root, "Label", "session-run", "jage-dim", s.replay_waits() ? "the playback begins once the game's code is in" : "the recording begins once the game's code is in");
            } else if (const sim::Recorder* rec = s.recorder()) {
                add_child(root, "Label", "session-run", "jage-dim",
                          "recording from step " + std::to_string(rec->first_step()) + ", " + std::to_string(rec->stats().steps) + " steps, inputs on " + std::to_string(rec->stats().input_steps));
                const std::string out = platform::join(platform::join(s.project_folder(), "cache"), "run");
                ui::Element& finish = add_child(run, "Button", "session-run-finish", "", "Finish recording");
                finish.on_click = [&s, out](ui::Element&) { (void)s.run("run.finish", obj({{"out", Value(out)}})); };
            } else {
                ui::Element& record = add_child(run, "Button", "session-run-record", "", "Record run");
                record.on_click = [&s](ui::Element&) { (void)s.run("run.record"); };
            }
        }
        if (geo::FloatingOrigin* origin = s.origin()) {
            // the floating origin (manual chapter 18): where float positions are measured from, and how often it moved
            const geo::WorldOrigin o = origin->state();
            char text[160];
            if (o.space == scene::WorldSpace::Flat) {
                std::snprintf(text, sizeof text, "origin %.1f, %.1f, %.1f m (flat), %llu shifts, shift at %.0f m", o.ecef.x, o.ecef.y, o.ecef.z,
                              static_cast<unsigned long long>(o.shifts), o.shift_distance);
            } else {
                const core::geo::Geodetic at = core::geo::to_geodetic(o.ecef);
                std::snprintf(text, sizeof text, "origin %.6f, %.6f, %.1f m, %llu shifts, shift at %.0f m", at.lat, at.lon, at.height,
                              static_cast<unsigned long long>(o.shifts), o.shift_distance);
            }
            add_child(root, "Label", "session-origin", "jage-dim", text);
        }
        ui::Element& autosave = add_child(root, "Toggle", "session-autosave", "", "Autosave");
        autosave.set_checked(s.autosave_enabled);
        autosave.on_change = [&s](ui::Element& e) { if (!s.run("prefs.set", obj({{"key", Value("general.autosave_enabled")}, {"value", Value(e.checked())}})).ok) e.set_checked(s.autosave_enabled); };
        ui::Element& record = add_child(root, "Toggle", "session-record", "", "Record command log");
        record.set_checked(!s.command_log().empty());
        record.on_change = [this, &s](ui::Element& e) {
            std::string file, error;
            const CommandResult r = e.checked() && !s.cache_file("session.log", file, error) ? CommandResult::fail(error) : s.run("session.log", obj({{"file", Value(file)}}));
            if (!r.ok) e.set_checked(false);
            record_error_ = r.ok ? std::string() : r.error;
            dirty = true;
        };
        if (!record_error_.empty()) add_child(root, "Label", "session-record-error", "jage-console--error", record_error_);
        for (const auto& d : s.documents()) { ui::Element& r = add_child(root, "VisualElement", "", "jage-row"); r.set_picking(true); const std::string name = d->name; r.on_click = [&s, name](ui::Element&) { (void)s.run("scene.activate", obj({{"name", Value(name)}})); }; add_child(r, "Label", "", d->name == (s.active() ? s.active()->name : "") ? "jage-grow jage-row--primary" : "jage-grow", d->name + (d->dirty ? " *" : "")); ui::Element& close = add_child(r, "Button", "", "", "close"); close.on_click = [&s, name](ui::Element&) { (void)s.run("scene.close", obj({{"name", Value(name)}})); }; }
        add_child(root, "Label", "", "jage-dim", std::to_string(s.edit_count()) + " edits this session");
    }
private:
    std::string record_error_;  // why the last Record toggle was refused
};
}  // namespace

ui::Element& add_child(ui::Element& parent JAGE_LIFETIMEBOUND, std::string_view type, std::string_view name, std::string_view classes, std::string_view text) {
    ui::Element& e = parent.add(ui::make_element(type));
    if (!name.empty()) e.set_name(name);
    if (!classes.empty()) e.set_attribute("class", classes);
    if (!text.empty()) e.set_text(text);
    return e;
}
void add_card_notice(Session& s, ui::Element& card, std::string_view id, std::string_view sentence, const NoticeButton& button) {
    ui::Element& row = add_child(card, "VisualElement", id, "jage-row");
    add_child(row, "Label", "", "jage-grow jage-console--warning", sentence);
    ui::Element& cure = add_child(row, "Button", button.id, "jage-row__button", button.text);
    cure.set_enabled(button.on);
    cure.set_attribute("tooltip", button.tooltip);
    cure.on_click = [&s, command = std::string(button.command), params = button.params](ui::Element&) { (void)s.run(command, params); };
}
std::string severity_name(core::Severity s) { switch (s) { case core::Severity::Trace: return "trace"; case core::Severity::Info: return "info"; case core::Severity::Warning: return "warning"; case core::Severity::Error: return "error"; default: return "fatal"; } }

std::unique_ptr<Panel> make_core_panel(std::string_view id) {
    if (id == "hierarchy") return std::make_unique<HierarchyPanel>();
    if (id == "console") return make_console_panel();
    if (id == "validation") return std::make_unique<ValidationPanel>();
    if (id == "session") return std::make_unique<SessionPanel>();
    return nullptr;
}

}  // namespace jage::editor
