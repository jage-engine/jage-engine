// Sprite sheet edits of a texture's import settings: sprite.slice and sprite.rename (manual 46).
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "asset_text.hpp"
#include "edit_step.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/assets/sprite_atlas.hpp"
#include "jage/assets/texture.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/asset_references.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/renderer/sorting_layers.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/transform.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

// [a, b] of whole numbers, or the fallback when absent
bool pair_arg(const CommandArgs& a, std::string_view key, std::uint32_t fallback, std::uint32_t min, std::uint32_t (&out)[2], std::string& error) {
    const Value* v = a.get(key);
    if (v == nullptr) { out[0] = out[1] = fallback; return true; }
    if (v->type() != Type::Array || v->as_array().size() != 2) { error = std::string(key) + ": [x, y] of whole numbers"; return false; }
    for (std::size_t i = 0; i < 2; ++i) {
        const Value& n = v->as_array()[i];
        if (n.type() != Type::Int || n.as_int() < min || n.as_int() > 65535) { error = std::string(key) + ": [x, y] of whole numbers " + std::to_string(min) + " to 65535"; return false; }
        out[i] = static_cast<std::uint32_t>(n.as_int());
    }
    return true;
}

struct Sheet { std::shared_ptr<const assets::AssetRecord> record; Value settings; };
bool find_sheet(Session& s, const std::string& path, Sheet& out, std::string& error) {
    assets::Database* db = s.assets();
    if (db == nullptr) { error = "no asset database"; return false; }
    out.record = db->find_path(path);
    const auto manifest = db->manifest_snapshot();
    const assets::ManifestEntry* me = out.record != nullptr && manifest ? manifest->find(out.record->id) : nullptr;
    if (me == nullptr) { error = "no asset at " + path; return false; }
    if (out.record->kind != assets::Kind::Texture) { error = path + " is no texture"; return false; }
    out.settings = me->settings.type() == Type::Object ? me->settings : Value(Object{});
    return true;
}
std::string stem_of(std::string_view path) {
    const std::size_t slash = path.find_last_of('/');
    std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    if (const std::size_t dot = name.find_last_of('.'); dot != std::string_view::npos && dot > 0) name = name.substr(0, dot);
    return std::string(name);
}

CommandResult sprite_slice(Session& s, const CommandArgs& a) {
    const auto hold = s.asset_lock();
    const std::string path = a.str("path");
    Sheet sheet;
    std::string error;
    if (!find_sheet(s, path, sheet, error)) return CommandResult::fail(error);
    const std::string mode = a.str("mode", "grid");
    if (const Value* v = a.get("mode"); v != nullptr && (v->type() != Type::String || (mode != "grid" && mode != "alpha")))
        return CommandResult::fail("mode must be grid or alpha");
    for (const char* key : {"preview", "diagonals"}) {
        if (const Value* value = a.get(key); value != nullptr && value->type() != Type::Bool)
            return CommandResult::fail(std::string(key) + " must be true or false");
    }
    assets::SpriteGrid grid;
    assets::SpriteAlpha alpha;
    if (mode == "alpha") {
        for (const char* key : {"cell", "offset", "spacing", "skip_empty"})
            if (a.get(key) != nullptr) return CommandResult::fail(std::string(key) + " is only valid in grid mode");
        std::uint64_t threshold = 1;
        if (const Value* v = a.get("threshold"); v != nullptr && !v->is_number())
            return CommandResult::fail("threshold must be an integer from 1 to 255");
        if (!a.whole("threshold", 1, 1, 255, threshold, error)) return CommandResult::fail(error);
        alpha.threshold = static_cast<std::uint8_t>(threshold);
        alpha.diagonals = a.flag("diagonals", true);
    } else {
        if (a.get("threshold") || a.get("diagonals")) return CommandResult::fail("threshold and diagonals require alpha mode");
        std::uint32_t cell[2], offset[2], spacing[2];
        if (a.get("cell") == nullptr) return CommandResult::fail("cell missing");
        if (!pair_arg(a, "cell", 0, 1, cell, error) || !pair_arg(a, "offset", 0, 0, offset, error) || !pair_arg(a, "spacing", 0, 0, spacing, error)) return CommandResult::fail(error);
        grid.cell_width = cell[0]; grid.cell_height = cell[1];
        grid.offset_x = offset[0]; grid.offset_y = offset[1];
        grid.spacing_x = spacing[0]; grid.spacing_y = spacing[1];
        grid.skip_empty = a.flag("skip_empty", true);
    }
    if (const Value* p = a.get("pivot")) {
        const auto coordinate_ok = [](const Value& v) { return v.is_number() && std::isfinite(v.as_double()) && std::fabs(v.as_double()) <= static_cast<double>(assets::kMaxPivot); };
        if (p->type() != Type::Array || p->as_array().size() != 2 || !coordinate_ok(p->as_array()[0]) || !coordinate_ok(p->as_array()[1])) return CommandResult::fail("pivot: [x, y] of numbers -1000..1000");
        grid.pivot = assets::Vec2{static_cast<float>(p->as_array()[0].as_double()), static_cast<float>(p->as_array()[1].as_double())};
    }
    alpha.pivot = grid.pivot;
    assets::Database& db = *s.assets();
    assets::Image image;
    assets::TextureRole role = assets::TextureRole::Color;
    if (!sheet.record->imported || !assets::read_texture_image(db, sheet.record->id, image, role)) return CommandResult::fail(path + " has not imported");
    std::vector<assets::SpriteDef> sprites;
    const std::string stem = stem_of(path);
    const bool sliced = mode == "alpha" ? assets::slice_sprite_alpha(image, stem, alpha, sprites, error)
                                        : assets::slice_sprite_grid(image, stem, grid, sprites, error);
    if (!sliced) return CommandResult::fail(error);
    assets::write_sprite_settings(assets::SpriteMode::Multiple, sprites, sheet.settings);
    const bool preview = a.flag("preview");
    if (!preview) {
        EditStep step(s, "Slice " + path);
        if (!step.import_settings(sheet.record->id, error)) return CommandResult::fail(error);
        if (!db.set_entry_settings(sheet.record->id, std::move(sheet.settings))) return CommandResult::fail("no asset at " + path);
        if (!step.done(error)) return CommandResult::fail(error);
    }
    Array names;
    names.reserve(sprites.size());
    for (auto& d : sprites) names.emplace_back(std::move(d.name));
    Object o;
    o.emplace_back("path", Value(path));
    o.emplace_back("count", Value(static_cast<std::int64_t>(sprites.size())));
    o.emplace_back("sprites", Value(std::move(names)));
    if (preview) {
        o.emplace_back("regions", std::move(*sheet.settings.find("sprites")));
        return CommandResult::success(Value(std::move(o)));
    }
    return import_again(s, {path}, CommandResult::success(Value(std::move(o))));
}

CommandResult sprite_rename(Session& s, const CommandArgs& a) {
    const auto hold = s.asset_lock();
    const std::string path = a.str("path"), from = a.str("from"), to = a.str("to");
    Sheet sheet;
    std::string error;
    if (!find_sheet(s, path, sheet, error)) return CommandResult::fail(error);
    if (!assets::rename_sprite_in_settings(sheet.settings, from, to, error)) return CommandResult::fail(error);
    assets::Database& db = *s.assets();
    const std::string to_name = assets::sprite_subasset_name(to), from_name = assets::sprite_subasset_name(from);
    if (const auto manifest = db.manifest_snapshot(); manifest != nullptr) {
        if (const assets::ManifestEntry* me = manifest->find(sheet.record->id))
            for (const assets::SubAssetAlias& alias : me->aliases)
                if (alias.name == to_name && alias.of != from_name) return CommandResult::fail("the name " + to + " is the alias of " + alias.of + ": references saved against it reach that sprite");
    }
    EditStep step(s, "Rename Sprite " + from);
    if (!step.import_settings(sheet.record->id, error)) return CommandResult::fail(error);
    if (!db.rename_subasset(sheet.record->id, std::move(sheet.settings), assets::sprite_subasset_name(from), assets::sprite_subasset_name(to))) return CommandResult::fail("no asset at " + path);
    if (!step.done(error)) return CommandResult::fail(error);
    Object o;
    o.emplace_back("path", Value(path));
    o.emplace_back("from", Value(from));
    o.emplace_back("to", Value(to));
    o.emplace_back("alias", Value(assets::AssetId::sub(sheet.record->id, assets::sprite_subasset_name(from)).str()));
    o.emplace_back("id", Value(assets::AssetId::sub(sheet.record->id, assets::sprite_subasset_name(to)).str()));
    return import_again(s, {path}, CommandResult::success(Value(std::move(o))));
}

// --- ordinary pictures given to a sprite field (manual 46, "Own pictures on a sprite field") -----------------------------

struct NewSprite { assets::AssetId id; std::string path; Value before, after; bool named = false; };  // `named`: the scene names it already
struct NewSprites {
    std::vector<NewSprite> pictures;
    std::string document;               // where the field is, as asset.users names it
    std::string undo_companion = "the field";
    std::size_t mark = 0, newest = 0;   // the undo steps before and after the assignment
    std::uint64_t project = 0;
    bool playing = false;
};

void gather_ids(const Value& v, std::vector<assets::AssetId>& out) {
    if (v.type() == Type::Array) { for (const Value& e : v.as_array()) gather_ids(e, out); return; }
    if (v.type() != Type::String || v.as_string().size() != 16) return;
    if (const assets::AssetId id = assets::AssetId::parse(v.as_string()); id.valid() && std::ranges::find(out, id) == out.end()) out.push_back(id);
}
bool names_id(const Value& v, const std::string& id) {
    if (v.type() == Type::String) return v.as_string() == id;
    if (v.type() == Type::Array) return std::ranges::any_of(v.as_array(), [&](const Value& e) { return names_id(e, id); });
    return v.type() == Type::Object && std::ranges::any_of(v.as_object(), [&](const auto& m) { return names_id(m.second, id); });
}
bool names_id(const scene::Document& d, const std::string& id) {
    for (const auto& [name, v] : d.singletons()) if (names_id(v, id)) return true;
    for (const scene::LocalId at : d.all()) {
        const scene::Entity* e = d.find(at);
        if (e == nullptr) continue;
        for (const auto& [type, v] : e->components) if (names_id(v, id)) return true;
        if (e->prefab != nullptr && std::ranges::any_of(e->prefab->overrides, [&](const scene::Override& o) { return names_id(o.value, id); })) return true;
    }
    return false;
}

// The look an ordinary texture has without a key, where sprite mode has another one.
Value kept_for_others(const NewSprite& p) {
    Value next = p.before;
    next.set("sprite_mode", Value("single"));
    for (const char* key : {"pixels_per_unit", "pivot", "border"}) if (const Value* v = p.after.find(key)) next.set(key, *v);
    for (const auto& [key, value] : {std::pair<const char*, Value>{"mipmaps", Value(true)}, {"wrap_u", Value("repeat")}, {"wrap_v", Value("repeat")}, {"alpha_dilate", Value(false)}})
        if (next.find(key) == nullptr) next.set(key, value);
    if (const assets::TextureRole role = assets::detect_role(p.path); role != assets::TextureRole::Color && next.find("role") == nullptr) next.set("role", Value(std::string(assets::role_name(role))));
    return next;
}
bool same(const Value& a, const Value& b) { return core::json::write(a) == core::json::write(b); }

bool turn_settings(Session& s, const std::vector<NewSprite>& pictures, std::string& error) {
    const auto hold = s.asset_lock();
    EditStep step(s, pictures.size() == 1 ? "Make " + std::string(platform::file_name(pictures.front().path)) + " a Sprite" : "Make Sprites");
    for (const NewSprite& p : pictures) {
        if (!step.import_settings(p.id, error)) return false;
        if (!s.assets()->set_entry_settings(p.id, p.after)) { error = "no asset at " + p.path; return false; }
    }
    return step.done(error);
}

// The users are known: a picture somebody else draws keeps the look it has there, the Console says it, and the imports run.
void finish_sprites(Session& s, const NewSprites& made, const AssetUsers& found) {
    assets::Database* db = s.assets();
    if (db == nullptr || s.project_revision() != made.project) return;
    const bool unknown = !found.error.empty() || found.cancelled;
    std::vector<NewSprite> kept;
    std::vector<std::string> paths;
    for (const NewSprite& p : made.pictures) {
        const auto manifest = db->manifest_snapshot();
        const assets::ManifestEntry* me = manifest != nullptr ? manifest->find(p.id) : nullptr;
        if (me == nullptr || !same(me->settings, p.after)) continue;  // taken back or changed meanwhile
        std::vector<std::string> users;
        for (const AssetUser& u : found.users)
            if (u.asset == p.path && (u.user != made.document || p.named) && !assets::is_sprite_atlas_path(u.user) && std::ranges::find(users, u.user) == users.end()) users.push_back(u.user);
        std::string line = p.path + " is a sprite now: its import setting sprite_mode went from none to single.";
        if (!made.playing) line += " Undo takes it back together with " + made.undo_companion + ".";
        const std::string look = "the mipmaps, the filter and the repeating edges of an ordinary texture";
        if (unknown) line += " JAGE could not look where else it is used, so it keeps " + look + ".";
        else if (!users.empty()) line += " " + users.front() + (users.size() == 1 ? " uses it too" : " and " + std::to_string(users.size() - 1) + " more use it too") + ", so it keeps " + look + ".";
        if (unknown || !users.empty()) { kept.push_back(p); kept.back().after = kept_for_others(p); }
        paths.push_back(p.path);
        s.log(core::Severity::Info, "assets", line);
    }
    if (paths.empty()) return;
    std::string error;
    if (!kept.empty()) {
        const bool alone = s.playing() == made.playing && s.undo_mark() == made.newest;  // nobody edited meanwhile
        if (!turn_settings(s, kept, error)) s.log(core::Severity::Warning, "assets", error);
        else if (alone) s.join_undo(made.mark);
    }
    if (const CommandResult r = import_again(s, std::move(paths), CommandResult::success()); !r.ok) s.log(core::Severity::Warning, "assets", r.error);
}
}  // namespace

bool becomes_sprite(const assets::AssetRecord& r, const assets::Manifest* manifest) {
    const assets::ManifestEntry* me = manifest != nullptr ? manifest->find(r.id) : nullptr;
    if (me == nullptr || !r.error.empty() || !assets::sprite_picture(r.path) || me->settings.find("_package") != nullptr) return false;
    const Value* cube = me->settings.find("cube_mapping");
    return assets::sprite_mode_of(&me->settings) == assets::SpriteMode::None && (cube == nullptr || (cube->type() == Type::String && cube->as_string() == "none"));
}

CommandResult set_with_sprites(Session& s, const Value& given, const std::function<CommandResult()>& set, std::string_view undo_companion) {
    assets::Database* db = s.assets();
    if (db == nullptr || s.project() == nullptr || s.active() == nullptr) return set();
    const auto made = std::make_shared<NewSprites>();
    made->undo_companion = undo_companion.empty() ? std::string("the field") : std::string(undo_companion);
    std::string error;
    {
        const auto hold = s.asset_lock();
        const auto manifest = db->manifest_snapshot();
        std::vector<assets::AssetId> ids;
        gather_ids(given, ids);
        for (const assets::AssetId id : ids) {
            const auto record = db->find(id);
            if (record == nullptr || !becomes_sprite(*record, manifest.get())) continue;
            const Value& now = manifest->find(record->id)->settings;
            NewSprite p{record->id, record->path, now.type() == Type::Object ? now : Value(Object{}), {}, names_id(*s.active()->doc, record->id.str())};
            std::string unread;  // a scan names a setting that does not read
            p.after = assets::new_picture_settings(s.project()->settings(), unread);
            if (p.after.type() != Type::Object) p.after = Value(Object{});
            for (const auto& [key, value] : p.before.as_object()) p.after.set(key, value);
            p.after.set("sprite_mode", Value("single"));
            if (!assets::validate_texture_setting(*db, *record, "sprite_mode", p.after, error)) return CommandResult::fail(p.path + " cannot become a sprite: " + error);
            made->pictures.push_back(std::move(p));
        }
    }
    if (made->pictures.empty()) return set();
    made->document = text_refs::document_user_path(s, *s.active());
    made->project = s.project_revision();
    made->playing = s.playing();
    made->mark = s.undo_mark();
    if (!turn_settings(s, made->pictures, error)) return CommandResult::fail(error);
    const std::size_t turned = s.undo_mark();
    CommandResult r = set();
    if (!r.ok) {
        if (turned == made->mark + 1 && s.undo_mark() == turned) (void)s.undo();
        return r;
    }
    s.join_undo(made->mark);
    made->newest = s.undo_mark();
    std::vector<std::string> paths;
    for (const NewSprite& p : made->pictures) paths.push_back(p.path);
    if (r.value.type() == Type::Object) r.value.set("made_sprites", Value(Array(paths.begin(), paths.end())));
    const auto then = [made](Session& to, const AssetUsers& found) { finish_sprites(to, *made, found); };
    if (s.files_running().empty()) find_asset_users(s, paths, true, then);
    else { AssetUsers unknown; unknown.error = s.files_running(); then(s, unknown); }
    return r;
}

namespace {
// --- sorting layers: project.json settings.sprites.sorting_layers (manual 46, "Sorting layers") ---------------------------

Value layers_value(const renderer::SpriteSettings& st) {
    Array layers;
    for (std::size_t i = 0; i < st.sorting_layers.size(); ++i) {
        Object o;
        o.emplace_back("id", Value(static_cast<std::int64_t>(st.sorting_layers[i].id)));
        o.emplace_back("name", Value(st.sorting_layers[i].name));
        o.emplace_back("rank", Value(static_cast<std::int64_t>(i)));
        layers.emplace_back(std::move(o));
    }
    Object o;
    o.emplace_back("layers", Value(std::move(layers)));
    o.emplace_back("transparency_sort", Value(std::string(renderer::transparency_sort_name(st.transparency_sort))));
    return Value(std::move(o));
}
bool read_layers(Session& s, renderer::SpriteSettings& out, std::string& error) {
    if (std::string later; s.outside_step_refusal().empty()) (void)s.take_project_from_disk(later);  // a refusal comes with the write
    const Value& settings = s.project()->settings();
    return renderer::parse_sprite_settings(settings.type() == Type::Object ? settings.find("sprites") : nullptr, out, error);
}
bool layer_id(const CommandArgs& a, std::uint32_t& out, std::string& error) {
    std::uint64_t id = 0;
    if (a.get("id") == nullptr) { error = "id: the sorting layer's id"; return false; }
    if (!a.whole("id", 0, 0, 0xFFFFFFFFull, id, error)) return false;
    out = static_cast<std::uint32_t>(id);
    return true;
}
// The new table into settings.sprites, checked by its reader, saved and the views told, one undo step.
CommandResult write_layers(Session& s, renderer::SpriteSettings next) {
    EditStep step(s, "Edit Sorting Layers");
    Value& settings = step.project();
    const Value before = settings.find("sprites") != nullptr ? *settings.find("sprites") : Value();
    Value after = before.type() == Type::Object ? before : Value(Object{});
    const Value written = renderer::write_sprite_settings(next);
    for (const char* key : {"sorting_layers", "next_sorting_layer_id"})
        if (const Value* v = written.find(key)) after.set(key, *v);
    std::string error;
    renderer::SpriteSettings checked;
    if (!renderer::parse_sprite_settings(&after, checked, error)) return CommandResult::fail(error);
    settings.set("sprites", after);
    if (!step.done(error)) return CommandResult::fail(error);
    s.sprite_settings_changed();
    Value v = layers_value(checked);
    v.set("save", s.project_save_result());
    return CommandResult::success(std::move(v));
}
const renderer::SortingLayer* named_layer(const renderer::SpriteSettings& st, std::uint32_t id, std::string& error) {
    const renderer::SortingLayer* l = st.find(id);
    if (l == nullptr) error = "no sorting layer with id " + std::to_string(id);
    return l;
}

CommandResult sorting_layers_list(Session& s, const CommandArgs&) {
    renderer::SpriteSettings st;
    std::string error;
    if (!read_layers(s, st, error)) return CommandResult::fail(error);
    return CommandResult::success(layers_value(st));
}

CommandResult sorting_layers_add(Session& s, const CommandArgs& a) {
    renderer::SpriteSettings st;
    std::string error;
    if (!read_layers(s, st, error)) return CommandResult::fail(error);
    const std::string name = a.str("name");
    if (name.empty()) return CommandResult::fail("name: the new layer's name");
    if (st.sorting_layers.size() >= renderer::kMaxSortingLayers) return CommandResult::fail("a project has at most 255 sorting layers");
    std::uint64_t index = 0;
    if (!a.whole("index", st.sorting_layers.size(), 0, st.sorting_layers.size(), index, error)) return CommandResult::fail(error);
    if (st.next_sorting_layer_id > 0xFFFFFFFFull) return CommandResult::fail("no sorting layer id is left: every id up to 4294967295 was given once");
    // ids are never reused: the table's high-water mark stays above every id it ever listed
    const auto id = static_cast<std::uint32_t>(st.next_sorting_layer_id++);
    st.sorting_layers.insert(st.sorting_layers.begin() + static_cast<std::ptrdiff_t>(index), renderer::SortingLayer{id, name});
    CommandResult r = write_layers(s, std::move(st));
    if (r.ok) r.value.set("id", Value(static_cast<std::int64_t>(id)));
    return r;
}

CommandResult sorting_layers_rename(Session& s, const CommandArgs& a) {
    renderer::SpriteSettings st;
    std::string error;
    std::uint32_t id = 0;
    if (!read_layers(s, st, error) || !layer_id(a, id, error)) return CommandResult::fail(error);
    if (named_layer(st, id, error) == nullptr) return CommandResult::fail(error);
    if (id == 0) return CommandResult::fail("Default (id 0) keeps its name");
    const std::string name = a.str("name");
    if (name.empty()) return CommandResult::fail("name: the layer's new name");
    for (renderer::SortingLayer& l : st.sorting_layers) if (l.id == id) l.name = name;
    return write_layers(s, std::move(st));
}

CommandResult sorting_layers_move(Session& s, const CommandArgs& a) {
    renderer::SpriteSettings st;
    std::string error;
    std::uint32_t id = 0;
    std::uint64_t index = 0;
    if (!read_layers(s, st, error) || !layer_id(a, id, error)) return CommandResult::fail(error);
    if (named_layer(st, id, error) == nullptr) return CommandResult::fail(error);
    if (a.get("index") == nullptr) return CommandResult::fail("index: the layer's new rank");
    if (!a.whole("index", 0, 0, st.sorting_layers.size() - 1, index, error)) return CommandResult::fail(error);
    const auto at = std::find_if(st.sorting_layers.begin(), st.sorting_layers.end(), [id](const renderer::SortingLayer& l) { return l.id == id; });
    renderer::SortingLayer moved = *at;
    st.sorting_layers.erase(at);
    st.sorting_layers.insert(st.sorting_layers.begin() + static_cast<std::ptrdiff_t>(index), std::move(moved));
    return write_layers(s, std::move(st));
}

CommandResult sorting_layers_remove(Session& s, const CommandArgs& a) {
    renderer::SpriteSettings st;
    std::string error;
    std::uint32_t id = 0;
    if (!read_layers(s, st, error) || !layer_id(a, id, error)) return CommandResult::fail(error);
    if (named_layer(st, id, error) == nullptr) return CommandResult::fail(error);
    if (id == 0) return CommandResult::fail("Default (id 0) cannot be removed");
    // components keep the id and draw as Default, reported once per world
    std::erase_if(st.sorting_layers, [id](const renderer::SortingLayer& l) { return l.id == id; });
    return write_layers(s, std::move(st));
}

// A Sliced or Tiled renderer's size set to its sprite's own size in units: the rect over the pixels per unit (one undo step).
CommandResult sprite_reset_size(Session& s, const CommandArgs& a) {
    if (s.active() == nullptr) return CommandResult::fail("no active scene");
    const std::string arg = a.str("id");
    const scene::LocalId id = arg.empty() || arg == "primary" ? s.primary() : scene::LocalId::parse(arg);
    const scene::Entity* e = s.active()->doc->find(id);
    if (e == nullptr) return CommandResult::fail("no entity " + arg);
    const auto it = e->components.find("SpriteRenderer");
    if (it == e->components.end()) return CommandResult::fail("the entity has no SpriteRenderer");
    const Value* mode = it->second.find("draw_mode");
    const bool sized = mode != nullptr && mode->type() == Type::String && (mode->as_string() == "Sliced" || mode->as_string() == "Tiled");
    if (!sized) return CommandResult::fail("the SpriteRenderer draws Simple, which takes the sprite's own size: nothing to reset");
    const Value* ref = it->second.find("sprite");
    const assets::AssetId sprite = ref != nullptr && ref->type() == Type::String ? assets::AssetId::parse(ref->as_string()) : assets::AssetId{};
    if (!sprite.valid()) return CommandResult::fail("the SpriteRenderer names no sprite");
    if (s.assets() == nullptr) return CommandResult::fail("no project");
    assets::SpriteInfo info;
    {
        const auto lock = s.asset_lock();
        if (!assets::read_sprite(*s.assets(), sprite, info)) return CommandResult::fail("sprite " + sprite.str() + " is no sprite of the project");
    }
    const double size[2] = {static_cast<double>(info.def.rect.width) / static_cast<double>(info.pixels_per_unit), static_cast<double>(info.def.rect.height) / static_cast<double>(info.pixels_per_unit)};
    Value v(Array{Value(size[0]), Value(size[1])});
    const scene::Result r = s.apply(scene::cmd_set_property(id, "SpriteRenderer", "size", v));
    if (!r.ok) return CommandResult::fail(r.reason);
    Object o;
    o.emplace_back("id", Value(id.str()));
    o.emplace_back("size", std::move(v));
    return CommandResult::success(Value(std::move(o)));
}

// A sprite's quad corners in its entity's frame: the untrimmed rect (Simple) or `size` (Sliced, Tiled) about the pivot.
bool sprite_corners(Session& s, const Value& component, bool mask, float out[4], std::string& error) {
    const Value* ref = component.find("sprite");
    const assets::AssetId sprite = ref != nullptr && ref->type() == Type::String ? assets::AssetId::parse(ref->as_string()) : assets::AssetId{};
    if (!sprite.valid()) { error = mask ? "the SpriteMask names no sprite" : "a selected SpriteRenderer names no sprite"; return false; }
    assets::SpriteInfo info;
    {
        const auto lock = s.asset_lock();
        if (!assets::read_sprite(*s.assets(), sprite, info)) { error = "sprite " + sprite.str() + " is no sprite of the project"; return false; }
    }
    const float ppu = info.pixels_per_unit > 0 ? info.pixels_per_unit : 100.0f;
    float w = static_cast<float>(info.def.rect.width) / ppu, h = static_cast<float>(info.def.rect.height) / ppu;
    const Value* mode = component.find("draw_mode");
    const Value* size = component.find("size");
    if (!mask && mode != nullptr && mode->type() == Type::String && mode->as_string() != "Simple" && size != nullptr && size->type() == Type::Array && size->as_array().size() == 2) {
        w = static_cast<float>(size->as_array()[0].as_double());
        h = static_cast<float>(size->as_array()[1].as_double());
    }
    out[0] = -info.def.pivot.x * w; out[1] = -info.def.pivot.y * h; out[2] = out[0] + w; out[3] = out[1] + h;
    return true;
}

// The mask placed and scaled in its parent's frame so its sprite covers the selected sprites' bounds there (one undo step).
CommandResult sprite_mask_fit(Session& s, const CommandArgs& a) {
    if (s.active() == nullptr) return CommandResult::fail("no active scene");
    if (s.assets() == nullptr) return CommandResult::fail("no project");
    const scene::Document& doc = *s.active()->doc;
    const std::string arg = a.str("id");
    const scene::LocalId id = arg.empty() || arg == "primary" ? s.primary() : scene::LocalId::parse(arg);
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return CommandResult::fail("no entity " + arg);
    const auto mit = e->components.find("SpriteMask");
    if (mit == e->components.end()) return CommandResult::fail("the entity has no SpriteMask");
    std::string error;
    float mask[4];
    if (!sprite_corners(s, mit->second, true, mask, error)) return CommandResult::fail(error);
    const scene::Mat4 to_parent = e->parent.valid() ? prefab_world_matrix(s, doc, e->parent).inverse() : scene::Mat4{};
    constexpr float kInf = std::numeric_limits<float>::infinity();
    float lo[2] = {kInf, kInf}, hi[2] = {-kInf, -kInf};
    std::uint32_t covered = 0;
    // the named sprites, else the selection
    std::vector<scene::LocalId> targets;
    if (const Value* list = a.get("sprites"); list != nullptr && list->type() == Type::Array) {
        for (const Value& v : list->as_array()) {
            const scene::LocalId t = v.type() == Type::String ? scene::LocalId::parse(v.as_string()) : scene::LocalId{};
            if (!t.valid() || doc.find(t) == nullptr) return CommandResult::fail("sprites: no entity " + (v.type() == Type::String ? v.as_string() : std::string("(not a string)")));
            targets.push_back(t);
        }
    } else if (list != nullptr) {
        return CommandResult::fail("sprites: an array of local ids");
    } else {
        targets = s.selection();
    }
    for (const scene::LocalId sid : targets) {
        if (sid == id) continue;
        const scene::Entity* se = doc.find(sid);
        if (se == nullptr) continue;
        const auto sit = se->components.find("SpriteRenderer");
        if (sit == se->components.end()) continue;
        float c[4];
        if (!sprite_corners(s, sit->second, false, c, error)) return CommandResult::fail(error);
        const scene::Mat4 m = to_parent * prefab_world_matrix(s, doc, sid);
        for (int k = 0; k < 4; ++k) {
            const schema::Vec3 p = m.transform_point({c[(k & 1) * 2], c[1 + (k >> 1) * 2], 0});
            lo[0] = std::min(lo[0], p.x); lo[1] = std::min(lo[1], p.y);
            hi[0] = std::max(hi[0], p.x); hi[1] = std::max(hi[1], p.y);
        }
        ++covered;
    }
    if (covered == 0) return CommandResult::fail("no sprite to cover: select them besides the mask, or name them in sprites");
    const float w = mask[2] - mask[0], h = mask[3] - mask[1];
    if (!(w > 0) || !(h > 0)) return CommandResult::fail("the mask's sprite has no area");
    const double sx = static_cast<double>(hi[0] - lo[0]) / static_cast<double>(w), sy = static_cast<double>(hi[1] - lo[1]) / static_cast<double>(h);
    // the quad's corner at mask[0], mask[1] lands on lo; z stays where it was
    double z = 0;
    if (const auto t = e->components.find("Transform"); t != e->components.end())
        if (const Value* pos = t->second.find("position"); pos != nullptr && pos->type() == Type::Array && pos->as_array().size() == 3) z = pos->as_array()[2].as_double();
    Value position(Array{Value(static_cast<double>(lo[0]) - static_cast<double>(mask[0]) * sx), Value(static_cast<double>(lo[1]) - static_cast<double>(mask[1]) * sy), Value(z)});
    Value scale(Array{Value(sx), Value(sy), Value(1.0)});
    Value rotation(Array{Value(0.0), Value(0.0), Value(0.0), Value(1.0)});
    std::vector<scene::Command> edits;
    edits.push_back(scene::cmd_set_property(id, "Transform", "position", position));
    edits.push_back(scene::cmd_set_property(id, "Transform", "rotation", rotation));
    edits.push_back(scene::cmd_set_property(id, "Transform", "scale", scale));
    const scene::Result r = s.apply(scene::cmd_batch(std::move(edits)));
    if (!r.ok) return CommandResult::fail(r.reason);
    Object o;
    o.emplace_back("id", Value(id.str()));
    o.emplace_back("sprites", Value(static_cast<double>(covered)));
    o.emplace_back("position", std::move(position));
    o.emplace_back("scale", std::move(scale));
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kSpriteResetSize[] = {{"id", "string", "local id of the entity with the SpriteRenderer (default: the primary selection)", false}};
constexpr CommandParam kSpriteMaskFit[] = {
    {"id", "string", "local id of the entity with the SpriteMask (default: the primary selection)", false},
    {"sprites", "array", "local ids of the SpriteRenderer entities to cover (default: the other selected entities)", false}};
constexpr CommandParam kSortingLayersList[] = {{"", "", ""}};
constexpr CommandParam kSortingLayersAdd[] = {
    {"name", "string", "the new layer's name: 1 to 64 bytes, unique", true},
    {"index", "number", "its rank: 0 draws first (default: last)", false}};
constexpr CommandParam kSortingLayersRename[] = {
    {"id", "number", "the layer's id (Default, id 0, keeps its name)", true},
    {"name", "string", "its new name: 1 to 64 bytes, unique", true}};
constexpr CommandParam kSortingLayersMove[] = {
    {"id", "number", "the layer's id", true},
    {"index", "number", "its new rank: 0 draws first", true}};
constexpr CommandParam kSortingLayersRemove[] = {{"id", "number", "the layer's id (Default, id 0, stays)", true}};

// settings.render_layers: the names of the 32 render layer bits, index = bit; an empty name leaves the bit unnamed
constexpr std::size_t kMaxRenderLayerName = 64;
Value render_layers_value(const std::array<std::string, 32>& names) {
    Array list;
    for (std::size_t i = 0; i < names.size(); ++i) if (!names[i].empty()) list.emplace_back(Value(Object{{"bit", Value(static_cast<std::int64_t>(i))}, {"name", Value(names[i])}}));
    return Value(Object{{"layers", Value(std::move(list))}});
}
CommandResult render_layers_list(Session& s, const CommandArgs&) { return CommandResult::success(render_layers_value(render_layer_names(s))); }
CommandResult render_layers_rename(Session& s, const CommandArgs& a) {
    std::uint64_t bit = 0;
    std::string error;
    if (a.get("bit") == nullptr) return CommandResult::fail("bit: the layer's bit, 0 to 31");
    if (!a.whole("bit", 0, 0, 31, bit, error)) return CommandResult::fail(error);
    if (bit == 0) return CommandResult::fail("Default (bit 0) keeps its name");
    const std::string name = a.str("name");
    if (name.size() > kMaxRenderLayerName || name.find(',') != std::string::npos) return CommandResult::fail("name: at most 64 bytes and no comma; empty leaves the bit unnamed");
    std::array<std::string, 32> names = render_layer_names(s);
    for (std::size_t i = 0; i < names.size(); ++i) if (!name.empty() && i != bit && names[i] == name) return CommandResult::fail("bit " + std::to_string(i) + " is already named " + name);
    names[static_cast<std::size_t>(bit)] = name;
    std::size_t last = 0;
    for (std::size_t i = 0; i < names.size(); ++i) if (!names[i].empty()) last = i;
    Array stored;
    for (std::size_t i = 0; i <= last; ++i) stored.emplace_back(names[i]);
    EditStep step(s, "Rename Rendering Layer");
    step.project().set("render_layers", Value(std::move(stored)));
    if (!step.done(error)) return CommandResult::fail(error);
    s.touch("project");
    Value v = render_layers_value(names);
    v.set("save", s.project_save_result());
    return CommandResult::success(std::move(v));
}
constexpr CommandParam kRenderLayersRename[] = {
    {"bit", "number", "the layer's bit, 1 to 31 (Default, bit 0, keeps its name)", true},
    {"name", "string", "its name: at most 64 bytes, no comma, unique; empty leaves the bit unnamed", true}};

constexpr CommandParam kSpriteSlice[] = {
    {"path", "string", "texture path relative to the assets folder", true},
    {"mode", "string", "grid (default) or alpha for connected regions", false},
    {"preview", "bool", "return the proposed regions without changing the table", false},
    {"threshold", "number", "alpha mode: minimum opacity in 1..255 (default 1)", false},
    {"diagonals", "bool", "alpha mode: join texels that touch at corners (default true)", false},
    {"cell", "array", "grid mode: required [width, height] in texels", false},
    {"offset", "array", "[x, y] of the first cell from the top-left corner in texels (default [0, 0])", false},
    {"spacing", "array", "[x, y] between cells in texels (default [0, 0])", false},
    {"pivot", "array", "[x, y] pivot of every sprite, 0 to 1 over the rect from the bottom-left (default [0.5, 0.5])", false},
    {"skip_empty", "bool", "leave out cells whose texels all have alpha 0 (default true)", false}};
constexpr CommandParam kSpriteRename[] = {
    {"path", "string", "texture path relative to the assets folder", true},
    {"from", "string", "the sprite's name now", true},
    {"to", "string", "its new name", true}};
}  // namespace

std::array<std::string, 32> render_layer_names(Session& s) {
    std::array<std::string, 32> names;
    names[0] = "Default";
    const Value* list = s.has_project() && s.project()->settings().type() == Type::Object ? s.project()->settings().find("render_layers") : nullptr;
    if (list != nullptr && list->type() == Type::Array)
        for (std::size_t i = 1; i < list->as_array().size() && i < names.size(); ++i)
            if (const Value& n = list->as_array()[i]; n.type() == Type::String && n.as_string().size() <= kMaxRenderLayerName && n.as_string().find(',') == std::string::npos) names[i] = n.as_string();
    return names;
}

void link_sprite_editor_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("sprite.slice", "Slice Sprite Sheet", "Asset", "", "preview or apply a sprite table from grid cells or connected alpha regions, named <stem>_<n> from the top left", kSpriteSlice, &sprite_slice, true, false, true, None);
JAGE_EDITOR_COMMAND("sorting_layers.list", "List Sorting Layers", "Edit", "", "the project's sorting layers in draw order: id, name and rank", kSortingLayersList, &sorting_layers_list, true, false, false, None);
JAGE_EDITOR_COMMAND("sorting_layers.add", "Add Sorting Layer", "Edit", "", "adds a sorting layer at index, last by default, with an id no layer of the project ever had (settings.sprites.next_sorting_layer_id); one undo step", kSortingLayersAdd, &sorting_layers_add, true, false, true, None);
JAGE_EDITOR_COMMAND("sorting_layers.rename", "Rename Sorting Layer", "Edit", "", "renames a sorting layer; Default keeps its name; one undo step", kSortingLayersRename, &sorting_layers_rename, true, false, true, None);
JAGE_EDITOR_COMMAND("sorting_layers.move", "Move Sorting Layer", "Edit", "", "moves a sorting layer to a new rank; the next frame sorts by it; one undo step", kSortingLayersMove, &sorting_layers_move, true, false, true, None);
JAGE_EDITOR_COMMAND("sorting_layers.remove", "Remove Sorting Layer", "Edit", "", "removes a sorting layer; components that name its id keep it and draw as Default; one undo step", kSortingLayersRemove, &sorting_layers_remove, true, false, true, None);
JAGE_EDITOR_COMMAND("render_layers.list", "List Render Layers", "Edit", "", "the project's named render layer bits (settings.render_layers): bit and name; bit 0 is Default", kSortingLayersList, &render_layers_list, true, false, false, None);
JAGE_EDITOR_COMMAND("render_layers.rename", "Rename Render Layer", "Edit", "", "names a render layer bit, or leaves it unnamed; the Inspector's layer masks list the named bits; one undo step", kRenderLayersRename, &render_layers_rename, true, false, true, None);
JAGE_EDITOR_COMMAND("sprite.mask_fit", "Fit Sprite Mask", "Entity", "", "places and scales a SpriteMask in its parent's frame, rotation cleared, so its sprite covers the bounds of the named or the other selected sprites", kSpriteMaskFit, &sprite_mask_fit, true, true, true, None);
JAGE_EDITOR_COMMAND("sprite.reset_size", "Reset Sprite Size", "Entity", "", "sets a Sliced or Tiled SpriteRenderer's size to its sprite's own size in units: the rect over the pixels per unit", kSpriteResetSize, &sprite_reset_size, true, true, true, None);
JAGE_EDITOR_COMMAND("sprite.rename", "Rename Sprite", "Asset", "", "renames a sprite of a sheet and keeps its old id as an alias of the new one, so references saved against it keep binding", kSpriteRename, &sprite_rename, true, false, true, None);
