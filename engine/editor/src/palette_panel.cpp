// The command palette and the picker of a command's parameter: a field over a list, centred over the layout.
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "jage/editor/commands.hpp"
#include "jage/editor/menus.hpp"
#include "editor_code.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/editor/tour.hpp"
#include "jage/scene/project.hpp"
#include "jage/schema/schema.hpp"
#include "jage/vfx/vfx.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Value;

struct OverlayRow {
    int score = 0;
    std::string name, title, detail, shortcut, refusal;  // refusal: why the row does not run
    std::string command;
    Value params = Value(Object{});
};

// The rows under the field: the arrows light one, Enter or a click chooses it.
class OverlayPanel : public Panel {
public:
    bool key(Session& s, platform::Key k) override {
        if (k == platform::Key::Enter || k == platform::Key::KpEnter) { submit(s); return true; }
        if (rows_.empty() || (k != platform::Key::Down && k != platform::Key::Up && k != platform::Key::PageDown && k != platform::Key::PageUp)) return false;
        const std::size_t n = rows_.size(), by = k == platform::Key::Down || k == platform::Key::Up ? 1 : 10;
        const bool down = k == platform::Key::Down || k == platform::Key::PageDown;
        if (by == 1) light(down ? (lit_ + 1) % n : (lit_ + n - 1) % n);
        else light(down ? std::min(lit_ + by, n - 1) : lit_ - std::min(lit_, by));
        if (state.type() != core::json::Type::Object) state = Value(Object{});
        state.set("chosen", Value(row_text(rows_[lit_])));
        return true;
    }

protected:
    virtual std::vector<OverlayRow> find(Session& s, const std::string& query) = 0;
    virtual void submit(Session& s) { if (lit_ < rows_.size()) pick(s, rows_[lit_]); }
    virtual void pick(Session& s, const OverlayRow& row) {
        if (!row.refusal.empty()) return;
        const OverlayRow chosen = row;  // the choice may end the list that holds it
        if (choose) choose(chosen.command, chosen.params); else (void)s.run(chosen.command, person_params(chosen.command, chosen.params));
    }
    [[nodiscard]] std::string state_text(std::string_view name) const {
        const Value* v = state.find(name);
        return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string();
    }
    [[nodiscard]] std::string query() const { return state_text("query"); }
    ui::Element& field(Session& s, ui::Element& root, std::string_view name, std::string_view hint) {
        ui::Element& f = add_child(root, "TextField", name, "jage-overlay__field");
        f.set_attribute("placeholder", hint);
        f.set_text(query());
        // only the list follows the typed text: the field keeps its focus and caret
        f.on_text_changed = [this, &s](ui::Element& e) {
            if (state.type() != core::json::Type::Object) state = Value(Object{});
            state.set("query", Value(e.text()));
            lit_ = 0;
            if (list_ != nullptr) list_->box().scroll_y = 0;
            reveal_ = true;
            fill(s);
        };
        return f;
    }
    void list(Session& s, ui::Element& root, std::string_view name) {
        list_ = &add_child(root, "ScrollView", name, "jage-overlay__list jage-grow");
        lit_ = 0;  // the panel outlives an opening, its state does not
        fill(s);
    }
    void fill(Session& s) {
        if (list_ == nullptr) return;
        if (ui::Document* doc = list_->document()) doc->release(&list_->content_container());
        list_->clear_children();
        rows_ = find(s, query());
        // a row chosen with the arrow keys stays lit while it is found
        if (const std::string chosen = state_text("chosen"); !chosen.empty()) {
            const auto row = std::ranges::find_if(rows_, [&](const OverlayRow& r) { return row_text(r) == chosen; });
            if (row != rows_.end()) lit_ = static_cast<std::size_t>(row - rows_.begin());
            else state.set("chosen", Value(std::string()));
        }
        lit_ = rows_.empty() ? 0 : std::min(lit_, rows_.size() - 1);
        for (std::size_t i = 0; i < rows_.size(); ++i) {
            const OverlayRow& h = rows_[i];
            ui::Element& r = add_child(*list_, "VisualElement", h.name, i == lit_ ? "jage-row jage-row--selected" : "jage-row");
            r.set_picking(true);
            r.on_click = [this, &s, i](ui::Element&) { if (i < rows_.size()) pick(s, rows_[i]); };
            // the new rows have their boxes after the layout only
            if (i == lit_) r.on_geometry_changed = [this](ui::Element&, const ui::Rect&, const ui::Rect&) { if (std::exchange(reveal_, false)) lit_into_view(); };
            add_child(r, "Label", "", "jage-grow", h.title);
            add_child(r, "Label", "", "jage-dim", h.detail);
            add_child(r, "Label", "", "jage-shortcut", h.shortcut);
            if (!h.refusal.empty()) { r.set_enabled(false); r.set_attribute("tooltip", h.refusal); }
        }
        if (rows_.empty()) add_child(*list_, "Label", "", "jage-hint", "nothing matches");
    }
    ui::Element* list_ = nullptr;
    std::vector<OverlayRow> rows_;
    std::size_t lit_ = 0;
    bool reveal_ = false;  // the typed text decided on the lit row: it comes into view

private:
    static std::string row_text(const OverlayRow& r) { return r.command + "|" + r.title + "|" + core::json::write(r.params); }
    void light(std::size_t row) {
        if (list_ == nullptr) return;
        ui::Element& content = list_->content_container();
        if (ui::Element* e = content.child(lit_)) e->remove_class("jage-row--selected");
        lit_ = row;
        ui::Element* e = content.child(row);
        if (e == nullptr) return;
        e->add_class("jage-row--selected");
        lit_into_view();
    }
    void lit_into_view() {
        const ui::Element* const e = list_->content_container().child(lit_);
        if (e == nullptr) return;
        const ui::Rect r = e->box().world, v = list_->box().world;
        ui::Document* doc = list_->document();
        if (doc == nullptr) return;
        if (r.y < v.y) doc->scroll_by(*list_, r.y - v.y);
        else if (r.y + r.height > v.y + v.height) doc->scroll_by(*list_, r.y + r.height - v.y - v.height);
    }
};

class PalettePanel : public OverlayPanel {
public:
    std::string_view id() const noexcept override { return "palette"; }
    void build(Session& s, ui::Element& root) override {
        (void)field(s, root, "palette-search", "type a command");
        list(s, root, "palette-list");
    }

protected:
    std::vector<OverlayRow> find(Session& s, const std::string& query) override {
        std::vector<OverlayRow> rows;
        for (const PaletteHit& h : palette_search(s, query, static_cast<std::size_t>(-1))) {
            const CommandAsk* ask = command_ask(s, h.command->name);
            // a parameter nobody can be asked for is an agent's or a script's
            if (!h.command->extension && std::any_of(h.command->params.begin(), h.command->params.end(), [&](const CommandParam& p) { return p.required && (ask == nullptr || p.name != ask->param); }) && h.command->name != "prefab.instantiate") continue;
            OverlayRow r;
            r.score = h.score;
            r.title = std::string(h.command->title);
            if (ask != nullptr && !r.title.ends_with("...")) r.title += "...";
            r.detail = std::string(h.command->category);
            r.shortcut = shortcut_label(command_shortcut(s, h.command->name));
            r.command = std::string(h.command->name);
            r.name = "palette-command-" + r.command;
            rows.push_back(std::move(r));
        }
        for (const HelpEntry& e : help_menu_entries())
            if (const int score = palette_score(query, e.title, "help.manual", "Help"); score >= 0)
                rows.push_back(OverlayRow{score, {}, std::string(e.title), "Help", {}, {}, "help.manual", e.guide.empty() ? Value(Object{{"chapter", Value(e.chapter)}}) : Value(Object{{"guide", Value(std::string(e.guide))}})});
        for (const PanelInfo& p : panel_infos())
            if (const int score = p.overlay ? -1 : palette_score(query, p.title, p.id, "Window"); score >= 0)
                rows.push_back(OverlayRow{score, "palette-panel-" + std::string(p.id), std::string(p.title), "Window", shortcut_label(p.shortcut), {}, "window.show", Value(Object{{"panel", Value(std::string(p.id))}})});
        for (const auto& [id, w] : editor_code(s).windows)
            if (const int score = palette_score(query, w.title, id, "Window"); score >= 0)
                rows.push_back(OverlayRow{score, "palette-panel-" + id, w.title, "Window", {}, {}, "window.show", Value(Object{{"panel", Value(id)}})});
        for (const DrawModeInfo& m : scene_draw_modes())
            if (const int score = palette_score(query, "Draw Mode: " + std::string(m.title), m.id, "View"); score >= 0)
                rows.push_back(OverlayRow{score, "palette-draw-mode-" + std::string(m.id), "Draw Mode: " + std::string(m.title), "View", {}, {}, "view.draw_mode", Value(Object{{"mode", Value(std::string(m.id))}})});
        for (const scripting::ToolInfo& t : s.project_tools)
            if (const int score = palette_score(query, t.name, t.method, "Tools"); score >= 0)
                rows.push_back(OverlayRow{score, "palette-tool-" + t.name, t.name, "Tools", {}, {}, "tools.run", Value(Object{{"name", Value(t.name)}})});
        // the empty field: what was chosen last stands first
        if (query.empty()) {
            for (std::size_t i = 0; i < s.recent_commands.size(); ++i) {
                const Value* command = s.recent_commands[i].find("command");
                const Value* params = s.recent_commands[i].find("params");
                if (command == nullptr || params == nullptr) continue;
                const std::string text = core::json::write(*params);
                const int first = kPaletteCategory - static_cast<int>(i) - 1;
                const auto row = std::ranges::find_if(rows, [&](const OverlayRow& r) { return r.command == command->as_string() && core::json::write(r.params) == text; });
                if (row != rows.end()) { row->score = first; continue; }
                const EditorCommand* c = find_editor_command(s, command->as_string());
                if (c == nullptr) continue;
                OverlayRow r;  // a row of a menu with its parameters: Create Object, cube
                r.score = first;
                r.title = std::string(c->title);
                for (const auto& [key, value] : params->as_object()) if (value.type() == core::json::Type::String) r.title += (r.title == c->title ? ": " : ", ") + value.as_string();
                r.detail = std::string(c->category);
                r.command = command->as_string();
                r.name = "palette-recent-" + std::to_string(i);
                r.params = *params;
                rows.push_back(std::move(r));
            }
        }
        std::stable_sort(rows.begin(), rows.end(), [](const OverlayRow& a, const OverlayRow& b) { return a.score != b.score ? a.score > b.score : a.title < b.title; });
        // a category lists all of it, a typed query its best thirty
        std::size_t keep = 30;
        while (keep < rows.size() && rows[keep].score >= kPaletteCategory) ++keep;
        if (rows.size() > keep) rows.resize(keep);
        for (OverlayRow& r : rows) if (const EditorCommand* c = find_editor_command(s, r.command)) r.refusal = command_refusal(s, *c);
        return rows;
    }
};

// Asks for the parameter of the command in state "command": typed, or chosen from the project's candidates.
class PickerPanel : public OverlayPanel {
public:
    std::string_view id() const noexcept override { return "picker"; }
    void build(Session& s, ui::Element& root) override {
        const EditorCommand* c = find_editor_command(s, text("command"));
        const CommandAsk* ask = command_ask(s, text("command"), given());
        error_ = nullptr;
        list_ = nullptr;
        rows_.clear();
        if (c == nullptr || ask == nullptr) {
            add_child(root, "Label", "picker-error", "jage-palette-error", "Command changed. Choose it again in the palette.");
            return;
        }
        add_child(root, "Label", "picker-title", "jage-overlay__title", c->title);
        (void)field(s, root, "picker-field", ask->hint);
        if (ask->kind == AskKind::List) { list(s, root, "picker-list"); return; }
        error_ = &add_child(root, "Label", "picker-error", "jage-palette-error", text("error"));
    }

protected:
    void submit(Session& s) override {
        const CommandAsk* ask = command_ask(s, text("command"), given());
        if (ask == nullptr) return;
        if (ask->kind == AskKind::List) { OverlayPanel::submit(s); return; }
        Value params = given();
        const auto* c = find_editor_command(s, ask->command);
        if (c && c->extension) {
            const auto param = std::ranges::find(c->params, ask->param, &CommandParam::name);
            if (param == c->params.end()) return;
            Value value = param->type == "string" ? Value(query()) : typed_argument(query());
            const double n = value.as_double();
            if ((param->type == "bool" && value.type() != core::json::Type::Bool) ||
                (param->type == "number" && (!value.is_number() || (param->single_precision && std::abs(n) > static_cast<double>(std::numeric_limits<float>::max())))) ||
                (param->type == "integer" && (!value.is_number() || n != std::trunc(n) || n < -2147483648.0 || n > 2147483647.0))) {
                if (error_) error_->set_text("Enter " + std::string(ask->hint));
                return;
            }
            params.set(std::string(ask->param), std::move(value));
            if (choose) { choose(ask->command, params); return; }
        } else params.set(std::string(ask->param), Value(query()));
        const CommandResult r = s.run(ask->command, params);
        if (r.ok) { if (choose) choose({}, Value(Object{})); return; }
        state.set("error", Value(r.error));
        if (error_ != nullptr) error_->set_text(r.error);
    }
    std::vector<OverlayRow> find(Session& s, const std::string& query) override {
        const std::string command = text("command");
        const CommandAsk* ask = command_ask(s, command, given());
        std::vector<OverlayRow> rows;
        if (ask == nullptr) return rows;
        const auto add = [&](const std::string& value, const std::string& title, std::string detail = {}, Value params = Value(Object{})) {
            const int score = palette_score(query, title, value, {});
            if (score < 0) return;
            if (params.find(ask->param) == nullptr) params.set(std::string(ask->param), Value(value));
            const Value kept = given();
            for (const auto& [key, v] : kept.as_object()) if (params.find(key) == nullptr) params.set(key, v);
            rows.push_back(OverlayRow{score, "picker-item-" + value, title, std::move(detail), {}, {}, command, std::move(params)});
        };
        if (command == "scene.open" || command == "play.scene" || command == "world.open") {
            for (const SceneChoice& c : scene_choices(s)) if (c.world == (command == "world.open")) add(c.name, c.name, c.open ? "open" : "");
        } else if (command == "asset.document.delete" && s.has_project()) {
            for (const scene::DocumentEntry& e : s.project()->documents()) if (e.kind != "world") add(e.path, e.name, e.kind);
        } else if (command == "window.show") {
            for (const PanelInfo& p : panel_infos()) if (!p.overlay) add(std::string(p.id), std::string(p.title));
            for (const auto& [id, w] : editor_code(s).windows) add(id, w.title);
        } else if (command == "window.dock") {
            // any panel docks; it goes beside one that is open
            const bool beside = ask->param == std::string_view("beside");
            if (s.sync_layout_hook) s.sync_layout_hook();
            DockLayout open(s);
            if (!s.layout.is_null()) (void)open.from_json(s.layout);
            const Value kept = given();
            const Value* const moved = kept.find("panel");
            const auto offer = [&](const PanelInfo& p) {
                if (!p.overlay && (!beside || (open.contains(p.id) && (moved == nullptr || moved->as_string() != p.id)))) add(std::string(p.id), std::string(p.title));
            };
            for (const PanelInfo& p : panel_infos()) offer(p);
            for (const PanelInfo* p : window_panel_infos()) offer(*p);
            for (const auto& [id, w] : editor_code(s).windows) offer(w.info);
        } else if (command == "layout.load") {
            add("Default", "Default", s.active_layout == "Default" ? "active" : "");
            for (const std::string& n : saved_layout_names()) add(n, n, s.active_layout == n ? "active" : "");
        } else if (command == "shortcuts.use") {
            const std::string_view in_use = key_set_in_use(s);
            add(std::string(kEditorKeySet), "Editor", in_use == kEditorKeySet ? "active" : "");
            for (const KeySet& k : key_set_registry.all()) add(std::string(k.id), std::string(k.title), in_use == k.id ? "active" : "");
        } else if (command == "view.draw_mode") {
            for (const DrawModeInfo& m : scene_draw_modes()) add(std::string(m.id), std::string(m.title), std::string(m.group));
        } else if (command == "vfx.add") {
            for (const std::string& e : vfx::builtin_effects()) add(e, e);
        } else if (command == "script.new") {
            for (const ScriptKind& k : script_kinds(s.cpp_scripts)) add(std::string(k.id), std::string(k.title));
        } else if ((command == "prefab.instantiate" || command == "prefab.open" || command == "prefab.replace" || command == "prefab.variant.new") && s.has_project()) {
            std::string owner_path;
            if ((command == "prefab.instantiate" || command == "prefab.replace") && s.active() != nullptr && s.active()->doc->is_prefab()) {
                if (const scene::DocumentEntry* owner = s.project()->document(s.active()->name)) owner_path = owner->path;
            }
            std::vector<std::string> unread;  // their rows stand until a job has read them: the command itself refuses a cycle
            for (const scene::DocumentEntry& e : s.project()->documents()) {
                if (e.kind != "prefab") continue;
                if (!owner_path.empty()) {
                    std::string chain;
                    if (s.in_window() && s.document(e.name) == nullptr && !s.held_prefabs().knows(e.path)) unread.push_back(e.path);
                    else if (prefab_would_cycle(s, owner_path, e.path, chain)) continue;
                }
                if (command == "prefab.instantiate") add(e.path, e.name, {}, Value(Object{{"name", Value(e.name.substr(e.name.find_last_of('/') + 1))}, {"path", Value(e.path)}}));
                else add(e.path, e.name);
            }
            if (!unread.empty()) s.read_prefabs_ahead(unread);
        } else if (command == "component.add") {
            const OpenDocument* d = s.active();
            const scene::Entity* e = d != nullptr ? d->doc->find(s.primary()) : nullptr;
            for (const schema::Type* t : schema::types())
                if (t->is_component && !t->internal && (e == nullptr || !e->components.contains(std::string(t->name)))) add(std::string(t->name), std::string(t->name));
        }
        std::stable_sort(rows.begin(), rows.end(), [](const OverlayRow& a, const OverlayRow& b) { return a.score != b.score ? a.score > b.score : a.title < b.title; });
        return rows;
    }

private:
    [[nodiscard]] std::string text(std::string_view key) const { return state_text(key); }
    // the parameters the command was chosen with
    [[nodiscard]] Value given() const {
        const Value* v = state.find("params");
        return v != nullptr && v->type() == core::json::Type::Object ? *v : Value(Object{});
    }
    ui::Element* error_ = nullptr;
};
}  // namespace

std::unique_ptr<Panel> make_overlay_panel(std::string_view id) {
    if (id == "palette") return std::make_unique<PalettePanel>();
    if (id == "picker") return std::make_unique<PickerPanel>();
    return nullptr;
}

}  // namespace jage::editor
