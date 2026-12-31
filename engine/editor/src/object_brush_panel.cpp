#include "object_brush_panel.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <utility>

#include "jage/editor/asset_drop.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/viewport.hpp"

#include "object_brush.hpp"
#include "object_brush_set.hpp"
#include "streamed_world.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

Value obj(std::initializer_list<std::pair<const char*, Value>> fields) { Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return Value(std::move(o)); }
double wide(float v) noexcept { return static_cast<double>(v); }

struct ModeButton { brush::Mode mode; const char* name; const char* text; const char* tooltip; };
constexpr ModeButton kModes[] = {
    {brush::Mode::Paint, "paint", "Paint", "Drag to paint with the set; Shift erases, Escape drops the stroke"},
    {brush::Mode::Erase, "erase", "Erase", "Takes painted objects away; the soft edge leaves some"},
    {brush::Mode::Thin, "thin", "Thin Out", "Leaves fewer objects, as evenly spread as before"},
    {brush::Mode::Replace, "replace", "Replace", "Puts other objects of the set in the same places, or the one that is painted alone"},
};

// A labelled slider; `set` takes its position and gives back the value it shows.
void slider(ui::Element& in, const std::string& name, const char* title, const char* tooltip, double low, double high, double at, std::function<double(double)> set) {
    ui::Element& item = add_child(in, "VisualElement", "", "jage-annotate-item");
    add_child(item, "Label", "", "jage-meta", title).set_attribute("tooltip", tooltip);
    ui::Element& e = add_child(item, "Slider", name, "jage-field__slider");
    char text[32];
    std::snprintf(text, sizeof text, "%.3f", low);
    e.set_attribute("low", text);
    std::snprintf(text, sizeof text, "%.3f", high);
    e.set_attribute("high", text);
    e.set_attribute("tooltip", tooltip);
    e.set_value(std::clamp(at, low, high));
    const auto shown = [](double v) { char t[32]; std::snprintf(t, sizeof t, v < 10 ? "%.2f" : "%.0f", v); return std::string(t); };
    ui::Element* label = &add_child(item, "Label", name + "-value", "jage-meta", shown(set(std::clamp(at, low, high))));
    e.on_change = [set = std::move(set), shown, label](ui::Element& moved) { label->set_text(shown(set(moved.value()))); };
}

std::string choices_of(const std::vector<std::string>& sets) {
    std::string out;
    for (const std::string& name : sets) out += (out.empty() ? "" : ",") + name;
    return out;
}
void set_dropdown(Session& s, ui::Element& in, const std::string& name) {
    ObjectBrush& brush = object_brush(s);
    const std::vector<std::string> sets = brush.sets();
    if (sets.empty()) return;
    ui::Element& e = add_child(in, "Dropdown", name);
    e.set_attribute("choices", choices_of(sets));
    e.set_attribute("tooltip", "The paint set in use");
    const auto it = std::find(sets.begin(), sets.end(), brush.settings.set);
    if (it != sets.end()) e.set_selected_index(static_cast<std::size_t>(it - sets.begin()));
    e.on_change = [&s, sets](ui::Element& chosen) { if (const std::size_t i = chosen.selected_index(); i < sets.size()) { object_brush(s).settings.set = sets[i]; object_brush(s).settings.only.clear(); s.touch("tool"); } };
}
std::string trimmed(float v) { return core::json::shortest_number(v); }

class PaintPanel final : public Panel {
public:
    std::string_view id() const noexcept override { return "paint"; }

    void build(Session& s, ui::Element& root) override {
        s_ = &s;
        stamp_ = stamp(s);
        if (!s.has_project() || s.playing()) {
            add_child(root, "Label", "paint-empty", "jage-hint", !s.has_project() ? "Open a project to paint objects." : "Stop play mode to paint objects.");
            return;
        }
        ObjectBrush& brush = object_brush(s);
        const std::shared_ptr<const brush::PaintSet> set = brush.set();
        ui::Element& bar = add_child(root, "VisualElement", "paint-bar", "jage-panelbar");
        set_dropdown(s, bar, "paint-set");
        add_child(bar, "VisualElement", "", "jage-grow");
        ui::Element& fresh = add_icon_text_button(bar, "paint-set-new", Icon::Plus, "New Set", "Makes an empty paint set, a file below assets/paint/");
        fresh.on_click = [this](ui::Element&) { naming_ = Naming::New; name_.clear(); again(); };
        if (set != nullptr) {
            ui::Element& copy = add_child(bar, "Button", "paint-set-save-as", "", "Save As");
            copy.set_attribute("tooltip", "Writes this set under another name and goes on with that one");
            copy.on_click = [this, name = set->name](ui::Element&) { naming_ = Naming::Copy; name_ = name + " 2"; again(); };
            ui::Element& remove = add_icon_button(bar, "paint-set-remove", Icon::Trash, "Removes the set's file; what it painted stays");
            remove.on_click = [this](ui::Element&) { palette(obj({{"remove", Value(true)}})); };
        }
        if (naming_ != Naming::None) build_name(root);
        ui::Element& body = add_child(root, "ScrollView", "paint-body", "jage-grow");
        build_tiles(body, set);
        if (!refusal_.empty()) add_child(body, "Label", "paint-refusal", "jage-hint jage-selectable", refusal_);
        if (set != nullptr) {
            if (const int at = set->find(entry_); at >= 0) build_rules(body, set->entries[static_cast<std::size_t>(at)]);
            build_ground(body);
            build_again(body, *set);
        }
    }

    bool follow(Session& s, ui::Element& root) override {
        if (stamp(s) != stamp_) return false;
        show_count(s, root);
        return true;
    }
    void tick(Session& s, ui::Element& root, float dt) override {
        // a file of a set, or the choice in the Scene view, changed
        if ((since_ += dt) < 0.25f) return;
        since_ = 0;
        if (s.has_project() && !s.playing()) (void)object_brush(s).sets();
        if (stamp(s) != stamp_) dirty = true;
        show_count(s, root);
    }

private:
    enum class Naming : std::uint8_t { None, New, Copy };

    static std::uint64_t stamp(Session& s) {
        std::uint64_t h = brush::mix(s.project_revision(), s.playing() ? 1 : 0);
        if (!s.has_project() || s.playing()) return h;
        ObjectBrush& brush = object_brush(s);
        for (const std::string& name : brush.sets()) h = brush::mix(h, core::fnv1a64(name));
        h = brush::mix(h, core::fnv1a64(brush.settings.set));
        h = brush::mix(h, core::fnv1a64(brush.settings.only));
        const std::shared_ptr<const brush::PaintSet> set = brush.set();
        if (set != nullptr) h = brush::mix(h, core::fnv1a64(core::json::write(brush::set_json(*set))));
        h = brush::mix(h, static_cast<std::uint64_t>(brush.settings.layers) << 3 | (brush.settings.terrain ? 1u : 0u) | (brush.settings.objects ? 2u : 0u) | (brush.settings.loose ? 4u : 0u));
        for (const scene::LocalId id : groups_chosen(s)) h = brush::mix(h, id.value);
        return h;
    }
    void again() { dirty = true; s_->touch("paint-panel"); }
    bool run(std::string_view command, const Value& args) {
        const CommandResult r = s_->run(command, args);
        refusal_ = r.ok ? std::string() : r.error;
        again();
        return r.ok;
    }
    // `then` runs once the set's file is there.
    void palette(const Value& args, std::function<void()> then = {}) {
        when_answered(*s_, s_->run("paint.palette", args), [this, then = std::move(then)](Session&, const CommandResult& r) {
            refusal_ = r.ok ? std::string() : r.error;
            if (r.ok && then) then();
            again();
        });
    }
    void change(const char* key, Value v) { palette(obj({{"entry", Value(entry_)}, {"fields", obj({{key, std::move(v)}})}})); }

    void build_name(ui::Element& root) {
        ui::Element& row = add_child(root, "VisualElement", "", "jage-toolbar");
        ui::Element& field = add_child(row, "TextField", "paint-set-name", "jage-grow", name_);
        field.set_attribute("placeholder", "Set name");
        const auto apply = [this] {
            palette(naming_ == Naming::New ? obj({{"set", Value(name_)}, {"new", Value(true)}}) : obj({{"save_as", Value(name_)}}), [this] { naming_ = Naming::None; });
        };
        field.on_change = [this](ui::Element& e) { name_ = e.text(); };
        field.on_confirm = [this, apply](ui::Element& e) { name_ = e.text(); apply(); };
        add_child(row, "Button", "paint-set-name-ok", "", naming_ == Naming::New ? "Make" : "Save").on_click = [apply](ui::Element&) { apply(); };
        add_child(row, "Button", "paint-set-name-cancel", "", "Cancel").on_click = [this](ui::Element&) { naming_ = Naming::None; refusal_.clear(); again(); };
    }

    // The set as pictures; prefabs dropped on it come in.
    void build_tiles(ui::Element& root, const std::shared_ptr<const brush::PaintSet>& set) {
        ui::Element& tiles = add_child(root, "VisualElement", "paint-tiles", "jage-paint-tiles");
        tiles.set_picking(true);
        const std::string into = set != nullptr ? set->name : std::string("a new set");
        tiles.on_drag_over = [this, into](ui::Element&, ui::DragEvent& ev) {
            if (placeables(*s_, ev.data).prefabs.empty()) return;
            ev.accepted = true;
            ev.verb = "Into " + into;
        };
        tiles.on_drop = [this, fresh = set == nullptr](ui::Element&, ui::DragEvent& ev) {
            Array prefabs;
            for (const std::string& p : placeables(*s_, ev.data).prefabs) prefabs.emplace_back(p);
            if (prefabs.empty()) return;
            palette(fresh ? obj({{"set", Value("Forest")}, {"new", Value(true)}, {"prefabs", Value(std::move(prefabs))}}) : obj({{"prefabs", Value(std::move(prefabs))}}));
        };
        if (set == nullptr || set->entries.empty()) {
            add_child(tiles, "Label", "paint-drop-hint", "jage-hint", "Drag prefabs of trees, bushes, undergrowth and rocks here from the Project panel.");
            return;
        }
        const std::string& only = object_brush(*s_).settings.only;
        for (std::size_t i = 0; i < set->entries.size(); ++i) {
            const brush::Entry& e = set->entries[i];
            ui::Element& tile = add_child(tiles, "VisualElement", "paint-entry-" + std::to_string(i), e.name == entry_ ? "jage-cell jage-paint-tile jage-cell--selected" : "jage-cell jage-paint-tile");
            tile.set_picking(true);
            tile.set_attribute("tooltip", e.prefab);
            ui::Element& image = add_child(tile, "Image", "", "jage-paint-picture");
            image.set_picking(false);
            image.set_attribute("src", "thumb:128:prefab:" + e.prefab);
            add_child(tile, "Label", "", "jage-cell__name", e.name).set_picking(false);
            add_child(tile, "Label", "", "jage-meta", !only.empty() && only != e.name ? "off" : e.share > 0 ? std::string(brush::kind_name(e.kind)) : std::string("no share")).set_picking(false);
            tile.on_click = [this, name = e.name](ui::Element&) { entry_ = name; refusal_.clear(); again(); };
        }
    }

    ui::Element& line(ui::Element& root, const char* label, const char* tooltip) {
        ui::Element& row = add_child(root, "VisualElement", "", "jage-field");
        add_child(row, "Label", "", "jage-field__label", label).set_attribute("tooltip", tooltip);
        return row;
    }
    void field(ui::Element& row, const std::string& name, const char* tooltip, const std::string& text, std::function<void(const std::string&)> set) {
        ui::Element& f = add_child(row, "TextField", name, "jage-grow", text);
        f.set_attribute("is-delayed", "true");
        f.set_attribute("tooltip", tooltip);
        f.on_change = [set = std::move(set), text](ui::Element& e) { if (e.text() != text) set(e.text()); };
    }
    // A number of the entry; what the command refuses is said below.
    void number(ui::Element& root, const char* key, const char* label, const char* tooltip, float now) {
        field(line(root, label, tooltip), std::string("paint-") + key, tooltip, trimmed(now), [this, key](const std::string& text) {
            char* end = nullptr;
            const double v = std::strtod(text.c_str(), &end);
            if (end == text.c_str() || !std::isfinite(v)) { again(); return; }
            change(key, Value(v));
        });
    }
    void range(ui::Element& root, const char* key, const char* label, const char* tooltip, const brush::Range& now) {
        ui::Element& row = line(root, label, tooltip);
        const auto shown = [](float v) { return std::fabs(v) >= brush::kNoHeight ? std::string() : trimmed(v); };
        const auto part = [&](const char* side, const char* placeholder, bool low) {
            field(row, std::string("paint-") + key + side, tooltip, shown(low ? now.low : now.high), [this, key, now, low](const std::string& text) {
                char* end = nullptr;
                double v = std::strtod(text.c_str(), &end);
                if (end == text.c_str()) v = std::string_view(key) == "height" ? wide(low ? -brush::kNoHeight : brush::kNoHeight) : wide(low ? now.low : now.high);
                if (!std::isfinite(v)) { again(); return; }
                double from = low ? v : wide(now.low), to = low ? wide(now.high) : v;
                // the end that was typed moves the other one with it, a far end of 0 stays none
                if (from > to && !(std::string_view(key) == "water" && to == 0)) (low ? to : from) = v;
                change(key, Value(Array{Value(from), Value(to)}));
            });
            row.child(row.child_count() - 1)->set_attribute("placeholder", placeholder);
        };
        part("-low", "from", true);
        part("-high", "to", false);
    }

    void build_rules(ui::Element& root, const brush::Entry& e) {
        ObjectBrush& brush = object_brush(*s_);
        ui::Element& head = add_child(root, "VisualElement", "paint-rules", "jage-toolbar");
        add_child(head, "Label", "", "jage-title jage-grow", e.name);
        const bool alone = brush.settings.only == e.name;
        ui::Element& only = add_child(head, "Button", "paint-only", alone ? "jage-seg--on" : "", "Only This One");
        only.set_attribute("tooltip", "Paints, erases, thins out and replaces with this one alone; press again for the whole set");
        only.on_click = [this, name = e.name, alone](ui::Element&) { (void)run("tool.paint", obj({{"only", Value(alone ? std::string() : name)}})); };
        ui::Element& out = add_icon_button(head, "paint-entry-remove", Icon::Trash, "Takes it out of the set; what it painted stays");
        out.on_click = [this](ui::Element&) { palette(obj({{"entry", Value(entry_)}, {"take_out", Value(true)}})); };
        field(line(root, "Name", "How the set and the painted objects call it"), "paint-name", "How the set and the painted objects call it", e.name, [this](const std::string& text) {
            palette(obj({{"entry", Value(entry_)}, {"fields", obj({{"name", Value(text)}})}}), [this, text] { entry_ = text; });
        });
        ui::Element& kind = add_child(line(root, "Kind", "Trees take their places first, then rocks, bushes and undergrowth; each kind spreads for itself"), "Dropdown", "paint-kind", "jage-grow");
        kind.set_attribute("choices", "Tree,Rock,Bush,Undergrowth");
        kind.set_selected_index(static_cast<std::size_t>(e.kind));
        kind.on_change = [this](ui::Element& chosen) { if (const std::size_t i = chosen.selected_index(); i < brush::kKinds) change("kind", Value(brush::kind_name(static_cast<brush::Kind>(i)))); };
        number(root, "share", "Share", "Of the places of its kind, 0 to 1; shares of more than 1 in all are taken in proportion", e.share);
        number(root, "spacing", "Spacing m", "Metres to the next object of its kind", e.spacing);
        number(root, "room", "Room m", "Metres around it that stay free of everything else", e.room);
        range(root, "scale", "Size", "The smallest and the largest size, 1 is the prefab's own", e.scale);
        number(root, "turn", "Turn deg", "Turned at random by up to this much either way, 180 is any way", e.turn);
        number(root, "tilt", "Tilt deg", "Leans at random by up to this much", e.tilt);
        number(root, "sink", "Sink m", "How deep it stands in the ground", e.sink);
        number(root, "follow", "Follow Ground", "0 stands upright, 1 along the ground's slope", e.follow);
        range(root, "slope", "Slope deg", "The slopes it stands on", e.slope);
        range(root, "height", "Height m", "The heights of the world it stands at; empty for no limit", e.height);
        build_layers(root, e);
        range(root, "water", "Water m", "The distance to the nearest water; 0 at the far end is no limit", e.water);
        ui::Element& wet = add_child(line(root, "Under Water", "May stand below the water's surface"), "Toggle", "paint-in-water");
        wet.set_checked(e.in_water);
        wet.on_change = [this](ui::Element& t) { change("in_water", Value(t.checked())); };
    }
    // The ground layers it grows on, as buttons: the terrain's, and those the entry names and this world lacks.
    void build_layers(ui::Element& root, const brush::Entry& e) {
        std::vector<std::string> names;
        if (const StreamedWorld* sw = scene_view(*s_).streamed(); sw != nullptr) names = sw->terrain_block.layers;
        for (const std::string& l : e.layers) if (std::find(names.begin(), names.end(), l) == names.end()) names.push_back(l);
        ui::Element& row = line(root, "Ground Layers", "The terrain layers it stands on; none chosen is any ground");
        if (names.empty()) { add_child(row, "Label", "", "jage-meta", "any ground; open a world with terrain to choose"); return; }
        ui::Element& chips = add_child(row, "VisualElement", "paint-layers", "jage-chips jage-grow");
        for (const std::string& name : names) {
            if (name.empty()) continue;
            const bool on = std::find(e.layers.begin(), e.layers.end(), name) != e.layers.end();
            ui::Element& b = add_child(chips, "Button", "paint-layer-" + name, on ? "jage-seg--on" : "", name);
            b.on_click = [this, name, on, now = e.layers](ui::Element&) {
                Array next;
                for (const std::string& l : now) if (l != name) next.emplace_back(l);
                if (!on) next.emplace_back(name);
                change("layers", Value(std::move(next)));
            };
        }
    }

    void build_ground(ui::Element& root) {
        const ObjectBrushSettings& now = object_brush(*s_).settings;
        add_child(add_child(root, "VisualElement", "paint-ground", "jage-toolbar"), "Label", "", "jage-title", "Paint On");
        const auto toggle = [&](const char* name, const char* label, const char* tooltip, bool on, const char* key) {
            ui::Element& t = add_child(line(root, label, tooltip), "Toggle", name);
            t.set_checked(on);
            t.on_change = [this, key](ui::Element& e) { (void)run("tool.paint", obj({{key, Value(e.checked())}})); };
        };
        toggle("paint-on-terrain", "Terrain", "Strokes put objects on the terrain", now.terrain, "terrain");
        toggle("paint-on-objects", "Meshes", "Strokes put objects on rocks, bridges, roads and other meshes", now.objects, "objects");
        if (now.objects) {
            const std::array<std::string, 32> names = render_layer_names(*s_);
            ui::Element& chips = add_child(line(root, "Mesh Layers", "The render layers of the meshes it paints on"), "VisualElement", "paint-mesh-layers", "jage-chips jage-grow");
            for (std::size_t i = 0; i < names.size(); ++i) {
                if (names[i].empty()) continue;
                const bool on = (now.layers >> i & 1) != 0;
                ui::Element& b = add_child(chips, "Button", "paint-mesh-layer-" + std::to_string(i), on ? "jage-seg--on" : "", names[i]);
                b.on_click = [this, i](ui::Element&) { object_brush(*s_).settings.layers ^= 1u << i; again(); };
            }
        }
        toggle("paint-loose", "Erase Placed Ones", "Erase also takes objects of the set's prefabs that were placed by hand", now.loose, "loose");
    }

    void build_again(ui::Element& root, const brush::PaintSet& set) {
        ObjectBrush& brush = object_brush(*s_);
        const std::vector<scene::LocalId> chosen = groups_chosen(*s_);
        add_child(add_child(root, "VisualElement", "paint-again", "jage-toolbar"), "Label", "", "jage-title", "Paint Again");
        add_child(root, "Label", "paint-count", "jage-meta", count_text(*s_));
        ui::Element& seed = line(root, "Seed", "Another number gives other places");
        field(seed, "paint-again-seed", "Another number gives other places", std::to_string(seed_ != 0 ? seed_ : brush.settings.seed), [this](const std::string& text) { seed_ = static_cast<std::uint32_t>(std::strtoul(text.c_str(), nullptr, 10)); again(); });
        ui::Element& next = add_icon_button(seed, "paint-again-next", Icon::Refresh, "The next seed");
        next.on_click = [this](ui::Element&) { seed_ = (seed_ != 0 ? seed_ : object_brush(*s_).settings.seed) + 1; again(); };
        slider(line(root, "Density", "Times the density the strokes were painted with"), "paint-again-density", "x", "Times the density the strokes were painted with", 0.1, 3, density_, [this](double v) { density_ = v; return v; });
        ui::Element& go = add_child(add_child(root, "VisualElement", "", "jage-toolbar"), "Button", "paint-again-go", "", chosen.empty() ? "Paint Again" : chosen.size() == 1 ? "Paint the Selected One Again" : "Paint the " + std::to_string(chosen.size()) + " Selected Again");
        go.set_attribute("tooltip", "Paints the strokes of " + set.name + " again with its rules as they are now. What was moved, changed or deleted by hand stays as it is; one undo takes it back");
        go.on_click = [this, name = set.name](ui::Element&) {
            ObjectBrush::Again q;
            q.ids = groups_chosen(*s_);
            if (q.ids.empty()) q.set = name;
            if (seed_ != 0) q.seed = seed_;
            q.density = static_cast<float>(density_);
            const CommandResult r = object_brush(*s_).again(q, true);
            refusal_ = r.ok ? std::string() : r.error;
            if (r.ok && seed_ != 0) object_brush(*s_).settings.seed = seed_;
            again();
        };
    }
    static std::vector<scene::LocalId> groups_chosen(Session& s) {
        std::vector<scene::LocalId> out;
        if (s.active() == nullptr) return out;
        for (const scene::LocalId id : s.selection()) if (const scene::Entity* e = s.active()->doc->find(id); e != nullptr && e->components.contains("PaintedObjects")) out.push_back(id);
        return out;
    }
    static std::string count_text(Session& s) {
        const ObjectBrush::Count c = object_brush(s).count(object_brush(s).settings.set);
        if (c.groups == 0) return "Nothing painted with this set in the scenes that are open";
        std::string text = std::to_string(c.objects) + " objects in " + std::to_string(c.groups) + (c.groups == 1 ? " place" : " places") + " of the open scenes";
        if (c.changed != 0) text += ", " + std::to_string(c.changed) + " changed by hand, which stay";
        if (c.moved != 0) text += "; " + std::to_string(c.moved) + " moved as a whole, which cannot be painted again";
        return text;
    }
    static void show_count(Session& s, ui::Element& root) {
        if (ui::Element* label = root.find("paint-count")) if (const std::string text = count_text(s); text != label->text()) label->set_text(text);
    }

    Session* s_ = nullptr;
    std::string entry_, name_, refusal_;
    Naming naming_ = Naming::None;
    std::uint64_t stamp_ = 0;
    std::uint32_t seed_ = 0;   // 0: the brush's
    double density_ = 1;
    float since_ = 0;
};
}  // namespace

std::unique_ptr<Panel> make_paint_panel() { return std::make_unique<PaintPanel>(); }

void build_paint_bar(Session& s, ui::Element& root) {
    ObjectBrush& brush = object_brush(s);
    ui::Element& bar = add_child(root, "VisualElement", "viewport-paint-bar", "jage-annotate-bar jage-annotate-bar--wrap");
    ui::Element& modes = add_child(bar, "VisualElement", "paint-modes", "jage-segment");
    for (const ModeButton& m : kModes) {
        ui::Element& b = add_child(modes, "Button", std::string("paint-mode-") + m.name, brush.settings.mode == m.mode ? "jage-seg jage-seg--on" : "jage-seg", m.text);
        b.set_attribute("tooltip", m.tooltip);
        b.on_click = [&s, name = m.name](ui::Element&) { (void)s.run("tool.paint", obj({{"mode", Value(name)}})); };
    }
    segment_ends(modes);
    ObjectBrushSettings* now = &brush.settings;
    // by the square root: a small brush is set as finely as a wide one
    slider(bar, "paint-radius", "Radius m", "The brush's radius in metres", std::sqrt(0.25), 10, std::sqrt(wide(now->radius)), [now](double v) { now->radius = static_cast<float>(v * v); return v * v; });
    if (now->mode == brush::Mode::Paint) slider(bar, "paint-density", "Density", "How many of the places are taken; a second stroke at the same density adds none", 0, 1, wide(now->density), [now](double v) { now->density = static_cast<float>(v); return v; });
    if (now->mode == brush::Mode::Thin) slider(bar, "paint-keep", "Leaves", "The density that stays", 0, 1, wide(now->keep), [now](double v) { now->keep = static_cast<float>(v); return v; });
    slider(bar, "paint-soft", "Soft Edge", "How much of the brush thins out towards its edge", 0, 1, wide(now->soft), [now](double v) { now->soft = static_cast<float>(v); return v; });
    ui::Element& item = add_child(bar, "VisualElement", "", "jage-annotate-item");
    set_dropdown(s, item, "paint-bar-set");
    if (!now->only.empty()) {
        ui::Element& only = add_child(item, "Button", "paint-bar-only", "jage-seg--on", "Only " + now->only);
        only.set_attribute("tooltip", "Paints with this one alone; press for the whole set");
        only.on_click = [&s](ui::Element&) { (void)s.run("tool.paint", obj({{"only", Value("")}})); };
    }
    ui::Element& panel = add_child(item, "Button", "paint-bar-panel", "", "Edit Set");
    panel.set_attribute("tooltip", "Shows the Paint Objects panel: the set as pictures and the rules of each");
    panel.on_click = [&s](ui::Element&) { (void)s.run("window.show", obj({{"panel", Value("paint")}})); };
    add_child(bar, "Label", "paint-status", "jage-meta", brush.status());
}

void sync_paint_bar(Session& s, ui::Element& root) {
    if (s.tool != kPaintTool) return;
    if (ui::Element* line = root.find("paint-status")) if (const std::string text = object_brush(s).status(); text != line->text()) line->set_text(text);
}

}  // namespace jage::editor
