// Keys by place and by set: what libraries register, and the one table of the keys in effect.
#include "jage/editor/key_sets.hpp"

#include <algorithm>
#include <tuple>

#include "jage/editor/commands.hpp"
#include "jage/editor/docking.hpp"
#include "jage/editor/session.hpp"

namespace jage::editor {

constinit core::Registry<PanelKeys> panel_keys_registry{"editor panel keys", "editor", [](const PanelKeys& k) noexcept { return k.name; }};
constinit core::Registry<KeySet> key_set_registry{"editor key sets", "editor", [](const KeySet& k) noexcept { return k.id; }, nullptr,
                                                  [](const KeySet& k) noexcept { return k.id.empty() || k.id == kEditorKeySet ? std::string_view("this id is the editor's own set") : std::string_view(); }};
constinit core::Registry<MouseAction> mouse_action_registry{"editor mouse actions", "editor", [](const MouseAction& a) noexcept { return a.id; }, nullptr,
                                                            [](const MouseAction& a) noexcept { return a.id.find(':') != std::string_view::npos ? std::string_view("a ':' parts a place from an action") : std::string_view(); }};
constinit core::Registry<KeyMode> key_mode_registry{"editor key modes", "editor", [](const KeyMode& m) noexcept { return m.place; }, nullptr,
                                                    [](const KeyMode& m) noexcept { return m.place.find('/') == std::string_view::npos ? std::string_view("a mode's place is <panel>/<mode>") : std::string_view(); }};

namespace {

enum class Layer : std::uint8_t { Own, Set, Editor };  // the one before goes first

struct Draft { KeyRow row; Layer layer = Layer::Editor; };
using Drafts = std::map<std::pair<std::string, std::string_view>, Draft>;

std::string canonical(std::string_view keys) {
    ui::Shortcut chord;
    return !keys.empty() && ui::parse_shortcut(keys, chord) ? ui::shortcut_text(chord, false) : std::string();
}

// The name an action has for the process's life; empty for an unknown one.
std::string_view lasting(std::string_view action) noexcept {
    if (const EditorCommand* c = find_editor_command(action); c != nullptr) return c->name;
    const MouseAction* m = mouse_action_registry.find(action);
    return m != nullptr ? m->id : std::string_view();
}

// The built-in panels' own shortcuts stand in no table, so a set takes none of them.
bool panel_has(std::string_view keys) {
    return !keys.empty() && std::any_of(panel_infos().begin(), panel_infos().end(), [&](const PanelInfo& p) { return canonical(p.shortcut) == keys; });
}

// Two chords cannot stand in one place: they are the same, or one is the key the other holds for the mouse.
bool clash(const ui::Shortcut& a, const ui::Shortcut& b) noexcept {
    const auto holds = [](const ui::Shortcut& mouse, const ui::Shortcut& key) { return !mouse.held.empty() && mouse.held == key.key && !key.ctrl && !key.shift && !key.alt; };
    return a == b || holds(a, b) || holds(b, a);
}

Draft& draft(Drafts& all, std::string_view place, std::string_view action) {
    Draft& d = all[{std::string(place), action}];
    d.row.place = place;
    d.row.action = action;
    return d;
}

void lay(Drafts& all, std::span<const KeyBinding> keys, Layer layer) {
    for (const KeyBinding& k : keys) {
        const std::string_view action = lasting(k.action);
        ui::Shortcut chord;
        const bool parsed = ui::parse_shortcut(k.keys, chord);
        if (action.empty() || (!k.keys.empty() && (!parsed || !key_kind_refusal(action, chord).empty())) || (k.place.empty() && panel_has(canonical(k.keys)))) continue;
        Draft& d = draft(all, k.place, action);
        d.row.set_keys = k.keys;
        d.layer = layer;
    }
}

}  // namespace

std::string key_id(std::string_view place, std::string_view action) { return place.empty() ? std::string(action) : std::string(place) + ":" + std::string(action); }
void split_key_id(std::string_view id, std::string_view& place, std::string_view& action) noexcept {
    const std::size_t at = id.rfind(':');
    place = at == std::string_view::npos ? std::string_view() : id.substr(0, at);
    action = at == std::string_view::npos ? id : id.substr(at + 1);
}
bool key_action_known(std::string_view action) noexcept { return !lasting(action).empty(); }
std::string key_action_title(std::string_view action) {
    if (const EditorCommand* c = find_editor_command(action); c != nullptr) return std::string(c->title);
    const MouseAction* m = mouse_action_registry.find(action);
    return std::string(m != nullptr ? m->title : action);
}
std::string key_kind_refusal(std::string_view action, const ui::Shortcut& chord) {
    const bool mouse = ui::mouse_shortcut(chord);
    if (mouse_action_registry.find(action) != nullptr) {
        if (!mouse) return std::string(action) + " is done with the mouse: name a button, as in Alt+Left Mouse";
        const bool alone = chord.key == "left mouse" && chord.held.empty() && !chord.ctrl && !chord.shift && !chord.alt;
        return alone && action.starts_with("camera.") ? "the left button alone selects and works with the tools; hold a key with it for " + std::string(action) : std::string();
    }
    return mouse ? std::string(action) + " is a command and runs on a key; a mouse button is for a mouse action" : std::string();
}

std::vector<KeyPlace> key_places() {
    std::vector<KeyPlace> out{{"", "Everywhere"}};
    const auto add = [&out](const PanelInfo& p) {
        if (p.overlay) return;
        out.push_back({std::string(p.id), std::string(p.title)});
        const std::string modes = std::string(p.id) + "/";
        for (const KeyMode& m : key_mode_registry.all()) if (m.place.starts_with(modes)) out.push_back({std::string(m.place), std::string(m.title)});
    };
    for (const PanelInfo& p : panel_infos()) add(p);
    for (const PanelInfo* p : window_panel_infos()) add(*p);
    return out;
}
bool known_key_place(std::string_view place) {
    if (place.empty() || key_mode_registry.find(place) != nullptr) return true;
    const PanelInfo* p = panel_info(place);
    return p != nullptr && !p->overlay;
}
std::string key_place_title(std::string_view place) {
    if (place.empty()) return "Everywhere";
    if (const KeyMode* m = key_mode_registry.find(place); m != nullptr) return std::string(m->title);
    const PanelInfo* p = panel_info(place);
    return std::string(p != nullptr ? p->title : place);
}

KeyTable::KeyTable(const std::map<std::string, std::string>& own, std::string_view set) {
    Drafts all;
    for (const EditorCommand& c : editor_commands()) if (!c.shortcut.empty()) draft(all, {}, c.name).row.set_keys = c.shortcut;
    for (const MouseAction& m : mouse_action_registry.all()) if (!m.keys.empty()) draft(all, {}, m.id).row.set_keys = m.keys;
    for (const PanelKeys& k : panel_keys_registry.all()) lay(all, k.keys, Layer::Editor);
    if (const KeySet* chosen = key_set_registry.find(set); chosen != nullptr) lay(all, chosen->keys, Layer::Set);
    for (auto& [at, d] : all) d.row.keys = d.row.set_keys;
    for (const auto& [id, keys] : own) {
        std::string_view place, action;
        split_key_id(id, place, action);
        ui::Shortcut chord;
        if (action = lasting(action); action.empty() || (ui::parse_shortcut(keys, chord) && !key_kind_refusal(action, chord).empty())) continue;
        Draft& d = draft(all, place, action);
        d.row.keys = canonical(keys);
        d.row.modified = d.row.keys != canonical(d.row.set_keys);
        d.layer = Layer::Own;
    }
    std::vector<Draft*> order;
    order.reserve(all.size());
    for (auto& [at, d] : all) {
        d.row.mouse = mouse_action_registry.find(d.row.action) != nullptr;
        if (!d.row.keys.empty() && ui::parse_shortcut(d.row.keys, d.row.chord)) order.push_back(&d);
    }
    std::stable_sort(order.begin(), order.end(), [](const Draft* a, const Draft* b) { return std::tie(a->row.place, a->layer) < std::tie(b->row.place, b->layer); });
    std::size_t from = 0;  // the first of this place
    for (std::size_t i = 0; i < order.size(); ++i) {
        if (order[i]->row.place != order[from]->row.place) from = i;
        for (std::size_t j = from; j < i; ++j) {
            if (order[j]->row.keys.empty() || !clash(order[j]->row.chord, order[i]->row.chord)) continue;
            order[i]->row.taken_by = order[j]->row.action;
            order[i]->row.keys.clear();
            order[i]->row.chord = {};
            break;
        }
    }
    rows_.reserve(all.size());
    for (auto& [at, d] : all) rows_.push_back(std::move(d.row));
}

const KeyRow* KeyTable::find(std::string_view place, std::string_view action) const noexcept {
    using Key = std::pair<std::string_view, std::string_view>;
    const auto it = std::lower_bound(rows_.begin(), rows_.end(), Key(place, action), [](const KeyRow& r, const Key& key) { return Key(r.place, r.action) < key; });
    return it != rows_.end() && it->place == place && it->action == action ? &*it : nullptr;
}

namespace {
// How near a place is to the panel with the focus: 2 its mode, 1 the panel, 0 everywhere, -1 another.
int nearness(std::string_view place, std::string_view panel, std::string_view mode) noexcept {
    if (place.empty()) return 0;
    if (panel.empty() || !place.starts_with(panel)) return -1;
    if (place.size() == panel.size()) return 1;
    return !mode.empty() && place[panel.size()] == '/' && place.substr(panel.size() + 1) == mode ? 2 : -1;
}
}  // namespace

const KeyRow* KeyTable::pressed(std::string_view panel, std::string_view mode, const ui::Shortcut& chord) const noexcept {
    const KeyRow* best = nullptr;
    int near = -1;
    for (const KeyRow& r : rows_) {
        if (r.keys.empty() || r.mouse || !(r.chord == chord)) continue;
        if (const int n = nearness(r.place, panel, mode); n > near) { near = n; best = &r; }
    }
    return best;
}

const KeyRow* KeyTable::mouse(std::string_view panel, std::string_view mode, const ui::Shortcut& press) const noexcept {
    const KeyRow* best = nullptr;
    int most = -1;
    for (const KeyRow& r : rows_) {
        const ui::Shortcut& c = r.chord;
        if (r.keys.empty() || !r.mouse || c.key != press.key || (!c.held.empty() && c.held != press.held)) continue;
        if ((c.ctrl && !press.ctrl) || (c.shift && !press.shift) || (c.alt && !press.alt)) continue;
        const int near = nearness(r.place, panel, mode);
        if (near < 0) continue;
        const int named = (c.held.empty() ? 0 : 4) + int{c.ctrl} + int{c.shift} + int{c.alt};
        if (const int rank = named * 100 + near * 10 + int{c.alt} * 4 + int{c.ctrl} * 2 + int{c.shift}; rank > most) { most = rank; best = &r; }
    }
    return best;
}

bool KeyTable::holds(std::string_view panel, std::string_view mode, const ui::Shortcut& key) const noexcept {
    if (key.ctrl || key.shift || key.alt) return false;
    return std::any_of(rows_.begin(), rows_.end(), [&](const KeyRow& r) { return !r.chord.held.empty() && r.chord.held == key.key && nearness(r.place, panel, mode) > 0; });
}

const KeyRow* KeyTable::taken(std::string_view place, std::string_view action, const ui::Shortcut& chord) const noexcept {
    for (const KeyRow& r : rows_) if (r.place == place && r.action != action && !r.keys.empty() && clash(r.chord, chord)) return &r;
    return nullptr;
}

std::vector<std::string> key_set_problems() {
    std::vector<std::string> out;
    const auto read = [&out](std::string_view of, std::span<const KeyBinding> keys) {
        std::vector<std::pair<const KeyBinding*, ui::Shortcut>> seen;
        for (const KeyBinding& k : keys) {
            const std::string where = "keys of " + std::string(of) + ", " + key_id(k.place, k.action) + ": ";
            ui::Shortcut chord;
            if (!known_key_place(k.place)) out.push_back(where + "no panel or mode " + std::string(k.place));
            if (!key_action_known(k.action)) { out.push_back(where + "no command or mouse action " + std::string(k.action)); continue; }
            if (k.keys.empty()) continue;
            if (!ui::parse_shortcut(k.keys, chord)) { out.push_back(where + "cannot read " + std::string(k.keys)); continue; }
            if (const std::string why = key_kind_refusal(k.action, chord); !why.empty()) { out.push_back(where + why); continue; }
            if (k.place.empty() && panel_has(canonical(k.keys))) { out.push_back(where + std::string(k.keys) + " brings a panel to the front"); continue; }
            for (const auto& [other, held] : seen)
                if (other->place == k.place && (other->action == k.action || clash(held, chord))) out.push_back(where + std::string(k.keys) + " is there already for " + std::string(other->action));
            seen.emplace_back(&k, chord);
        }
    };
    std::vector<KeyBinding> own;
    for (const PanelKeys& k : panel_keys_registry.all()) own.insert(own.end(), k.keys.begin(), k.keys.end());
    read("the editor's own set", own);
    for (const KeySet& k : key_set_registry.all()) read("the set " + std::string(k.id), k.keys);
    return out;
}

KeyFocus& key_focus(Session& s) {
    struct State final : CommandState { KeyFocus focus; };
    std::unique_ptr<CommandState>& slot = s.command_state("editor.key_focus");
    if (slot == nullptr) slot = std::make_unique<State>();
    return static_cast<State&>(*slot).focus;
}

std::string_view pointer_action(Session& s, std::string_view panel, std::string_view mode, const ui::PointerEventRef& press) {
    constexpr std::string_view kButtons[] = {"", "left mouse", "right mouse", "middle mouse"};  // by ui::PointerButton
    if (press.kind != "down" || press.button < 1 || press.button > 3) return {};
    const KeyRow* row = key_table(s).mouse(panel, mode, ui::Shortcut{press.ctrl, press.shift, press.alt, std::string(kButtons[press.button]), key_focus(s).held});
    return row != nullptr ? row->action : std::string_view();
}

}  // namespace jage::editor
