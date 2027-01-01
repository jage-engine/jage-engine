// Preferences panel: General, Scene View, Colours, Pen, External Tools and interactive Keys shortcut editor.
#include "jage/editor/preferences.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_questions.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/panels.hpp"
#include "jage/platform/file.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/choices.hpp"
#include "pen_page.hpp"

namespace jage::editor {
namespace {

using core::json::Object;
using core::json::Value;

Value obj(std::initializer_list<std::pair<const char*, Value>> fields) {
    Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return Value(std::move(o));
}

std::string fmt_num(float v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%g", static_cast<double>(v));
    return buf;
}

void set_pref_ui(Session& s, std::string_view key, Value val) {
    PreferencesUiState& ui = preferences_ui_state(s);
    const CommandResult r = s.run("prefs.set", obj({{"key", Value(std::string(key))}, {"value", std::move(val)}}));
    if (!r.ok) {
        ui.conflict_message = r.error;
        ui.status_message.clear();
    } else {
        ui.conflict_message.clear();
    }
}

// The answer of a change that is no command's: the page says why it was not taken, and shows again what is set.
void show_outcome(Session& s, bool done, const std::string& error) {
    PreferencesUiState& ui = preferences_ui_state(s);
    ui.conflict_message = done ? std::string() : error;
    if (!done) {
        ui.status_message.clear();
        s.log(core::Severity::Warning, "script", error);  // the lists of other panels show no message
    }
    s.touch("tool");
}

void choose_program(Session& s, std::string_view program) {
    std::string error;
    const bool done = choose_own_editor(s, program, error);
    show_outcome(s, done, error);
}

void ask_program(Session& s) {
    platform::FileDialogDesc desc;
    desc.title = "Choose the Program Scripts Open In";
    const std::string folder(platform::parent_path(user_preferences(s).own_editor.program));
#if defined(_WIN32)
    static constexpr platform::FileFilter kPrograms[] = {{"Programs", "exe"}};
    desc.filters = kPrograms;
#endif
    desc.directory = folder;
    ask_files(s, platform::FileDialogKind::Open, desc, [](Session& to, const std::vector<std::string>& paths) {
        if (!paths.empty()) choose_program(to, paths.front());
    });
}

ui::Element& add_section(ui::Element& parent, std::string_view title, std::string_view badge = {}) {
    ui::Element& head = add_child(parent, "VisualElement", "", "jage-prefs__sec-head");
    add_child(head, "Label", "", "jage-prefs__sec-title", title);
    if (!badge.empty()) {
        add_child(head, "Label", "", "jage-prefs__badge", badge);
    }
    return add_child(parent, "VisualElement", "", "jage-prefs__section");
}

ui::Element& add_row(ui::Element& section, std::string_view label, std::string_view note = {}) {
    ui::Element& row = add_child(section, "VisualElement", "", "jage-prefs__row");
    ui::Element& left = add_child(row, "VisualElement", "", "jage-prefs__row-label");
    add_child(left, "Label", "", "jage-prefs__label", label);
    if (!note.empty()) add_child(left, "Label", "", "jage-meta", note);
    return add_child(row, "VisualElement", "", "jage-prefs__row-ctl");
}

void add_toggle_row(Session& s, ui::Element& section, std::string_view name, std::string_view label, std::string_view pref_key, bool current, bool enabled = true, std::string_view note = {}) {
    ui::Element& ctl = add_row(section, label, note);
    ui::Element& t = add_child(ctl, "Toggle", name, "jage-toggle");
    t.set_checked(current);
    t.set_enabled(enabled);
    const std::string key(pref_key);
    t.on_change = [&s, key](ui::Element& e) { set_pref_ui(s, key, Value(e.checked())); };
}

void add_number_row(Session& s, ui::Element& section, std::string_view name, std::string_view label, std::string_view pref_key, float current, std::string_view note = {}) {
    ui::Element& ctl = add_row(section, label, note);
    const std::string before = fmt_num(current);
    ui::Element& field = add_child(ctl, "TextField", name, "jage-prefs__num", before);
    const std::string key(pref_key);
    field.on_change = [&s, key, before](ui::Element& e) {
        char* end = nullptr;
        const double parsed = std::strtod(e.text().c_str(), &end);
        if (end == e.text().c_str()) { e.set_text(before); return; }
        set_pref_ui(s, key, Value(parsed));
    };
}

void add_text_row(Session& s, ui::Element& section, std::string_view name, std::string_view label, std::string_view pref_key, std::string_view current, std::string_view placeholder, std::string_view note = {}) {
    ui::Element& ctl = add_row(section, label, note);
    ui::Element& field = add_child(ctl, "TextField", name, "jage-prefs__text", current);
    field.set_attribute("placeholder", placeholder);
    const std::string key(pref_key);
    field.on_change = [&s, key](ui::Element& e) { set_pref_ui(s, key, Value(e.text())); };
}

void add_colour_row(Session& s, ui::Element& section, std::string_view name, std::string_view label, std::string_view pref_key, const std::array<float, 3>& rgb) {
    ui::Element& ctl = add_row(section, label);
    ui::Element& swatch = add_child(ctl, "Canvas", std::string(name) + "-swatch", "jage-prefs__swatch");
    swatch.on_paint = [rgb](ui::Element&, ui::DrawList& out, const ui::Rect& r) {
        const float rad[4] = {3, 3, 3, 3};
        const float bw[4] = {1, 1, 1, 1};
        out.rect(r, ui::Color::rgba(rgb[0], rgb[1], rgb[2], 1.0f), rad);
        out.border(r, ui::Color::rgba(0.85f, 0.88f, 0.92f, 0.35f), bw, rad);
    };
    const std::string hex = color_to_hex(rgb);
    ui::Element& field = add_child(ctl, "TextField", name, "jage-prefs__hex", hex);
    const std::string key(pref_key);
    field.on_change = [&s, key, hex](ui::Element& e) {
        std::array<float, 3> parsed{};
        if (!parse_hex_color_rgb(e.text(), parsed)) { e.set_text(hex); return; }
        set_pref_ui(s, key, Value(e.text()));
    };
}

class PreferencesPanel final : public Panel {
public:
    std::string_view id() const noexcept override { return "preferences"; }

    // What the page shows of the session: nothing is made anew while it stays, and the list of keys takes a change of its rows alone.
    bool follow(Session& s, ui::Element& root) override {
        if (preferences_ui_state(s).pen_draws) return true;
        const Shown now = shown(s);
        ui::Element* const list = root.find("prefs-keys-list");
        if (now.page != "keys" || list == nullptr) return now == built_;
        if (now.text != built_.text || now.listening != built_.listening) return false;
        if (now == built_) return true;
        list_keys(s, root, *list);
        built_ = now;
        return true;
    }

    void build(Session& s, ui::Element& root) override {
        const UserPreferences& p = user_preferences(s);
        PreferencesUiState& ui = preferences_ui_state(s);
        built_ = shown(s);
        preferences_ui_state(s).pen_draws = false;

        ui::Element& wrap = add_child(root, "VisualElement", "prefs-root", "jage-prefs");

        // Left navigation sidebar.
        ui::Element& nav = add_child(wrap, "VisualElement", "prefs-nav", "jage-prefs__nav");
        add_child(nav, "Label", "prefs-nav-title", "jage-prefs__nav-title", "Preferences");
        struct PageEntry { const char* id; const char* title; };
        constexpr PageEntry kPages[] = {
            {"general", "General"},
            {"scene", "Scene View"},
            {"colours", "Colours"},
            {"pen", "Pen"},
            {"tools", "External Tools"},
            {"keys", "Keys"},
        };
        for (const PageEntry& pg : kPages) {
            const bool active = ui.active_page == pg.id;
            ui::Element& btn = add_child(nav, "Button", std::string("prefs-tab-") + pg.id,
                                         active ? "jage-prefs__tab jage-prefs__tab--active" : "jage-prefs__tab", pg.title);
            const std::string pid(pg.id);
            btn.on_click = [&s, pid](ui::Element&) {
                PreferencesUiState& st = preferences_ui_state(s);
                st.active_page = pid;
                st.rebinding_command.clear();
                st.key_filter_listening = false;
                st.conflict_message.clear();
                st.status_message.clear();
                s.touch("tool");
            };
        }
        add_child(nav, "VisualElement", "", "jage-grow");
        add_child(nav, "Label", "prefs-scope-hint", "jage-meta jage-prefs__hint", "Stored per user");

        // Right page container.
        ui::Element& body = add_child(wrap, "VisualElement", "prefs-body", "jage-prefs__body");
        const char* page_title = "General";
        const char* page_sub = "Per-user settings apply across projects; project-scoped items are marked.";
        if (ui.active_page == "scene") { page_title = "Scene View"; page_sub = "Fly camera and snapping defaults."; }
        else if (ui.active_page == "colours") { page_title = "Colours"; page_sub = "Selection outline, transform gizmo axes and Scene view grid."; }
        else if (ui.active_page == "pen") { page_title = "Pen"; page_sub = "How hard a brush presses for how hard the pen does."; }
        else if (ui.active_page == "tools") { page_title = "External Tools"; page_sub = "The code editor scripts open in, and Blender."; }
        else if (ui.active_page == "keys") { page_title = "Keyboard Shortcuts"; page_sub = "Click any shortcut to rebind, for the mouse press the button; Escape cancels, Backspace clears."; }

        ui::Element& head = add_child(body, "VisualElement", "prefs-header", "jage-prefs__header");
        ui::Element& titles = add_child(head, "VisualElement", "", "jage-grow");
        add_child(titles, "Label", "prefs-page-title", "jage-title", page_title);
        add_child(titles, "Label", "prefs-page-sub", "jage-meta", page_sub);

        if (!ui.conflict_message.empty()) {
            add_child(body, "Label", "prefs-conflict", "jage-prefs__conflict", ui.conflict_message);
        } else if (!ui.status_message.empty()) {
            add_child(body, "Label", "prefs-status", "jage-prefs__notice", ui.status_message);
        }

        if (ui.active_page == "keys") { build_keys(s, body, ui); return; }
        ui::Element& scroll = add_child(body, "ScrollView", "prefs-scroll", "jage-prefs__scroll jage-grow");
        if (ui.active_page == "general") build_general(s, scroll, p);
        else if (ui.active_page == "scene") build_scene(s, scroll, p);
        else if (ui.active_page == "colours") build_colours(s, scroll, p);
        else if (ui.active_page == "pen") build_pen_page(s, scroll);
        else build_tools(s, scroll, p);
    }

private:
    static constexpr float kKeyRowHeight = 40;  // two lines of text

    struct Shown {
        std::string page, text;  // text: the message and the key the list is held to, in the page's head
        std::string search, rebinding;
        std::uint64_t revision = 0;
        bool listening = false, project = false, focus_on_play = false;
        bool operator==(const Shown&) const = default;
    };
    static Shown shown(Session& s) {
        const PreferencesUiState& ui = preferences_ui_state(s);
        return {ui.active_page, ui.conflict_message + "\n" + ui.status_message + "\n" + ui.key_filter_shortcut + "\n" + ui.key_place + "\n" + std::string(key_set_in_use(s)) + (ui.active_page == "pen" ? "\n" + ui.pen_shown + "\n" + std::to_string(platform::pen_tablets().size()) : ""), ui.key_search, key_id(ui.rebinding_place, ui.rebinding_command),
                user_preferences_revision(s), ui.key_filter_listening, s.has_project(), game_view(s).focus_on_play()};
    }

    static void build_general(Session& s, ui::Element& into, const UserPreferences& p) {
        ui::Element& saving = add_section(into, "Autosave", "User");
        add_toggle_row(s, saving, "prefs-autosave-enabled", "Enable autosave", "general.autosave_enabled", p.autosave_enabled, true, "Writes recovery copies of unsaved documents after a quiet pause");
        add_number_row(s, saving, "prefs-autosave-interval", "Autosave interval (seconds)", "general.autosave_interval", p.autosave_interval, "1 to 600 seconds");

        ui::Element& play = add_section(into, "Play Mode", "Project");
        const bool has_proj = s.has_project();
        const bool focus_play = game_view(s).focus_on_play();
        add_toggle_row(s, play, "prefs-focus-on-play", "Focus Game View on Play", "general.focus_on_play", focus_play, has_proj,
                       has_proj ? "Stored in this project's preferences" : "Open a project to edit per-project preferences");

    }

    static void build_scene(Session& s, ui::Element& into, const UserPreferences& p) {
        ui::Element& fly = add_section(into, "Fly Camera", "User");
        add_number_row(s, fly, "prefs-fly-speed", "Default fly speed (m/s)", "scene_view.fly_speed", p.fly_speed, "0.1 to 1000 m/s");
        add_number_row(s, fly, "prefs-fly-fast", "Shift fast multiplier", "scene_view.fly_fast_multiplier", p.fly_fast_multiplier, "1.0 to 10.0x while holding Shift");
        add_toggle_row(s, fly, "prefs-fly-accel", "Accelerate while held", "scene_view.fly_acceleration", p.fly_acceleration, true, "Gradually increases fly speed during long holds");

        ui::Element& snap = add_section(into, "Grid & Snapping Defaults", "User");
        add_toggle_row(s, snap, "prefs-snap-enabled", "Snap enabled", "scene_view.snap_enabled", p.snap_enabled);
        add_toggle_row(s, snap, "prefs-snap-world", "Snap to world grid", "scene_view.snap_world", p.snap_world);
        add_number_row(s, snap, "prefs-snap-move", "Move / grid step (m)", "scene_view.snap_move", p.snap_move);
        add_number_row(s, snap, "prefs-snap-rotate", "Rotate step (deg)", "scene_view.snap_rotate", p.snap_rotate);
        add_number_row(s, snap, "prefs-snap-scale", "Scale step", "scene_view.snap_scale", p.snap_scale);
    }

    static void build_colours(Session& s, ui::Element& into, const UserPreferences& p) {
        ui::Element& sec = add_section(into, "Scene View Colours", "User");
        add_colour_row(s, sec, "prefs-colour-outline", "Selection outline", "colours.selection_outline", p.selection_outline);
        add_colour_row(s, sec, "prefs-colour-gizmo-x", "Gizmo X axis", "colours.gizmo_x", p.gizmo_x);
        add_colour_row(s, sec, "prefs-colour-gizmo-y", "Gizmo Y axis", "colours.gizmo_y", p.gizmo_y);
        add_colour_row(s, sec, "prefs-colour-gizmo-z", "Gizmo Z axis", "colours.gizmo_z", p.gizmo_z);
        add_colour_row(s, sec, "prefs-colour-grid", "Scene view grid", "colours.grid", p.grid);

        ui::Element& bar = add_child(into, "VisualElement", "prefs-colours-actions", "jage-prefs__actions");
        ui::Element& reset = add_child(bar, "Button", "prefs-colours-reset", "", "Reset Colours");
        reset.on_click = [&s](ui::Element&) {
            const CommandResult r = s.run("prefs.reset_colours");
            if (!r.ok) preferences_ui_state(s).conflict_message = r.error;
            else {
                preferences_ui_state(s).conflict_message.clear();
                preferences_ui_state(s).status_message = "Restored default Scene view colours";
            }
        };
    }

    static void build_tools(Session& s, ui::Element& into, const UserPreferences& p) {
        ui::Element& sec = add_section(into, "External Applications", "User");
        ui::Element& ide_ctl = add_row(sec, "Code editor", "Opens scripts, also from the Project window");
        fill_code_editor_list(s, add_child(ide_ctl, "Dropdown", "prefs-code-editor", "jage-prefs__drop"));
        const OwnEditor& own = p.own_editor;
        const EditorForm form = own.program.empty() ? EditorForm{} : editor_form(own.program);
        ui::Element& program_ctl = add_row(sec, "Other program", own.program.empty() ? "Any code editor of this computer" : own_editor_in_terminal(own) ? form.name + ", in a terminal" : form.name);
        ui::Element& program = add_child(program_ctl, "TextField", "prefs-code-editor-path", "jage-prefs__text", own.program);
        program.set_attribute("placeholder", "Path of the program");
        program.on_change = [&s](ui::Element& e) { choose_program(s, e.text()); };
        ui::Element& browse = add_child(program_ctl, "Button", "prefs-code-editor-browse", "", "Browse...");
        browse.on_click = [&s](ui::Element&) { ask_program(s); };
        if (p.code_editor == kOwnEditor) {
            const auto change = [&s](const std::function<void(OwnEditor&)>& what) {
                OwnEditor next = user_preferences(s).own_editor;
                what(next);
                std::string error;
                const bool done = use_own_editor(s, next, error);
                show_outcome(s, done, error);
            };
            ui::Element& line_ctl = add_row(sec, "Arguments", "{project}, {file}, {line} and {column} are filled in; quotation marks hold a text with spaces together");
            ui::Element& line = add_child(line_ctl, "TextField", "prefs-code-editor-arguments", "jage-prefs__text", own_editor_line(own));
            line.set_attribute("placeholder", form.ide.empty() ? "{file}" : "As " + form.name + " takes them");
            line.on_change = [change](ui::Element& e) { change([&e](OwnEditor& to) { to.arguments = e.text(); }); };
            ui::Element& terminal_ctl = add_row(sec, "Runs in a terminal", "For a program without a window of its own");
            ui::Element& terminal = add_child(terminal_ctl, "Toggle", "prefs-code-editor-terminal", "jage-toggle");
            terminal.set_checked(own_editor_in_terminal(own));
            terminal.on_change = [change](ui::Element& e) { change([&e](OwnEditor& to) { to.terminal = e.checked(); }); };
        }

        add_text_row(s, sec, "prefs-blender-path", "Blender path", "external_tools.blender_path", p.blender_path,
                     "Auto-detect Blender 4.2+ (leave blank)", "Used by Open in Blender before searching PATH");
    }

    // The set in use and the place the list shows.
    static void build_key_choices(Session& s, ui::Element& into, const PreferencesUiState& ui) {
        ui::Element& bar = add_child(into, "VisualElement", "prefs-keys-choices", "jage-prefs__keys-bar");
        add_child(bar, "Label", "", "jage-prefs__label", "Key set");
        ui::Element& set = add_child(bar, "Dropdown", "prefs-keys-set", "jage-prefs__drop");
        std::vector<std::string> ids{std::string(kEditorKeySet)};
        std::string titles;
        ui::append_choice(titles, "Editor");
        std::string tip = "The editor's own keys";
        std::size_t at = 0;
        for (const KeySet& k : key_set_registry.all()) {
            if (k.id == key_set_in_use(s)) { at = ids.size(); tip = k.doc; }
            ids.emplace_back(k.id);
            ui::append_choice(titles, k.title);
        }
        set.set_attribute("choices", titles);
        set.set_attribute("tooltip", tip);
        set.set_selected_index(at);
        set.on_change = [&s, ids](ui::Element& e) {
            if (e.selected_index() >= ids.size()) return;
            const CommandResult r = s.run("shortcuts.use", obj({{"set", Value(ids[e.selected_index()])}}));
            PreferencesUiState& st = preferences_ui_state(s);
            st.rebinding_command.clear();
            st.status_message.clear();
            st.conflict_message = r.ok ? std::string() : r.error;
            s.touch("tool");
        };
        add_child(bar, "Label", "", "jage-prefs__label", "Place");
        ui::Element& place = add_child(bar, "Dropdown", "prefs-keys-place", "jage-prefs__drop");
        std::vector<std::string> places{"*"};
        titles.clear();
        ui::append_choice(titles, "All Places");
        at = 0;
        for (const KeyPlace& p : key_places()) {
            if (p.id == ui.key_place) at = places.size();
            places.push_back(p.id);
            ui::append_choice(titles, p.title);
        }
        place.set_attribute("choices", titles);
        place.set_attribute("tooltip", "A key given in a panel works only while that panel has the focus, and goes before the one of everywhere");
        place.set_selected_index(at);
        place.on_change = [&s, places](ui::Element& e) {
            if (e.selected_index() >= places.size()) return;
            PreferencesUiState& st = preferences_ui_state(s);
            st.key_place = places[e.selected_index()];
            st.rebinding_command.clear();
            s.touch("tool");
        };
    }

    void build_keys(Session& s, ui::Element& into, PreferencesUiState& ui) {
        build_key_choices(s, into, ui);
        ui::Element& bar = add_child(into, "VisualElement", "prefs-keys-bar", "jage-prefs__keys-bar");
        ui::Element& search = add_child(bar, "TextField", "prefs-keys-search", "jage-grow", ui.key_search);
        search.set_attribute("placeholder", "Search command name, category or shortcut...");
        search.on_text_changed = [&s](ui::Element& e) {
            preferences_ui_state(s).key_search = e.text();
            s.touch("tool");
        };

        const std::string filter_label = ui.key_filter_listening ? "Press key..."
            : !ui.key_filter_shortcut.empty() ? ("Key: " + shortcut_label(ui.key_filter_shortcut) + "  x")
            : "Find by Key";
        ui::Element& key_btn = add_child(bar, "Button", "prefs-keys-filter",
                                         (ui.key_filter_listening || !ui.key_filter_shortcut.empty()) ? "jage-seg--on" : "",
                                         filter_label);
        key_btn.on_click = [&s](ui::Element&) {
            PreferencesUiState& st = preferences_ui_state(s);
            if (!st.key_filter_shortcut.empty()) {
                st.key_filter_shortcut.clear();
                st.key_filter_listening = false;
                st.status_message.clear();
            } else {
                st.key_filter_listening = !st.key_filter_listening;
                st.rebinding_command.clear();
                st.conflict_message.clear();
            }
            s.touch("tool");
        };

        ui::Element& reset_all = add_child(bar, "Button", "prefs-keys-reset-all", "", "Reset All");
        reset_all.on_click = [&s](ui::Element&) {
            const CommandResult r = s.run("shortcuts.reset");
            PreferencesUiState& st = preferences_ui_state(s);
            st.rebinding_command.clear();
            if (!r.ok) st.conflict_message = r.error;
            else { st.conflict_message.clear(); st.status_message = "Reset all shortcuts to the keys of the set"; }
        };

        ui::Element& hdr = add_child(into, "VisualElement", "prefs-keys-head", "jage-prefs__keys-head");
        add_child(hdr, "Label", "", "jage-meta jage-grow", "Command");
        add_child(hdr, "Label", "", "jage-meta jage-prefs__cat-col", "Category");
        add_child(hdr, "Label", "", "jage-meta jage-prefs__cat-col", "Place");
        add_child(hdr, "Label", "", "jage-meta jage-prefs__key-col", "Shortcut");
        add_child(hdr, "Label", "", "jage-meta jage-prefs__act-col", "");

        add_child(into, "Label", "prefs-keys-empty", "jage-hint", "No commands match the current filter.");
        // an element only for the rows in view
        ui::Element& list = add_child(into, "ListView", "prefs-keys-list", "jage-grow");
        list.on_bind_row = [this, &s](ui::Element& row, std::size_t index) { if (index < rows_.size()) fill(s, row, rows_[index]); };
        list_keys(s, into, list);
    }

    // The rows that hold what is sought: bound commands first, then by category and title.
    void list_keys(Session& s, ui::Element& page, ui::Element& list) {
        const PreferencesUiState& ui = preferences_ui_state(s);
        ui::Shortcut filter;
        const bool by_key = !ui.key_filter_shortcut.empty() && parse_shortcut(ui.key_filter_shortcut, filter);
        rows_ = shortcut_rows(s, ui.key_search, by_key ? &filter : nullptr, ui.key_place == "*" ? std::nullopt : std::optional<std::string_view>(ui.key_place));
        std::stable_sort(rows_.begin(), rows_.end(), [](const ShortcutRow& a, const ShortcutRow& b) {
            if (a.shortcut.empty() != b.shortcut.empty()) return b.shortcut.empty();
            if (a.category != b.category) return a.category < b.category;
            return a.title < b.title;
        });
        (void)list.configure_list(rows_.size(), kKeyRowHeight);
        if (ui::Element* empty = page.find("prefs-keys-empty"); empty != nullptr) empty->set_inline_property("display", rows_.empty() ? "flex" : "none");
    }

    // Makes `line` the row of one command, whatever row it was before: its children are made once.
    static void fill(Session& s, ui::Element& line, const ShortcutRow& row) {
        if (line.child_count() == 0) {
            ui::Element& info = add_child(line, "VisualElement", "", "jage-prefs__key-info jage-grow");
            add_child(info, "Label", "", "jage-prefs__key-title");
            add_child(info, "Label", "", "jage-meta");
            add_child(line, "Label", "", "jage-meta jage-prefs__cat-col");
            add_child(line, "Label", "", "jage-meta jage-prefs__cat-col");
            add_child(line, "Button", "", "jage-prefs__key-btn");
            add_child(add_child(line, "VisualElement", "", "jage-prefs__act-col"), "Button", "", "jage-btn--ghost jage-prefs__reset-btn", "Reset");
        }
        const std::string id(row.action), place = row.place, mark = key_id(place, id);  // everywhere the action's own name
        const PreferencesUiState& now = preferences_ui_state(s);
        const bool listening = now.rebinding_command == id && now.rebinding_place == place;
        line.set_name("prefs-key-row-" + mark);
        line.add_class("jage-prefs__key-row");
        line.toggle_class("jage-prefs__key-row--mod", row.modified);
        line.child(0)->child(0)->set_text(row.title);
        line.child(0)->child(1)->set_text(row.taken_by.empty() ? id : id + ", key taken by " + key_action_title(row.taken_by));
        line.child(1)->set_text(row.category);
        line.child(2)->set_text(row.place_title);
        ui::Element& bind = *line.child(3);
        bind.set_name("prefs-key-" + mark);
        bind.toggle_class("jage-prefs__key-btn--listening", listening);
        bind.toggle_class("jage-prefs__key-btn--mod", row.modified && !listening);
        bind.set_text(listening ? std::string(row.mouse ? "Press button..." : "Press key...") : row.label.empty() ? std::string("Unbound") : row.label);
        bind.on_click = [&s, id, place](ui::Element&) {
            PreferencesUiState& st = preferences_ui_state(s);
            const bool again = st.rebinding_command == id && st.rebinding_place == place;
            st.rebinding_command = again ? std::string() : id;
            st.rebinding_place = place;
            st.key_filter_listening = false;
            st.conflict_message.clear();
            st.status_message.clear();
            s.touch("tool");
        };
        ui::Element& reset = *line.child(4)->child(0);
        reset.set_name("prefs-key-reset-" + mark);
        reset.set_inline_property("display", row.modified ? "flex" : "none");
        reset.on_click = [&s, id, place](ui::Element&) {
            const CommandResult r = s.run("shortcuts.reset", obj({{"command", Value(id)}, {"place", Value(place)}}));
            PreferencesUiState& st = preferences_ui_state(s);
            if (!r.ok) st.conflict_message = r.error;
            else { st.conflict_message.clear(); st.status_message = "Reset shortcut for " + id; }
            s.touch("tool");
        };
    }

    Shown built_;
    std::vector<ShortcutRow> rows_;
};

}  // namespace

void fill_code_editor_list(Session& s, ui::Element& dropdown) {
    const std::string& own = user_preferences(s).own_editor.program;
    std::string choices;
    for (const std::string_view c : kIdeChoices) ui::append_choice(choices, ide_display_name(c));
    ui::append_choice(choices, own.empty() ? "Other Program..." : editor_form(own).name + " (Other Program)");
    dropdown.set_attribute("choices", choices);
    std::size_t at = std::size(kIdeChoices);
    for (std::size_t i = 0; i < std::size(kIdeChoices); ++i) if (s.ide == kIdeChoices[i]) at = i;
    dropdown.set_selected_index(at);
    dropdown.on_change = [&s](ui::Element& e) {
        const std::size_t to = e.selected_index();
        if (to < std::size(kIdeChoices)) { set_pref_ui(s, "external_tools.code_editor", Value(std::string(kIdeChoices[to]))); return; }
        if (to != std::size(kIdeChoices)) return;
        if (const std::string now = user_preferences(s).own_editor.program; !now.empty()) choose_program(s, now);
        else { s.touch("tool"); ask_program(s); }
    };
}

std::unique_ptr<Panel> make_preferences_panel() {
    return std::make_unique<PreferencesPanel>();
}

}  // namespace jage::editor
