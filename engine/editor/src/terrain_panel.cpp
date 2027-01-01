#include "terrain_panel.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <utility>

#include "jage/editor/icons.hpp"
#include "jage/physics/project_materials.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/ui/canvas.hpp"
#include "terrain_edit.hpp"
#include "terrain_survey.hpp"
#include "terrain_tool.hpp"
#include "terrain_unsaved.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
constexpr float kLayerRow = 44;
constexpr std::size_t kRecent = 8;

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}
bool holds(const std::vector<std::string>& list, const std::string& name) { return std::find(list.begin(), list.end(), name) != list.end(); }
std::vector<std::string> strings(const Value* v) {
    std::vector<std::string> out;
    if (v != nullptr && v->type() == Type::Array) for (const Value& x : v->as_array()) if (x.type() == Type::String) out.push_back(x.as_string());
    return out;
}
Value strings_value(const std::vector<std::string>& list) {
    Array a;
    for (const std::string& s : list) a.emplace_back(s);
    return Value(std::move(a));
}

// Per layer index the albedo of the project's layer table, as a path below assets/.
std::map<std::uint32_t, std::string> layer_textures(const scene::Project& project) {
    std::map<std::uint32_t, std::string> out;
    const Value* v = project.settings().find("streaming");
    for (const char* key : {"client", "terrain_layers"}) v = v != nullptr && v->type() == Type::Object ? v->find(key) : nullptr;
    std::string file, text, error;
    Value table;
    core::json::ParseError pe;
    if (v == nullptr || v->type() != Type::String || !v->as_string().starts_with("assets/") || !project.resolved_root()->inside(v->as_string(), file, error) || !platform::read_text(file, text) ||
        !core::json::parse(text, table, pe)) return out;
    const Value* layers = table.find("layers");
    if (layers == nullptr || layers->type() != Type::Array) return out;
    const std::string folder(platform::parent_path(std::string_view(v->as_string()).substr(7)));
    for (const Value& l : layers->as_array()) {
        const Value *index = l.find("index"), *albedo = l.find("albedo");
        if (index == nullptr || !index->is_number() || !(index->as_double() >= 0) || !(index->as_double() < 255) || albedo == nullptr || albedo->type() != Type::String) continue;
        out[static_cast<std::uint32_t>(index->as_double())] = platform::normalize(folder.empty() ? albedo->as_string() : platform::join(folder, albedo->as_string()));
    }
    return out;
}
}  // namespace

TerrainLayerChoice& terrain_layer_choice(Session& s) {
    auto& state = s.command_state("terrain-layer");
    if (!state) state = std::make_unique<TerrainLayerChoice>();
    return static_cast<TerrainLayerChoice&>(*state);
}
std::string terrain_layer_name(Session& s, std::uint32_t layer) {
    TerrainSubject at;
    std::string error;
    return terrain_subject(s, at, error) && layer < at.doc().terrain().layers.size() ? at.doc().terrain().layers[layer] : std::string();
}
void choose_terrain_layer(Session& s, std::uint32_t layer) {
    TerrainLayerChoice& c = terrain_layer_choice(s);
    c.layer = layer;
    ++c.changes;
    s.touch("terrain-layer");
}
void note_painted_layer(Session& s, std::uint32_t layer) {
    TerrainSubject at;
    std::string error;
    if (!terrain_subject(s, at, error) || layer >= at.doc().terrain().layers.size()) return;
    TerrainLayerChoice& c = terrain_layer_choice(s);
    const std::string& name = at.doc().terrain().layers[layer];
    if (!c.recent.empty() && c.recent.front() == name) return;
    std::erase(c.recent, name);
    c.recent.insert(c.recent.begin(), name);
    if (c.recent.size() > kRecent) c.recent.resize(kRecent);
    ++c.changes;
    s.touch("terrain-layer");
}

std::vector<TerrainLayerRow> terrain_layer_rows(Session& s, std::string_view search, const std::vector<std::string>& favourites) {
    std::vector<TerrainLayerRow> rows;
    TerrainSubject at;
    std::string error;
    if (!terrain_subject(s, at, error)) return rows;
    const std::map<std::uint32_t, std::string> textures = layer_textures(*s.project());
    const std::vector<std::string>& recent = terrain_layer_choice(s).recent;
    const std::string wanted = lower(search);
    const auto& names = at.doc().terrain().layers;
    for (std::uint32_t i = 0; i < names.size(); ++i) {
        TerrainLayerRow r;
        r.index = i;
        r.name = names[i];
        if (const auto t = textures.find(i); t != textures.end()) r.texture = t->second;
        r.favourite = holds(favourites, r.name);
        if (!wanted.empty() && lower(r.name).find(wanted) == std::string::npos && lower(platform::file_name(r.texture)).find(wanted) == std::string::npos && std::to_string(i) != wanted) continue;
        rows.push_back(std::move(r));
    }
    if (!wanted.empty()) return rows;
    const auto rank = [&](const TerrainLayerRow& r) {
        if (r.favourite) return std::size_t{0};
        const auto it = std::find(recent.begin(), recent.end(), r.name);
        return it != recent.end() ? 1 + static_cast<std::size_t>(it - recent.begin()) : 1 + kRecent;
    };
    std::stable_sort(rows.begin(), rows.end(), [&](const TerrainLayerRow& a, const TerrainLayerRow& b) { return rank(a) < rank(b); });
    return rows;
}

namespace {
class TerrainPanel final : public Panel {
public:
    std::string_view id() const noexcept override { return "terrain"; }
    ~TerrainPanel() override { if (check_ != nullptr) check_->cancel = true; }

    void build(Session& s, ui::Element& root) override {
        s_ = &s;
        changes_ = terrain_layer_choice(s).changes;
        TerrainSubject at;
        std::string why;
        OpenDocument* open_world = s.has_project() && !s.playing()
            ? (s.world_editing() != nullptr ? s.document(s.world_editing()->world) : s.active())
            : nullptr;
        const bool has_terrain = s.has_project() && terrain_subject(s, at, why);
        const bool empty_world = !has_terrain && open_world != nullptr && open_world->doc->kind() == scene::DocumentKind::World;
        if (!has_terrain && !empty_world) {
            world_name_.clear();
            failed_writes_ = 0;
            add_child(root, "Label", "terrain-empty", "jage-hint", !s.has_project() ? "Open a project to edit its terrain." : s.playing() ? "Stop play mode to edit the terrain." : "Open a world with terrain to see its layers.");
            return;
        }
        if (empty_world) {
            at.world = open_world;
            if (tab_ != Tab::Survey) tab_ = Tab::Survey;
        }
        if (editing_ == Editing::Mask && (!has_terrain || world_name_ != at.world->name || chosen_ != terrain_layer_choice(s).layer ||
                                          mask_project_ != s.project_revision())) editing_ = Editing::None;
        world_name_ = at.world->name;
        ui::Element& bar = add_child(root, "VisualElement", "terrain-bar", "jage-panelbar");
        ui::Element& tabs = add_child(bar, "VisualElement", "terrain-tabs", "jage-segment");
        const auto tab = [&](const char* name, const char* text, Tab which) {
            ui::Element& b = add_child(tabs, "Button", name, tab_ == which ? "jage-seg jage-seg--on" : "jage-seg", text);
            b.on_click = [this, which](ui::Element&) { tab_ = which; again(); };
        };
        tab("terrain-tab-layers", "Layers", Tab::Layers);
        tab("terrain-tab-moved", "Moved Objects", Tab::Moved);
        tab("terrain-tab-plants", "Plants", Tab::Plants);
        tab("terrain-tab-survey", "Real Place", Tab::Survey);
        segment_ends(tabs);
        const TerrainUnsaved* kept = terrain_unsaved(s);
        const std::vector<WritesBehind::Failure> fails = kept != nullptr ? kept->failures(at.world->name) : std::vector<WritesBehind::Failure>{};
        failed_writes_ = fails.size();
        if (!fails.empty()) {
            ui::Element& warn = add_child(root, "VisualElement", "terrain-writes-failed", "jage-toolbar");
            add_child(warn, "Label", "terrain-writes-reason", "jage-grow jage-hint jage-selectable",
                      std::to_string(fails.size()) + (fails.size() == 1 ? " terrain write failed: " : " terrain writes failed: ") + fails.front().reason);
            ui::Element& retry_btn = add_child(warn, "Button", "terrain-writes-retry", "", "Try Again");
            retry_btn.on_click = [this](ui::Element&) { (void)run("terrain.writes.retry"); };
            ui::Element& copy_btn = add_child(warn, "Button", "terrain-writes-save-copies", "", "Save as Copies");
            copy_btn.on_click = [this](ui::Element&) { (void)run("terrain.writes.save_copies"); };
        }
        if (tab_ == Tab::Survey) build_survey(bar, root, at);
        else if (!has_terrain) add_child(root, "Label", "terrain-empty", "jage-hint", "This world has no terrain yet. Use Real Place to bring in elevation sheets.");
        else if (tab_ == Tab::Moved) build_moved(bar, root);
        else if (tab_ == Tab::Plants) build_plants(root);
        else build_layers(bar, root, at);
        if (!refusal_.empty()) add_child(root, "Label", "terrain-refusal", "jage-hint jage-selectable", refusal_);
    }

    void tick(Session& s, ui::Element& root, float) override {
        if (terrain_layer_choice(s).changes != changes_) dirty = true;
        if (const TerrainUnsaved* kept = terrain_unsaved(s); (kept != nullptr && !world_name_.empty() ? kept->failures(world_name_).size() : std::size_t{0}) != failed_writes_) dirty = true;
        if (check_ != nullptr && s.project_revision() != check_project_) { check_->cancel = true; check_ = nullptr; moved_objects_.clear(); checked_ = false; dirty = true; }
        if (check_ != nullptr) follow_check(root);
        if (survey_inspect_pending_.later) {
            CommandResult out;
            if (survey_inspect_pending_.later(s, out)) { survey_inspect_pending_ = {}; apply_survey_inspect(out); dirty = true; }
        }
        if (survey_import_pending_.later) {
            CommandResult out;
            if (survey_import_pending_.later(s, out)) { survey_import_pending_ = {}; apply_survey_import(out); dirty = true; }
        }
        if (tab_ == Tab::Survey && !world_name_.empty() && survey_preview_revision(s, world_name_) != survey_preview_rev_) dirty = true;
        if (tab_ == Tab::Plants && cells_grown(s) != grown_) dirty = true;
        ui::Element* shown = root.find("terrain-under");
        if (shown == nullptr) return;
        // the file is asked once a place, not once a frame
        const TerrainBrush& b = terrain_brush(s);
        if (b.hover == hover_ && b.at.x == at_x_ && b.at.z == at_z_) return;
        hover_ = b.hover; at_x_ = b.at.x; at_z_ = b.at.z;
        const TerrainEditing* editing = b.hover ? scene_view(s).terrain_editing() : nullptr;
        std::uint32_t layer = 0;
        std::string error;
        const std::string name = editing != nullptr && editing->layer_at(b.at, layer, error) ? terrain_layer_name(s, layer) : std::string();
        const std::string text = name.empty() ? "Under the pointer: -" : "Under the pointer: " + name + " (I takes it)";
        if (shown->text() != text) shown->set_text(text);
    }

private:
    void again() { dirty = true; s_->touch("terrain-panel"); }
    CommandResult run(std::string_view command, Value args = Value(Object{})) {
        CommandResult r = s_->run(command, args);
        refusal_ = r.ok ? std::string() : r.error;
        again();
        return r;
    }
    std::vector<std::string> favourites() const { return strings(state.find("favourites")); }
    void toggle_favourite(const std::string& name) {
        std::vector<std::string> list = favourites();
        if (holds(list, name)) std::erase(list, name); else list.push_back(name);
        if (state.type() != Type::Object) state = Value(Object{});
        state.set("favourites", strings_value(list));
        again();
    }

    void build_layers(ui::Element& bar, ui::Element& root, const TerrainSubject& at) {
        ui::Element& find = add_child(bar, "VisualElement", "", "jage-search jage-grow");
        ui::Element& search = add_child(find, "TextField", "terrain-search", "jage-search__field jage-grow", search_);
        search.set_attribute("tooltip", "Search the layers by name, texture or index");
        add_icon(find, Icon::Search, "jage-search__icon");
        search.on_change = [this](ui::Element& e) { search_ = e.text(); again(); };
        ui::Element& add = add_icon_button(bar, "terrain-layer-add", Icon::Plus, "Add a layer");
        add.on_click = [this](ui::Element&) { editing_ = Editing::Add; name_.clear(); again(); };

        const auto& names = at.doc().terrain().layers;
        rows_ = terrain_layer_rows(*s_, search_, favourites());
        chosen_ = terrain_layer_choice(*s_).layer;
        const bool valid = chosen_ < names.size();
        ui::Element& head = add_child(root, "VisualElement", "terrain-chosen", "jage-toolbar");
        if (editing_ == Editing::Mask) {
            build_mask(head, root);
        } else if (editing_ != Editing::None) {
            ui::Element& field = add_child(head, "TextField", "terrain-name", "jage-grow", name_);
            field.set_attribute("placeholder", "Layer name");
            field.on_change = [this](ui::Element& e) { name_ = e.text(); };
            field.on_confirm = [this](ui::Element& e) { name_ = e.text(); apply_name(); };
            ui::Element& ok = add_child(head, "Button", "terrain-name-ok", "", editing_ == Editing::Add ? "Add" : "Rename");
            ok.on_click = [this](ui::Element&) { apply_name(); };
            ui::Element& cancel = add_child(head, "Button", "terrain-name-cancel", "", "Cancel");
            cancel.on_click = [this](ui::Element&) { editing_ = Editing::None; again(); };
        } else {
            add_child(head, "Label", "terrain-chosen-name", "jage-grow jage-title", valid ? names[chosen_] : "No layer chosen");
            const auto act = [&](const char* name, const char* text, const char* tip, bool enabled, std::function<void()> fn) {
                ui::Element& b = add_child(head, "Button", name, "", text);
                b.set_attribute("tooltip", tip);
                b.set_enabled(enabled);
                b.on_click = [fn = std::move(fn)](ui::Element&) { fn(); };
            };
            act("terrain-layer-mask", "Mask", "Edit the layer mask and material height blend", valid, [this] { open_mask(0); });
            act("terrain-layer-rename", "Rename", "Rename the chosen layer", valid, [this, n = valid ? names[chosen_] : std::string()] { editing_ = Editing::Rename; name_ = n; again(); });
            act("terrain-layer-up", "Up", "Move the chosen layer up in the world's table", valid && chosen_ > 0, [this, n = names.size()] { move(n, -1); });
            act("terrain-layer-down", "Down", "Move the chosen layer down in the world's table", valid && chosen_ + 1 < names.size(), [this, n = names.size()] { move(n, 1); });
            act("terrain-layer-remove", "Remove", "Remove the chosen layer; a layer the terrain still shows is refused", valid, [this] { (void)run("terrain.layer.remove", Value(Object{{"index", Value(static_cast<std::int64_t>(chosen_))}})); });
            if (valid) build_layer_material(root, at);
        }
        add_child(root, "Label", "terrain-under", "jage-meta", "Under the pointer: -");
        at_x_ = at_z_ = 0; hover_ = false;
        if (rows_.empty()) { add_child(root, "Label", "terrain-none", "jage-hint", names.empty() ? "This world has no layers. Add one with the plus button." : "No layer matches the search."); return; }
        ui::Element& list = add_child(root, "ListView", "terrain-layers", "jage-grow");
        list.on_bind_row = [this](ui::Element& row, std::size_t i) { bind_layer(row, i); };
        (void)list.configure_list(rows_.size(), kLayerRow);
        list.refresh_items();
    }

    // the chosen layer's physics material: what its painted quads collide and sound with
    void build_layer_material(ui::Element& root, const TerrainSubject& at) {
        const auto& materials = at.doc().terrain().layer_materials;
        const std::uint64_t current = chosen_ < materials.size() ? materials[chosen_] : 0;
        ui::Element& line = add_child(root, "VisualElement", "terrain-layer-material", "jage-toolbar");
        add_child(line, "Label", "", "jage-meta", "Physics material");
        const std::vector<physics::ProjectMaterial> list = s_->project() != nullptr ? physics::project_materials(*s_->project()) : std::vector<physics::ProjectMaterial>{};
        std::string choices = "None";
        std::size_t selected = 0;
        for (std::size_t i = 0; i < list.size(); ++i) {
            choices += "," + std::string(platform::file_name(list[i].path));
            if (list[i].id == current) selected = i + 1;
        }
        ui::Element& dd = add_child(line, "Dropdown", "terrain-layer-material-pick", "jage-grow");
        dd.set_attribute("choices", choices);
        dd.set_attribute("tooltip", "The physics material of this layer's painted quads: friction, restitution and the surface their footsteps and impacts sound with");
        dd.set_selected_index(selected);
        dd.on_change = [this, list](ui::Element& e) {
            const std::size_t k = e.selected_index();
            const std::string path = k == 0 || k > list.size() ? std::string() : "assets/" + list[k - 1].path;
            (void)run("terrain.layer.material", Value(Object{{"index", Value(static_cast<std::int64_t>(chosen_))}, {"material", Value(path)}}));
        };
    }

    void bind_layer(ui::Element& row, std::size_t i) {
        row.clear_children();
        if (i >= rows_.size()) return;
        const TerrainLayerRow r = rows_[i];
        row.set_name("terrain-layer-" + std::to_string(r.index));
        row.set_picking(true);
        for (const char* cls : {"jage-row", "jage-terrain-layer"}) row.add_class(cls);
        if (r.index == chosen_) row.add_class("jage-row--selected"); else row.remove_class("jage-row--selected");
        if (!r.texture.empty()) { ui::Element& thumb = add_child(row, "Image", "", "jage-terrain-thumb"); thumb.set_attribute("src", "asset:" + r.texture); }
        else add_child(row, "VisualElement", "", "jage-terrain-thumb jage-thumb");
        ui::Element& text = add_child(row, "VisualElement", "", "jage-grow");
        add_child(text, "Label", "", "jage-row__name", r.name);
        add_child(text, "Label", "", "jage-meta", std::to_string(r.index) + (r.texture.empty() ? " - no texture" : " - " + std::string(platform::file_name(r.texture))));
        ui::Element& star = add_child(row, "Button", "terrain-favourite-" + std::to_string(r.index), r.favourite ? "jage-seg jage-seg--on" : "jage-seg", "Fav");
        star.set_attribute("tooltip", r.favourite ? "Take it out of the favourites" : "Keep it at the top as a favourite");
        star.on_click = [this, name = r.name](ui::Element&) { toggle_favourite(name); };
        row.on_click = [this, index = r.index](ui::Element&) { refusal_.clear(); choose_terrain_layer(*s_, index); };
    }

    void open_mask(std::size_t next) {
        std::vector<std::string> tables;
        if (!terrain_layer_tables(*s_->project(), tables, refusal_)) {
            again();
            return;
        }
        if (tables.empty()) {
            refusal_ = "Set streaming.client.terrain_layers to a layer table first";
            again();
            return;
        }
        mask_project_ = s_->project_revision();
        table_index_ = next % tables.size();
        multiple_tables_ = tables.size() > 1;
        if (!s_->project()->resolved_root()->relative_of(tables[table_index_], table_, refusal_)) { again(); return; }
        editing_ = Editing::Mask;
        const CommandResult r = run("terrain.layer.mask", Value(Object{{"index", Value(static_cast<std::int64_t>(chosen_))}, {"table", Value(table_)}}));
        mask_ready_ = r.ok;
        if (!r.ok) return;
        mask_ = r.value.find("mask")->as_string();
        blend_ = core::json::write_line(*r.value.find("height_blend"));
        blend_.pop_back();
        depth_ = core::json::write_line(*r.value.find("depth"));
        depth_.pop_back();
        const double level = r.value.find("level")->as_double();
        level_ = level < 0 ? std::string() : core::json::write_line(Value(level));
        if (!level_.empty()) level_.pop_back();
    }
    void build_mask(ui::Element& head, ui::Element& root) {
        ui::Element& table = add_child(head, multiple_tables_ ? "Button" : "Label", "terrain-mask-table", "jage-grow", table_);
        if (multiple_tables_) {
            table.set_attribute("tooltip", "Show the next configured layer table");
            table.on_click = [this](ui::Element&) { open_mask(table_index_ + 1); };
        }
        ui::Element& cancel = add_child(head, "Button", "terrain-mask-cancel", "", "Cancel");
        cancel.on_click = [this](ui::Element&) { editing_ = Editing::None; refusal_.clear(); again(); };
        if (!mask_ready_) return;
        ui::Element& row = add_child(root, "VisualElement", "", "jage-toolbar");
        add_child(row, "Label", "", "jage-meta", "Mask");
        ui::Element& mask = add_child(row, "TextField", "terrain-mask", "jage-grow", mask_);
        mask.set_attribute("placeholder", "Image relative to table, empty for constants");
        mask.set_attribute("tooltip", "RGBA: metallic, occlusion, height, smoothness");
        mask.on_change = [this](ui::Element& e) { mask_ = e.text(); };
        ui::Element& relief = add_child(root, "VisualElement", "", "jage-toolbar");
        add_child(relief, "Label", "", "jage-meta", "Depth (m)");
        ui::Element& depth = add_child(relief, "TextField", "terrain-layer-depth", "jage-grow", depth_);
        depth.set_attribute("tooltip", "Metres between the mask's lowest and highest height near the camera, 0 for a flat layer");
        depth.on_change = [this](ui::Element& e) { depth_ = e.text(); };
        add_child(relief, "Label", "", "jage-meta", "Level");
        ui::Element& level = add_child(relief, "TextField", "terrain-layer-level", "jage-grow", level_);
        level.set_attribute("placeholder", "Mean");
        level.set_attribute("tooltip", "The mask's height, 0 to 1, that lies where physics stands. Empty takes the image's mean, so trodden earth sinks a little below it; give the earth's own height to keep it level");
        level.on_change = [this](ui::Element& e) { level_ = e.text(); };
        ui::Element& blend = add_child(root, "VisualElement", "", "jage-toolbar");
        add_child(blend, "Label", "", "jage-meta", "Height blend (all layers)");
        ui::Element& width = add_child(blend, "TextField", "terrain-height-blend", "jage-grow", blend_);
        width.set_attribute("tooltip", "0 for bilinear weights, up to 1 for a wider transition");
        width.on_change = [this](ui::Element& e) { blend_ = e.text(); };
        ui::Element& apply = add_child(blend, "Button", "terrain-mask-apply", "", "Apply");
        apply.on_click = [this](ui::Element&) {
            Value value, metres, level(-1.0);
            core::json::ParseError error;
            if (!core::json::parse(blend_, value, error) || !value.is_number()) { refusal_ = "Enter a blend depth from 0 to 1"; again(); return; }
            if (!core::json::parse(depth_, metres, error) || !metres.is_number()) { refusal_ = "Enter the layer's depth in metres, 0 to 1"; again(); return; }
            if (!level_.empty() && (!core::json::parse(level_, level, error) || !level.is_number())) { refusal_ = "Enter the height that lies on the ground, 0 to 1, or nothing"; again(); return; }
            if (run("terrain.layer.mask", Value(Object{{"index", Value(static_cast<std::int64_t>(chosen_))}, {"table", Value(table_)},
                                                       {"mask", Value(mask_)}, {"height_blend", std::move(value)}, {"depth", std::move(metres)}, {"level", std::move(level)}})).ok) editing_ = Editing::None;
        };
    }

    void apply_name() {
        const bool add = editing_ == Editing::Add;
        Object args;
        if (!add) args.emplace_back("index", Value(static_cast<std::int64_t>(chosen_)));
        args.emplace_back("name", Value(name_));
        const CommandResult r = run(add ? "terrain.layer.add" : "terrain.layer.rename", Value(std::move(args)));
        if (!r.ok) return;
        editing_ = Editing::None;
        if (const Value* layers = r.value.find("layers"); add && layers != nullptr && !layers->as_array().empty()) choose_terrain_layer(*s_, static_cast<std::uint32_t>(layers->as_array().size() - 1));
    }
    void move(std::size_t count, int by) {
        std::vector<std::size_t> order(count);
        for (std::size_t i = 0; i < count; ++i) order[i] = i;
        const std::size_t to = by < 0 ? chosen_ - 1 : chosen_ + 1;
        std::swap(order[chosen_], order[to]);
        Array a;
        for (const std::size_t i : order) a.emplace_back(Value(static_cast<std::int64_t>(i)));
        if (run("terrain.layer.reorder", Value(Object{{"order", Value(std::move(a))}})).ok) choose_terrain_layer(*s_, static_cast<std::uint32_t>(to));
    }

    struct Moved { std::string chunk, id, name, text; bool picked = false; };
    void build_moved(ui::Element& bar, ui::Element& root) {
        const bool checking = check_ != nullptr;
        ui::Element& check = checking ? add_child(bar, "Button", "terrain-moved-cancel", "", "Cancel")
                                      : add_icon_text_button(bar, "terrain-moved-check", Icon::Refresh, "Check", "List the objects whose ground moved since the first edit of this session");
        check.on_click = [this](ui::Element&) { if (check_ != nullptr) check_->cancel = true; else check_moved(); };
        const auto picked = static_cast<std::size_t>(std::count_if(moved_objects_.begin(), moved_objects_.end(), [](const Moved& m) { return m.picked; }));
        ui::Element& some = add_child(bar, "Button", "terrain-drop-picked", "", "Drop " + std::to_string(picked) + " to Terrain");
        some.set_enabled(picked != 0 && !checking);
        some.on_click = [this](ui::Element&) { drop([](const Moved& m) { return m.picked; }); };
        ui::Element& all = add_child(bar, "Button", "terrain-drop-all", "", "Drop All");
        all.set_enabled(!moved_objects_.empty() && !checking);
        all.on_click = [this](ui::Element&) { drop([](const Moved&) { return true; }); };
        if (checking) add_child(root, "Label", "terrain-moved-count", "jage-hint", count_text());
        if (moved_objects_.empty()) {
            if (checking) return;
            add_child(root, "Label", "terrain-moved-none", "jage-hint", checked_ ? "No object stands too high or too low." : "Check lists the objects that stand too high or too low after your terrain edits.");
            return;
        }
        ui::Element& list = add_child(root, "ListView", "terrain-moved", "jage-grow");
        list.on_bind_row = [this](ui::Element& row, std::size_t i) { bind_moved(row, i); };
        (void)list.configure_list(moved_objects_.size(), kLayerRow);
        list.refresh_items();
    }
    void bind_moved(ui::Element& row, std::size_t i) {
        row.clear_children();
        if (i >= moved_objects_.size()) return;
        const Moved& m = moved_objects_[i];
        row.set_name("terrain-moved-" + std::to_string(i));
        row.add_class("jage-row");
        ui::Element& pick = add_child(row, "Toggle", "terrain-pick-" + std::to_string(i));
        pick.set_checked(m.picked);
        pick.on_change = [this, i](ui::Element& e) { if (i < moved_objects_.size()) moved_objects_[i].picked = e.checked(); again(); };
        ui::Element& text = add_child(row, "VisualElement", "", "jage-grow");
        add_child(text, "Label", "", "jage-row__name", m.name);
        add_child(text, "Label", "", "jage-meta", m.text);
        ui::Element& select = add_child(row, "Button", "terrain-select-" + std::to_string(i), "jage-row__button", "Select");
        select.on_click = [this, i](ui::Element&) { select_moved(i); };
        ui::Element& one = add_child(row, "Button", "terrain-drop-" + std::to_string(i), "jage-row__button", "Drop to Terrain");
        one.on_click = [this, chunk = m.chunk, id = m.id](ui::Element&) { drop([&](const Moved& x) { return x.chunk == chunk && x.id == id; }); };
    }
    void build_plants(ui::Element& root) {
        grown_ = cells_grown(*s_);
        plants_ = suppressed_cells(*s_);
        if (plants_.empty()) {
            add_child(root, "Label", "terrain-plants-none", "jage-hint", grown_ == 0 ? "The scene view draws no vegetation cells in this world." : "Every planted cell around the view grows on the layer painted under it.");
            return;
        }
        std::uint64_t total = 0;
        for (const SuppressedRow& r : plants_) total += r.cells;
        add_child(root, "Label", "terrain-plants-count", "jage-hint", std::to_string(total) + " planted cells around the view grow nothing: their cover does not grow on the layer painted there.");
        ui::Element& list = add_child(root, "ListView", "terrain-plants", "jage-grow");
        list.on_bind_row = [this](ui::Element& row, std::size_t i) {
            row.clear_children();
            if (i >= plants_.size()) return;
            const SuppressedRow& r = plants_[i];
            row.set_name("terrain-plants-" + std::to_string(i));
            const std::string layer = r.layer_name.empty() ? "layer " + std::to_string(r.layer) : r.layer_name + " (" + std::to_string(r.layer) + ")";
            row.add_class("jage-row");
            ui::Element& text = add_child(row, "VisualElement", "", "jage-grow");
            add_child(text, "Label", "", "jage-row__name jage-selectable", r.chunk + " - cover " + std::to_string(r.type));
            add_child(text, "Label", "", "jage-meta jage-selectable", std::to_string(r.cells) + (r.cells == 1 ? " cell on " : " cells on ") + layer);
        };
        (void)list.configure_list(plants_.size(), kLayerRow);
        list.refresh_items();
    }

    void check_moved() {
        moved_objects_.clear();
        checked_ = false;
        refusal_.clear();
        check_ = check_moved_objects(*s_, refusal_);
        check_project_ = s_->project_revision();
        again();
    }
    std::string count_text() const {
        const std::uint64_t of = check_->of;
        return of == 0 ? "Looking for the objects" : "Looked at " + std::to_string(check_->looked) + " of " + std::to_string(of) + " objects";
    }
    void follow_check(ui::Element& root) {
        if (!check_->finished.load(std::memory_order_acquire)) {
            if (ui::Element* shown = root.find("terrain-moved-count")) if (const std::string text = count_text(); shown->text() != text) shown->set_text(text);
            return;
        }
        const std::shared_ptr<MovedCheck> done = std::exchange(check_, nullptr);
        checked_ = done->error.empty();
        refusal_ = done->error == "cancelled" ? std::string() : done->error;
        const auto metres = [](bool there, float h) { char t[32]; std::snprintf(t, sizeof t, "%.2f m", static_cast<double>(h)); return there ? std::string(t) : std::string("none"); };
        for (const terrain::GroundObject& o : done->objects) {
            if (o.has_ground && std::abs(o.y - o.after) <= 0.01f) continue;  // dropped already
            moved_objects_.push_back({o.chunk, o.id.str(), o.name, o.chunk + " - ground " + metres(o.had_ground, o.before) + " to " + metres(o.has_ground, o.after)});
        }
        again();
    }
    template <class Which>
    void drop(Which&& which) {
        Array objects;
        for (const Moved& m : moved_objects_) if (which(m)) objects.emplace_back(Value(Object{{"chunk", Value(m.chunk)}, {"id", Value(m.id)}}));
        if (objects.empty() || !run("terrain.drop", Value(Object{{"objects", Value(std::move(objects))}})).ok) return;
        std::erase_if(moved_objects_, which);
    }
    void select_moved(std::size_t i) {
        TerrainSubject at;
        if (i >= moved_objects_.size() || !terrain_subject(*s_, at, refusal_)) { again(); return; }
        const Moved& m = moved_objects_[i];
        const std::string name = at.world->name + "/" + m.chunk;
        OpenDocument* d = s_->world_editing() != nullptr ? s_->load_scene(name, false, refusal_) : s_->open_scene(name, refusal_);
        if (d != nullptr) { refusal_.clear(); s_->set_active(d->name); const scene::LocalId id = scene::LocalId::parse(m.id); s_->select({id}, id); }
        again();
    }

    struct SheetBox { double min_e = 0, max_e = 0, min_n = 0, max_n = 0; };
    struct MapView { double min_e = 0, max_e = 0, min_n = 0, max_n = 0; float scale = 1, ox = 0, oy = 0; bool valid = false; };

    static std::string format_num(double v) {
        char buf[48];
        std::snprintf(buf, sizeof buf, "%.2f", v);
        return buf;
    }
    static bool parse_num(const std::string& text, double& out) {
        if (text.empty()) return false;
        char* end = nullptr;
        out = std::strtod(text.c_str(), &end);
        return end != text.c_str() && *end == 0 && std::isfinite(out);
    }
    static Array split_paths(const std::string& text) {
        Array arr;
        std::size_t i = 0;
        while (i < text.size()) {
            const std::size_t sep = text.find_first_of(",;\n", i);
            std::string_view part(text.data() + i, (sep == std::string::npos ? text.size() : sep) - i);
            while (!part.empty() && std::isspace(static_cast<unsigned char>(part.front()))) part.remove_prefix(1);
            while (!part.empty() && std::isspace(static_cast<unsigned char>(part.back()))) part.remove_suffix(1);
            if (!part.empty()) arr.emplace_back(std::string(part));
            if (sep == std::string::npos) break;
            i = sep + 1;
        }
        return arr;
    }

    bool build_survey_args(Object& args, bool for_import, std::string& error) const {
        Array ground = split_paths(survey_ground_);
        if (ground.empty()) { error = "Enter at least one ground GeoTIFF or XYZ file or folder"; return false; }
        args.emplace_back("ground", Value(std::move(ground)));
        if (Array surface = split_paths(survey_surface_); !surface.empty()) args.emplace_back("surface", Value(std::move(surface)));
        if (!survey_crs_.empty()) {
            double crs = 0;
            if (!parse_num(survey_crs_, crs) || crs <= 0 || crs > 0xFFFFFFFFu || std::floor(crs) != crs) { error = "CRS must be a positive EPSG number"; return false; }
            args.emplace_back("crs", Value(static_cast<std::int64_t>(crs)));
        }
        if (!survey_origin_e_.empty() || !survey_origin_n_.empty()) {
            double oe = 0, on = 0;
            if (!parse_num(survey_origin_e_, oe) || !parse_num(survey_origin_n_, on)) { error = "Origin E and Origin N must both be numbers"; return false; }
            args.emplace_back("origin_east", Value(oe));
            args.emplace_back("origin_north", Value(on));
        }
        if (!survey_size_.empty()) {
            double sz = 0;
            if (!parse_num(survey_size_, sz) || sz <= 0) { error = "Size must be a positive number of metres"; return false; }
            args.emplace_back("size", Value(sz));
        }
        if (!survey_sample_.empty()) {
            double sp = 0;
            if (!parse_num(survey_sample_, sp) || sp <= 0) { error = "Sample spacing must be a positive number of metres"; return false; }
            args.emplace_back("sample", Value(sp));
        }
        if (!survey_ring_.empty()) {
            double rg = 0;
            if (!parse_num(survey_ring_, rg) || rg < 0) { error = "Ring must be a nonnegative number of metres"; return false; }
            args.emplace_back("ring", Value(rg));
        }
        if (!survey_convergence_.empty()) {
            double cv = 0;
            if (!parse_num(survey_convergence_, cv) || cv < -180.0 || cv > 180.0) { error = "Convergence must lie in [-180, 180] degrees"; return false; }
            args.emplace_back("convergence", Value(cv));
        }
        if (for_import) {
            args.emplace_back("world", Value(world_name_));
            if (!survey_credit_.empty()) args.emplace_back("credit", Value(survey_credit_));
            args.emplace_back("fill_gaps", Value(survey_fill_gaps_));
        }
        return true;
    }

    void run_survey_inspect() {
        refusal_.clear();
        Object args;
        if (!build_survey_args(args, false, refusal_)) { again(); return; }
        CommandResult r = s_->run("terrain.survey.inspect", Value(std::move(args)));
        if (r.later) {
            survey_inspect_pending_ = std::move(r);
            survey_summary_ = "Inspecting elevation sheets...";
            again();
            return;
        }
        apply_survey_inspect(r);
        again();
    }

    void run_survey_import() {
        refusal_.clear();
        Object args;
        if (!build_survey_args(args, true, refusal_)) { again(); return; }
        CommandResult r = s_->run("terrain.survey", Value(std::move(args)));
        if (r.later) {
            survey_import_pending_ = std::move(r);
            survey_summary_ = "Bringing in real place...";
            again();
            return;
        }
        apply_survey_import(r);
        again();
    }

    void apply_survey_inspect(const CommandResult& r) {
        if (!r.ok) { refusal_ = r.error; return; }
        refusal_.clear();
        survey_ground_boxes_.clear();
        survey_surface_boxes_.clear();
        const auto read_boxes = [](const Value* arr, std::vector<SheetBox>& dst) {
            if (arr == nullptr || arr->type() != Type::Array) return;
            for (const Value& s : arr->as_array()) {
                const Value *e0 = s.find("min_east"), *e1 = s.find("max_east"), *n0 = s.find("min_north"), *n1 = s.find("max_north");
                if (e0 && e1 && n0 && n1 && e0->is_number() && e1->is_number() && n0->is_number() && n1->is_number())
                    dst.push_back(SheetBox{e0->as_double(), e1->as_double(), n0->as_double(), n1->as_double()});
            }
        };
        read_boxes(r.value.find("ground_sheets"), survey_ground_boxes_);
        read_boxes(r.value.find("surface_sheets"), survey_surface_boxes_);
        if (const Value* crs = r.value.find("crs"); crs && crs->is_number() && crs->as_double() > 0)
            survey_crs_ = std::to_string(static_cast<std::uint64_t>(crs->as_double()));
        if (const Value* oe = r.value.find("origin_east"); oe && oe->is_number()) survey_origin_e_ = format_num(oe->as_double());
        if (const Value* on = r.value.find("origin_north"); on && on->is_number()) survey_origin_n_ = format_num(on->as_double());
        if (const Value* sz = r.value.find("size"); sz && sz->is_number() && sz->as_double() > 0) survey_size_ = format_num(sz->as_double());
        const double cx = r.value.find("count_x") ? r.value.find("count_x")->as_double() : 0;
        const double cz = r.value.find("count_z") ? r.value.find("count_z")->as_double() : 0;
        const double ts = r.value.find("tile_samples") ? r.value.find("tile_samples")->as_double() : 0;
        const double sp = r.value.find("sample") ? r.value.find("sample")->as_double() : 1;
        const double h0 = r.value.find("min_height") ? r.value.find("min_height")->as_double() : 0;
        const double h1 = r.value.find("max_height") ? r.value.find("max_height")->as_double() : 0;
        const double bytes = r.value.find("estimated_bytes") ? r.value.find("estimated_bytes")->as_double() : 0;
        char buf[256];
        std::snprintf(buf, sizeof buf, "EPSG:%s - %zu ground, %zu surface. Grid %.0f x %.0f (%u samples, %.2f m). Heights %.1f to %.1f m. ~%.1f MiB",
                      survey_crs_.empty() ? "?" : survey_crs_.c_str(), survey_ground_boxes_.size(), survey_surface_boxes_.size(),
                      cx, cz, static_cast<unsigned>(ts), sp, h0, h1, bytes / (1024.0 * 1024.0));
        survey_summary_ = buf;
    }

    void apply_survey_import(const CommandResult& r) {
        if (!r.ok) { refusal_ = r.error; return; }
        refusal_.clear();
        const double tiles = r.value.find("tiles") ? r.value.find("tiles")->as_double() : 0;
        const double trees = r.value.find("trees") && r.value.find("trees")->find("count") ? r.value.find("trees")->find("count")->as_double() : 0;
        const double blds = r.value.find("buildings") && r.value.find("buildings")->find("count") ? r.value.find("buildings")->find("count")->as_double() : 0;
        const double secs = r.value.find("seconds") ? r.value.find("seconds")->as_double() : 0;
        char buf[220];
        std::snprintf(buf, sizeof buf, "Brought in %.0f tile%s, %.0f tree%s and %.0f building%s in %.2f s",
                      tiles, tiles == 1 ? "" : "s", trees, trees == 1 ? "" : "s", blds, blds == 1 ? "" : "s", secs);
        survey_summary_ = buf;
    }

    MapView compute_map_view(const ui::Rect& r) const {
        MapView v;
        if (r.width <= 8 || r.height <= 8) return v;
        bool has = false;
        const auto include = [&](double e0, double e1, double n0, double n1) {
            if (!has) { v.min_e = e0; v.max_e = e1; v.min_n = n0; v.max_n = n1; has = true; }
            else { v.min_e = std::min(v.min_e, e0); v.max_e = std::max(v.max_e, e1); v.min_n = std::min(v.min_n, n0); v.max_n = std::max(v.max_n, n1); }
        };
        for (const SheetBox& b : survey_ground_boxes_) include(b.min_e, b.max_e, b.min_n, b.max_n);
        for (const SheetBox& b : survey_surface_boxes_) include(b.min_e, b.max_e, b.min_n, b.max_n);
        double oe = 0, on = 0, sz = 0, rg = 0;
        if (parse_num(survey_origin_e_, oe) && parse_num(survey_origin_n_, on) && parse_num(survey_size_, sz) && sz > 0) {
            (void)parse_num(survey_ring_, rg);
            rg = std::max(0.0, rg);
            include(oe - rg, oe + sz + rg, on - rg, on + sz + rg);
        }
        if (!has) return v;
        const double span_e = std::max(v.max_e - v.min_e, 1.0);
        const double span_n = std::max(v.max_n - v.min_n, 1.0);
        const double pad_e = span_e * 0.08, pad_n = span_n * 0.08;
        v.min_e -= pad_e; v.max_e += pad_e; v.min_n -= pad_n; v.max_n += pad_n;
        const float sx = (r.width - 12.0f) / static_cast<float>(v.max_e - v.min_e);
        const float sy = (r.height - 12.0f) / static_cast<float>(v.max_n - v.min_n);
        v.scale = std::min(sx, sy);
        v.ox = r.x + 6.0f + ((r.width - 12.0f) - static_cast<float>(v.max_e - v.min_e) * v.scale) * 0.5f;
        v.oy = r.y + 6.0f + ((r.height - 12.0f) - static_cast<float>(v.max_n - v.min_n) * v.scale) * 0.5f;
        v.valid = v.scale > 0;
        return v;
    }

    static ui::Rect map_rect(const MapView& v, double e0, double e1, double n0, double n1) {
        const float x0 = v.ox + static_cast<float>(e0 - v.min_e) * v.scale;
        const float x1 = v.ox + static_cast<float>(e1 - v.min_e) * v.scale;
        const float y0 = v.oy + static_cast<float>(v.max_n - n1) * v.scale;
        const float y1 = v.oy + static_cast<float>(v.max_n - n0) * v.scale;
        return ui::Rect{x0, y0, std::max(1.0f, x1 - x0), std::max(1.0f, y1 - y0)};
    }

    void paint_survey_map(ui::Element&, ui::DrawList& out, const ui::Rect& r) const {
        out.rect(r, ui::Color{0.10f, 0.12f, 0.15f, 1.0f});
        const MapView v = compute_map_view(r);
        if (!v.valid) return;
        const float bw[4] = {1, 1, 1, 1};
        for (const SheetBox& b : survey_ground_boxes_) {
            const ui::Rect sr = map_rect(v, b.min_e, b.max_e, b.min_n, b.max_n);
            out.rect(sr, ui::Color{0.20f, 0.48f, 0.44f, 0.35f});
            out.border(sr, ui::Color{0.35f, 0.72f, 0.66f, 0.85f}, bw);
        }
        for (const SheetBox& b : survey_surface_boxes_) {
            const ui::Rect sr = map_rect(v, b.min_e, b.max_e, b.min_n, b.max_n);
            out.border(sr, ui::Color{0.82f, 0.70f, 0.32f, 0.85f}, bw);
        }
        double oe = 0, on = 0, sz = 0, rg = 0;
        if (parse_num(survey_origin_e_, oe) && parse_num(survey_origin_n_, on) && parse_num(survey_size_, sz) && sz > 0) {
            if (parse_num(survey_ring_, rg) && rg > 0) {
                const ui::Rect rr = map_rect(v, oe - rg, oe + sz + rg, on - rg, on + sz + rg);
                out.border(rr, ui::Color{0.92f, 0.74f, 0.30f, 0.8f}, bw);
            }
            const ui::Rect cr = map_rect(v, oe, oe + sz, on, on + sz);
            const float cw[4] = {2, 2, 2, 2};
            out.rect(cr, ui::Color{0.30f, 0.60f, 0.96f, 0.22f});
            out.border(cr, ui::Color{0.42f, 0.72f, 1.0f, 1.0f}, cw);
            out.rect(ui::Rect{cr.x + cr.width - 4.0f, cr.y + cr.height - 4.0f, 8.0f, 8.0f}, ui::Color{0.85f, 0.94f, 1.0f, 1.0f});
        }
    }

    void pointer_survey_map(ui::Element& el, const ui::PointerEventRef& ev) {
        const ui::Rect r = el.box().world;
        const MapView v = compute_map_view(r);
        if (!v.valid) return;
        double oe = 0, on = 0, sz = 0;
        if (!parse_num(survey_origin_e_, oe) || !parse_num(survey_origin_n_, on) || !parse_num(survey_size_, sz) || sz <= 0) return;
        if (ev.kind == "down") {
            const ui::Rect cr = map_rect(v, oe, oe + sz, on, on + sz);
            const float hx = cr.x + cr.width, hy = cr.y + cr.height;
            if (std::abs(ev.x - hx) <= 10.0f && std::abs(ev.y - hy) <= 10.0f) {
                survey_drag_ = SurveyDrag::Resize;
            } else if (cr.contains(ev.x, ev.y)) {
                survey_drag_ = SurveyDrag::Move;
            } else {
                survey_drag_ = SurveyDrag::None;
                return;
            }
            drag_start_x_ = ev.x; drag_start_y_ = ev.y;
            drag_oe_ = oe; drag_on_ = on; drag_sz_ = sz;
        } else if (ev.kind == "move" && survey_drag_ != SurveyDrag::None) {
            const double de = static_cast<double>(ev.x - drag_start_x_) / static_cast<double>(v.scale);
            const double dn = -static_cast<double>(ev.y - drag_start_y_) / static_cast<double>(v.scale);
            if (survey_drag_ == SurveyDrag::Move) {
                survey_origin_e_ = format_num(drag_oe_ + de);
                survey_origin_n_ = format_num(drag_on_ + dn);
            } else {
                const double delta = std::max(de, -dn);
                survey_size_ = format_num(std::max(16.0, drag_sz_ + delta));
            }
            again();
        } else if (ev.kind == "up") {
            survey_drag_ = SurveyDrag::None;
        }
    }

    void build_survey(ui::Element& bar, ui::Element& root, const TerrainSubject& at) {
        if (survey_world_ != world_name_) {
            survey_world_ = world_name_;
            const scene::WorldSurvey& sv = at.doc().terrain().survey;
            if (sv.set) {
                survey_crs_ = std::to_string(sv.crs);
                survey_origin_e_ = format_num(sv.origin_east);
                survey_origin_n_ = format_num(sv.origin_north);
                survey_convergence_ = format_num(sv.convergence);
                survey_credit_ = sv.credit;
                if (at.doc().grid().count_x > 0 && at.doc().grid().cell > 0)
                    survey_size_ = format_num(static_cast<double>(at.doc().grid().count_x) * at.doc().grid().cell);
            }
        }
        const bool busy = static_cast<bool>(survey_inspect_pending_.later) || static_cast<bool>(survey_import_pending_.later);
        ui::Element& inspect_btn = add_child(bar, "Button", "terrain-survey-inspect", "", "Inspect");
        inspect_btn.set_attribute("tooltip", "Inspect sheet projections, coverage and estimated world layout without writing files");
        inspect_btn.set_enabled(!busy);
        inspect_btn.on_click = [this](ui::Element&) { run_survey_inspect(); };
        ui::Element& run_btn = add_child(bar, "Button", "terrain-survey-run", "", "Bring In");
        run_btn.set_attribute("tooltip", "Stream elevation sheets into world terrain tiles, survey tree chunks and building outlines");
        run_btn.set_enabled(!busy);
        run_btn.on_click = [this](ui::Element&) { run_survey_import(); };

        const auto field_row = [&](const char* label, const char* id, const char* placeholder, std::string& store) {
            ui::Element& row = add_child(root, "VisualElement", "", "jage-toolbar");
            add_child(row, "Label", "", "jage-meta", label);
            ui::Element& tf = add_child(row, "TextField", id, "jage-grow", store);
            tf.set_attribute("placeholder", placeholder);
            tf.on_change = [&store](ui::Element& e) { store = e.text(); };
        };
        field_row("Ground", "terrain-survey-ground", "GeoTIFF or XYZ files or folder", survey_ground_);
        field_row("Surface", "terrain-survey-surface", "Optional surface files or folder for trees and buildings", survey_surface_);

        const auto mini = [&](ui::Element& row, const char* label, const char* id, const char* placeholder, std::string& store) {
            add_child(row, "Label", "", "jage-meta", label);
            ui::Element& tf = add_child(row, "TextField", id, "jage-grow", store);
            tf.set_attribute("placeholder", placeholder);
            tf.on_change = [&store](ui::Element& e) { store = e.text(); };
        };
        auto& grid = add_child(root, "VisualElement", "", "jage-toolbar");
        mini(grid, "CRS", "terrain-survey-crs", "Auto EPSG", survey_crs_);
        mini(grid, "Conv (deg)", "terrain-survey-convergence", "0", survey_convergence_);
        auto& spacing = add_child(root, "VisualElement", "", "jage-toolbar");
        mini(spacing, "Sample (m)", "terrain-survey-sample", "1", survey_sample_);
        mini(spacing, "Ring (m)", "terrain-survey-ring", "0", survey_ring_);

        ui::Element& row_crop = add_child(root, "VisualElement", "", "jage-toolbar");
        const auto crop_field = [&](const char* label, const char* id, const char* placeholder, std::string& store) {
            add_child(row_crop, "Label", "", "jage-meta", label);
            ui::Element& tf = add_child(row_crop, "TextField", id, "jage-grow", store);
            tf.set_attribute("placeholder", placeholder);
            tf.on_change = [this, &store](ui::Element& e) { store = e.text(); again(); };
        };
        crop_field("Origin E", "terrain-survey-origin-east", "Auto", survey_origin_e_);
        crop_field("Origin N", "terrain-survey-origin-north", "Auto", survey_origin_n_);
        crop_field("Size (m)", "terrain-survey-size", "Auto", survey_size_);

        ui::Element& row_credit = add_child(root, "VisualElement", "", "jage-toolbar");
        add_child(row_credit, "Label", "", "jage-meta", "Credit");
        ui::Element& cred = add_child(row_credit, "TextField", "terrain-survey-credit", "jage-grow", survey_credit_);
        cred.set_attribute("placeholder", "Source attribution line for build notices and credits.json");
        cred.on_change = [this](ui::Element& e) { survey_credit_ = e.text(); };
        ui::Element& fill = add_child(row_credit, "Toggle", "terrain-survey-fill-gaps");
        fill.set_checked(survey_fill_gaps_);
        fill.on_change = [this](ui::Element& e) { survey_fill_gaps_ = e.checked(); };
        add_child(row_credit, "Label", "", "jage-meta", "Fill gaps");

        ui::Element& map = add_child(root, "VisualElement", "terrain-survey-map", "jage-survey-map");
        map.set_picking(true);
        map.set_attribute("tooltip", "Drag inside the crop box to move origin, or drag the bottom-right handle to resize");
        map.on_paint = [this](ui::Element& el, ui::DrawList& out, const ui::Rect& r) { paint_survey_map(el, out, r); };
        map.on_pointer = [this](ui::Element& el, const ui::PointerEventRef& ev) { pointer_survey_map(el, ev); };

        add_child(root, "Label", "terrain-survey-summary", "jage-meta jage-selectable",
                  survey_summary_.empty() ? "Inspect elevation sheets to preview coverage, then click Bring In." : survey_summary_);

        survey_preview_rev_ = survey_preview_revision(*s_, world_name_);
        if (has_survey_preview(*s_, world_name_)) {
            add_child(root, "Label", "terrain-survey-legend", "jage-meta", "Elevation (low to high) - green to light grey");
            ui::Element& preview = add_child(root, "Image", "terrain-survey-preview", "jage-survey-preview");
            preview.set_attribute("src", "survey-preview:" + world_name_);
        }
    }

    enum class Editing : std::uint8_t { None, Add, Rename, Mask };
    enum class SurveyDrag : std::uint8_t { None, Move, Resize };
    std::string mask_, blend_, depth_, level_, table_;
    std::size_t table_index_ = 0;
    std::uint64_t mask_project_ = 0;
    bool multiple_tables_ = false, mask_ready_ = false;
    Session* s_ = nullptr;
    enum class Tab : std::uint8_t { Layers, Moved, Plants, Survey };
    Tab tab_ = Tab::Layers;
    bool checked_ = false;
    std::uint64_t grown_ = 0;
    std::vector<SuppressedRow> plants_;
    Editing editing_ = Editing::None;
    std::string search_, name_, refusal_, world_name_;
    std::vector<TerrainLayerRow> rows_;
    std::uint32_t chosen_ = 0, changes_ = 0;
    std::size_t failed_writes_ = 0;
    bool hover_ = false;
    float at_x_ = 0, at_z_ = 0;
    std::vector<Moved> moved_objects_;
    std::shared_ptr<MovedCheck> check_;  // while it runs
    std::uint64_t check_project_ = 0;
    std::string survey_world_, survey_ground_, survey_surface_, survey_crs_, survey_origin_e_, survey_origin_n_, survey_size_;
    std::string survey_sample_ = "1", survey_ring_, survey_convergence_ = "0", survey_credit_, survey_summary_;
    bool survey_fill_gaps_ = false;
    std::vector<SheetBox> survey_ground_boxes_, survey_surface_boxes_;
    SurveyDrag survey_drag_ = SurveyDrag::None;
    float drag_start_x_ = 0, drag_start_y_ = 0;
    double drag_oe_ = 0, drag_on_ = 0, drag_sz_ = 0;
    CommandResult survey_inspect_pending_, survey_import_pending_;
    std::uint64_t survey_preview_rev_ = 0;
};
}  // namespace

std::unique_ptr<Panel> make_terrain_panel() { return std::make_unique<TerrainPanel>(); }

}  // namespace jage::editor
