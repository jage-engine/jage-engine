// Drops of assets into the scene, the Hierarchy and the Inspector, and the commands they run (manual 14, "Dragging assets").
#include "jage/editor/asset_drop.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>

#include "held_prefabs.hpp"
#include "in_document.hpp"
#include "scene_2d_overlay.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/light_profile.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/hash.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/scene_ray.hpp"
#include "jage/editor/texture_sets.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/window.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/scene/transform.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

std::string file_stem(std::string_view path) { path = path.substr(path.rfind('/') + 1); return std::string(path.substr(0, path.find('.'))); }
Value triple(const std::array<float, 3>& v) { return Value(Array{Value(static_cast<double>(v[0])), Value(static_cast<double>(v[1])), Value(static_cast<double>(v[2]))}); }

// the tags of schema fields that name an asset, as their types hash them; "-" and "_" left out equals the file type before ".json"
constexpr std::string_view kTags[] = {"mesh", "material", "prefab", "scene", "diffusion-profile", "volume-profile", "cubemap", "reflection_probe", "anim_graph", "avatar", "clip", "part_catalog", "particles", "sound_group", "audio_mixer", "physics_material", "surface_table", "effect_chain", "move_modifier", "tileset"};
std::string plain(std::string_view name) { std::string out; for (const char c : name) if (c != '-' && c != '_') out.push_back(c); return out; }

bool load_model(const assets::AssetRecord& r, assets::Model& m) {
    std::vector<std::uint8_t> bytes;
    return r.imported && !r.intermediate_files.empty() && platform::read_file(platform::join(r.intermediate_dir, r.intermediate_files[0]), bytes) && assets::deserialize_model(bytes, m);
}
std::array<float, 3> turned(const assets::Vec4& q, const std::array<float, 3>& v) {
    const float tx = 2 * (q.y * v[2] - q.z * v[1]), ty = 2 * (q.z * v[0] - q.x * v[2]), tz = 2 * (q.x * v[1] - q.y * v[0]);
    return {v[0] + q.w * tx + q.y * tz - q.z * ty, v[1] + q.w * ty + q.z * tx - q.x * tz, v[2] + q.w * tz + q.x * ty - q.y * tx};
}
// a vertex of a node in the model's root frame
std::array<float, 3> in_model(const assets::Model& m, int node, std::array<float, 3> p) {
    for (int guard = 0; node >= 0 && static_cast<std::size_t>(node) < m.nodes.size() && guard < 256; ++guard) {
        const assets::NodeData& n = m.nodes[static_cast<std::size_t>(node)];
        p = turned(n.rotation, {p[0] * n.scale.x, p[1] * n.scale.y, p[2] * n.scale.z});
        p = {p[0] + n.translation.x, p[1] + n.translation.y, p[2] + n.translation.z};
        node = n.parent;
    }
    return p;
}
}  // namespace

std::string field_asset(Session& s, std::string_view path, std::uint64_t tag) {
    const AssetIndex& index = asset_index_shown(s);
    const std::uint32_t at = index.item(path);
    if (at == AssetIndex::kNone || s.assets() == nullptr) return {};
    const AssetItem& it = index.items()[at];
    const auto hashed = [tag](std::string_view name) { return core::fnv1a64(name) == tag; };
    for (const auto& [name, ending] : {std::pair<std::string_view, std::string_view>{"ui_markup", ".xml"}, {"stylesheet", ".uss"}, {"panel_settings", ".panel.json"}, {"diffusion-profile", ".diffusion.json"}})
        if (hashed(name)) return path.ends_with(ending) ? it.id.str() : std::string();
    if (hashed("light_profile")) return assets::is_light_profile_path(path) ? it.id.str() : std::string();
    const auto record = s.assets()->find_path(path);
    if (record == nullptr) return {};
    if (hashed("sprite")) {
        if (it.kind != assets::Kind::Texture) return {};
        for (const assets::SubAsset& sub : record->subassets) if (sub.name.starts_with("sprite:")) return sub.id.str();
        return becomes_sprite(*record, s.assets()->manifest_snapshot().get()) ? it.id.str() : std::string();
    }
    if (hashed("impulse_response")) {
        // an audio asset whose manifest settings carry the role
        const auto manifest = s.assets()->manifest_snapshot();
        const assets::ManifestEntry* me = it.kind == assets::Kind::Audio && manifest != nullptr ? manifest->find(it.id) : nullptr;
        const Value* role = me != nullptr ? me->settings.find("role") : nullptr;
        return role != nullptr && role->type() == Type::String && role->as_string() == "impulse_response" ? it.id.str() : std::string();
    }
    if (hashed(assets::kind_name(it.kind))) return it.id.str();
    for (const std::string_view name : kTags) {
        if (!hashed(name)) continue;
        if (plain(name).starts_with(plain(it.type)) || plain(it.type) == plain(name)) return it.id.str();
        for (const assets::SubAsset& sub : record->subassets) if (sub.name.starts_with(std::string(name) + ":")) return sub.id.str();
        return {};
    }
    // a kind's tag this asset is not of; a tag no list names takes any asset, as its picker does
    for (int k = 0; k <= static_cast<int>(assets::Kind::Other); ++k) if (hashed(assets::kind_name(static_cast<assets::Kind>(k)))) return {};
    return it.id.str();
}

std::string asset_reference(Session& s, std::string_view item, std::uint64_t tag, std::string& why) {
    assets::Database* db = s.assets();
    if (db == nullptr) { why = "no project is open"; return {}; }
    const std::string title = asset_tag_title(tag);
    std::string path(item.starts_with("assets/") ? item.substr(7) : item), part;
    if (const std::size_t hash = path.find('#'); hash != std::string::npos) { part = path.substr(hash + 1); path.resize(hash); }
    if (const assets::AssetId id = assets::AssetId::parse(path); part.empty() && path.size() == 16 && id.valid()) {
        if (const auto r = db->find(id)) path = r->path;
        else if (const auto owner = db->find_subasset_owner(id)) {
            path = owner->path;
            for (const assets::SubAsset& sub : owner->subassets) if (sub.id == id) part = sub.name;
        } else { why = std::string(item) + " is no asset of the project"; return {}; }
    }
    const std::string file = path.substr(path.rfind('/') + 1);
    if (path.empty() || path.ends_with('/')) { why = std::string(item) + " is a folder, no " + title; return {}; }
    const auto record = db->find_path(path);
    if (record == nullptr) { why = std::string(item) + " is no asset of the project"; return {}; }
    const std::string first = field_asset(s, path, tag);
    if (first.empty()) {
        const auto manifest = tag == core::fnv1a64("sprite") ? db->manifest_snapshot() : nullptr;
        const assets::ManifestEntry* me = manifest != nullptr ? manifest->find(record->id) : nullptr;
        const bool uncut = me != nullptr && assets::sprite_mode_of(&me->settings) == assets::SpriteMode::Multiple;
        why = file + (uncut ? " is a sheet without sprites: cut it in Window > Sprite Slicer" : " is no " + title);
        return {};
    }
    if (part.empty()) return first;
    // a named part: one of the sub-assets of the kind the field takes (a model's second mesh)
    std::string kind;
    for (const assets::SubAsset& sub : record->subassets) if (sub.id.str() == first) kind = sub.name.substr(0, sub.name.find(':') + 1);
    if (kind.empty()) { why = file + "#" + part + ": a " + title + " field takes " + file + " itself"; return {}; }
    for (const assets::SubAsset& sub : record->subassets)
        if (sub.name.starts_with(kind) && (sub.name == part || sub.name.substr(kind.size()) == part)) return sub.id.str();
    why = file + " has no " + title + " named " + part;
    return {};
}

std::string entity_reference(Session& s, std::string_view item, std::string_view origin, std::string& name, std::string& why) {
    const OpenDocument* d = s.active();
    if (d == nullptr) { why = "no scene is open"; return {}; }
    if (!origin.empty() && origin != d->name) { why = "an entity of the scene " + std::string(origin) + ": a reference stays inside its scene"; return {}; }
    const scene::Entity* e = d->doc->find(scene::LocalId::parse(item));
    scene::LocalId id = e != nullptr ? scene::LocalId::parse(item) : scene::LocalId{};
    // else a path of names from the root (Level/Door), which one entity alone may have
    for (const scene::LocalId at : e == nullptr ? d->doc->all() : std::vector<scene::LocalId>{}) {
        std::string path;
        for (const scene::Entity* p = d->doc->find(at); p != nullptr; p = d->doc->find(p->parent)) path = path.empty() ? p->name : p->name + "/" + path;
        if (path != item) continue;
        if (e != nullptr) { why = std::string(item) + " names several entities of " + d->name; return {}; }
        e = d->doc->find(at);
        id = at;
    }
    if (e == nullptr) { why = "no entity " + std::string(item) + " in " + d->name; return {}; }
    name = e->name.empty() ? id.str() : e->name;
    return id.str();
}

FieldReferences field_references(Session& s, const ui::DragData& data, schema::Kind kind, std::uint64_t tag) {
    FieldReferences out;
    const bool assets_field = kind == schema::Kind::AssetRef;
    const std::string what = assets_field ? asset_tag_title(tag) : std::string("entity");
    if (data.type == "assets" && assets_field) {
        for (const std::string& item : data.items) {
            std::string why;
            const std::string id = asset_reference(s, item, tag, why);
            if (id.empty()) { ++out.skipped; if (out.refusal.empty()) out.refusal = why; continue; }
            out.values.push_back(id);
            out.names.push_back(asset_field_name(s.assets(), Value(id), tag).text);
        }
    } else if (data.type == "entities" && !assets_field) {
        for (const std::string& item : data.items) {
            std::string name, why;
            const std::string id = entity_reference(s, item, data.origin, name, why);
            if (id.empty()) { ++out.skipped; if (out.refusal.empty()) out.refusal = why; continue; }
            out.values.push_back(id);
            out.names.push_back(name);
        }
    } else if (data.type == "entities") {
        out.refusal = "an entity is no " + what + ": this field takes an asset of the Project window";
    } else if (data.type == "assets") {
        out.refusal = "an asset is no entity: this field takes an entity of the Hierarchy";
    } else if (data.type == "prefabs") {
        out.refusal = assets_field ? "a prefab of the Prefabs folder has no asset id: this field takes a " + what + " below assets/" : "a prefab is no entity of the scene: place it, then drag its entity";
    } else if (data.type == "files") {
        out.refusal = "files from outside the project: import them into the Project window first";
    } else {
        out.refusal = "this field takes a " + what;
    }
    out.skipped = out.values.empty() ? data.items.size() : out.skipped;
    if (!out.values.empty()) out.refusal.clear();
    else if (data.items.size() > 1 && data.type == (assets_field ? "assets" : "entities")) out.refusal = "none of " + std::to_string(data.items.size()) + " fits: " + out.refusal;
    return out;
}

Placeables placeables(Session& s, const ui::DragData& data, bool accept_images) {
    Placeables out;
    if (data.type == "prefabs") { out.prefabs = data.items; s.read_prefabs_ahead(data.items); return out; }
    if (data.type != "assets") return out;
    const AssetIndex& index = asset_index_shown(s);
    const std::uint64_t sprite_tag = core::fnv1a64("sprite");
    for (const std::string& path : data.items) {
        const std::uint32_t at = index.item(path);
        if (at == AssetIndex::kNone) return {};
        const assets::Kind kind = index.items()[at].kind;
        if (kind == assets::Kind::Model) { out.models.push_back(path); continue; }
        if (accept_images && kind == assets::Kind::Texture && !field_asset(s, path, sprite_tag).empty()) { out.images.push_back(path); continue; }
        return {};
    }
    return out;
}

scene::LocalId material_target(const scene::Document& doc, scene::LocalId id, std::string& why) {
    const scene::Entity* e = id.valid() ? doc.find(id) : nullptr;
    if (e == nullptr) { why = "No object here"; return {}; }
    if (e->components.contains("MeshRenderer")) return id;
    // a greybox draws with the list of its outermost combine
    scene::LocalId root;
    if (e->components.contains("CsgCombine") || e->components.contains("CsgBrush"))
        for (const scene::Entity* up = e; up != nullptr && (up->components.contains("CsgCombine") || up->components.contains("CsgBrush")); up = up->parent.valid() ? doc.find(up->parent) : nullptr)
            if (up->components.contains("CsgCombine")) root = up->id;
    if (!root.valid()) why = e->name + " has no surface for a material";
    return root;
}

std::string material_drop(Session& s, const ui::DragData& data) {
    if (data.type != "assets" || data.items.size() != 1) return {};
    const AssetIndex& index = asset_index_shown(s);
    const std::uint32_t at = index.item(data.items.front());
    return at != AssetIndex::kNone && index.items()[at].type == "material" ? data.items.front() : std::string();
}

// ---- commands ----
namespace {
bool read_list(const CommandArgs& a, std::string_view key, std::vector<std::string>& out) {
    const Value* v = a.get(key);
    if (v == nullptr) return true;
    if (v->type() == Type::String) { if (!v->as_string().empty()) out.push_back(v->as_string()); return true; }
    if (v->type() != Type::Array) return false;
    for (const Value& x : v->as_array()) { if (x.type() != Type::String) return false; out.push_back(x.as_string()); }
    return true;
}

// how wide the model's meshes stand along +x, a metre for one without any
float width_of(const assets::Model& m) {
    float lo = std::numeric_limits<float>::max(), hi = -lo;
    for (std::size_t n = 0; n < m.nodes.size(); ++n) if (const int mesh = m.nodes[n].mesh; mesh >= 0 && static_cast<std::size_t>(mesh) < m.meshes.size())
        for (const assets::MeshPrimitive& prim : m.meshes[static_cast<std::size_t>(mesh)].primitives)
            for (int c = 0; c < 8; ++c) {
                const auto p = in_model(m, static_cast<int>(n), {(c & 1) ? prim.bounds_max.x : prim.bounds_min.x, (c & 2) ? prim.bounds_max.y : prim.bounds_min.y, (c & 4) ? prim.bounds_max.z : prim.bounds_min.z});
                lo = std::min(lo, p[0]);
                hi = std::max(hi, p[0]);
            }
    return hi > lo ? hi - lo : 1.0f;
}
// World width of an image asset when placed as a sprite; falls back to 1 m.
float image_world_width(const assets::AssetRecord& r, const assets::Manifest* manifest, float default_ppu) {
    if (r.path.empty()) return 1.0f;
    float ppu = default_ppu > 0.0f ? default_ppu : 100.0f;
    if (manifest != nullptr) {
        if (const assets::ManifestEntry* me = manifest->find(r.id); me != nullptr && me->settings.type() == Type::Object) {
            if (const Value* v = me->settings.find("pixels_per_unit"); v != nullptr && v->is_number() && v->as_double() > 0.0)
                ppu = static_cast<float>(v->as_double());
        }
    }
    if (r.metadata.type() == Type::Object) {
        if (const Value* w = r.metadata.find("width"); w != nullptr && w->is_number() && w->as_double() > 0.0)
            return std::max(0.1f, static_cast<float>(w->as_double()) / ppu);
    }
    return 1.0f;
}

// Places one after the other, each at the side of the one before; between two of them the frames go on.
struct PlaceRun {
    std::vector<std::string> models, prefabs, images;
    std::vector<float> widths;        // of the models, along +x
    std::vector<float> image_widths;  // of the images, along +x
    std::array<float, 3> at{0, 0, 0};
    std::string parent, home;
    std::optional<std::uint32_t> index;
    bool given = false;         // a position was given
    bool images_placed = false;
    std::size_t mark = 0, newest = 0, next = 0;
    bool alone = true;          // nobody else edited since it began
    std::vector<LandedEntity> made;  // a streamed world puts each into the chunk it stands in
    Array made_sprites;              // ordinary pictures converted to sprites
    CommandPart part;
    std::shared_ptr<std::atomic<bool>> measured;

    std::optional<CommandResult> step(Session& s) {
        CommandLogHold logged(s);
        const std::size_t before = made.size();  // these are in the log already
        std::optional<CommandResult> r = place(s);
        if (!r || r->ok || !alone) return r;
        logged.drop();
        for (std::size_t n = 0; n < before; ++n) s.record_command("edit.undo", Value(Object{}));
        return r;
    }
    std::optional<CommandResult> place(Session& s);
    CommandResult back_out(Session& s, CommandResult r) {
        if (alone) { s.join_undo(mark); if (!made.empty()) (void)s.undo(); }
        return r;
    }
    // how wide each model or image stands, read on a job beside the frames
    bool measure(Session& s) {
        const std::size_t total = models.size() + prefabs.size() + images.size();
        if ((models.empty() && images.empty()) || total < 2) return true;
        if (measured != nullptr) return measured->load(std::memory_order_acquire);
        struct Look {
            std::vector<assets::AssetRecord> records;
            std::vector<assets::AssetRecord> image_records;
            std::shared_ptr<const assets::Manifest> manifest;
            float default_ppu = 100.0f;
            std::vector<float> widths;
            std::vector<float> image_widths;
        };
        const auto look = std::make_shared<Look>();
        for (const std::string& path : models) { const auto r = s.assets()->find_path(path); look->records.push_back(r != nullptr ? *r : assets::AssetRecord()); }
        for (const std::string& path : images) { const auto r = s.assets()->find_path(path); look->image_records.push_back(r != nullptr ? *r : assets::AssetRecord()); }
        if (!images.empty() && s.assets() != nullptr) {
            look->manifest = s.assets()->manifest_snapshot();
            if (s.project() != nullptr) {
                std::string unread;
                const Value np = assets::new_picture_settings(s.project()->settings(), unread);
                if (const Value* ppu = np.type() == Type::Object ? np.find("pixels_per_unit") : nullptr; ppu != nullptr && ppu->is_number() && ppu->as_double() > 0.0)
                    look->default_ppu = static_cast<float>(ppu->as_double());
            }
        }
        measured = std::make_shared<std::atomic<bool>>(false);
        const auto work = [look] {
            for (const assets::AssetRecord& r : look->records) {
                assets::Model m;
                look->widths.push_back(!r.path.empty() && load_model(r, m) ? width_of(m) : 1.0f);
            }
            for (const assets::AssetRecord& r : look->image_records) {
                look->image_widths.push_back(image_world_width(r, look->manifest.get(), look->default_ppu));
            }
        };
        const auto ended = [this, look, over = measured](Session&) {
            widths = look->widths;
            image_widths = look->image_widths;
            over->store(true, std::memory_order_release);
        };
        std::string busy;
        if (!s.saves_beside() || !s.start_background("asset.place", {}, work, ended, busy)) { work(); ended(s); }
        return measured->load(std::memory_order_acquire);
    }
};

std::optional<CommandResult> PlaceRun::place(Session& s) {
    if (!measure(s)) return std::nullopt;
    const auto where = [this](Session& on) { return on.active() != nullptr && (on.active()->name == home || std::ranges::any_of(made, [&](const LandedEntity& e) { return e.document == on.active()->name; })); };
    if (s.undo_mark() != newest) alone = false;
    if (!images.empty() && !images_placed) {
        if (!where(s)) return back_out(s, CommandResult::fail(home + " is no longer the active scene"));
        const std::uint64_t sprite_tag = core::fnv1a64("sprite");
        std::vector<std::string> sprite_ids;
        sprite_ids.reserve(images.size());
        Array given_ids;
        for (const std::string& path : images) {
            std::string why;
            const std::string id = asset_reference(s, path, sprite_tag, why);
            if (id.empty()) return back_out(s, CommandResult::fail(why));
            sprite_ids.push_back(id);
            given_ids.emplace_back(id);
        }
        const scene::LocalId parent_id = parent.empty() ? scene::LocalId{} : scene::LocalId::parse(parent);
        if (parent_id.valid() && s.active()->doc->find(parent_id) == nullptr)
            return back_out(s, CommandResult::fail("no parent " + parent + " in " + s.active()->name));
        std::vector<LandedEntity> landed;
        const CommandResult r = set_with_sprites(s, Value(std::move(given_ids)), [&]() -> CommandResult {
            const scene::Document& doc = *s.active()->doc;
            std::vector<scene::Command> batch;
            scene::LocalId next_id = doc.next_id();
            for (std::size_t i = 0; i < images.size(); ++i) {
                const scene::LocalId eid = next_id;
                next_id = scene::LocalId{next_id.value + 1};
                scene::Command create = scene::cmd_create(file_stem(images[i]), parent_id, 0xFFFFFFFFu, eid);
                create.stable = scene::random_stable_id();
                batch.push_back(std::move(create));
                batch.push_back(scene::cmd_set_component(eid, "Transform", Value(Object{
                    {"position", triple(at)},
                    {"rotation", Value(Array{Value(0.0), Value(0.0), Value(0.0), Value(1.0)})},
                    {"scale", Value(Array{Value(1.0), Value(1.0), Value(1.0)})},
                })));
                batch.push_back(scene::cmd_set_component(eid, "SpriteRenderer", Value(Object{
                    {"sprite", Value(sprite_ids[i])},
                })));
                const float w = i < image_widths.size() ? image_widths[i] : 1.0f;
                if (i + 1 < images.size()) {
                    const float next_w = (i + 1) < image_widths.size() ? image_widths[i + 1] : 1.0f;
                    at[0] += 0.5f * w + 0.5f * next_w + 0.25f;
                } else {
                    at[0] += w + 0.25f;
                }
            }
            const scene::Result applied = s.apply_selecting(scene::cmd_batch(std::move(batch)), &landed);
            if (!applied.ok) return CommandResult::fail(applied.reason);
            return CommandResult::success(Value(Object{}));
        }, "the new objects");
        newest = s.undo_mark();
        if (!r.ok) return back_out(s, r);
        if (const Value* converted = r.value.find("made_sprites"); converted != nullptr && converted->type() == Type::Array)
            for (const Value& p : converted->as_array()) made_sprites.push_back(p);
        for (const LandedEntity& le : landed) made.push_back(le);
        images_placed = true;
    }
    while (next < models.size() + prefabs.size()) {
        if (!where(s)) return back_out(s, CommandResult::fail(home + " is no longer the active scene"));
        const bool model = next < models.size();
        const std::string& path = model ? models[next] : prefabs[next - models.size()];
        Object args{{"path", Value(path)}, {"parent", Value(parent)}};
        if (model) args.emplace_back("position", triple(at));
        else {
            args.emplace_back("name", Value(file_stem(path)));
            scene::Entity shown;
            shown.prefab = std::make_unique<scene::PrefabInstance>();
            shown.prefab->path = path;
            // one that its WorldPosition places on the earth stands there
            if (given && !prefab_effective_root_components(s, shown).contains("WorldPosition")) args.emplace_back("position", triple(at));
        }
        const std::optional<CommandResult> r = part.run(s, model ? "model.place" : "prefab.instantiate", Value(std::move(args)));
        if (!r) return std::nullopt;
        newest = s.undo_mark();
        if (!r->ok) return back_out(s, *r);
        made.push_back({s.active()->name, model ? scene::LocalId::parse(r->value.find("created")->as_string()) : s.primary()});
        at[0] += model ? widths[next] + 0.5f : 1.5f;
        ++next;
    }
    if (index)
        for (const LandedEntity& e : made) {
            if (e.document != home) continue;  // it counts the siblings where the drop was
            s.set_active(home);
            const Value args(Object{{"id", Value(e.id.str())}, {"parent", Value(parent)}, {"index", Value(static_cast<std::int64_t>((*index)++))}, {"keep_local", Value(true)}});
            if (CommandResult r = s.run("entity.reparent", args); !r.ok) return back_out(s, std::move(r));
        }
    if (alone) s.join_undo(mark);
    std::vector<scene::LocalId> ids;
    for (const LandedEntity& e : made) if (e.document == made.front().document) ids.push_back(e.id);
    s.set_active(made.front().document);
    s.select(ids, ids.back());
    Array out, scenes;
    for (const LandedEntity& e : made) { out.emplace_back(e.id.str()); scenes.emplace_back(e.document); }
    Object result{{"created", Value(std::move(out))}, {"scenes", Value(std::move(scenes))}};
    if (!made_sprites.empty()) result.emplace_back("made_sprites", Value(std::move(made_sprites)));
    return CommandResult::success(Value(std::move(result)));  // an id counts in its scene alone
}

constexpr CommandParam kPlace[] = {
    {"paths", "array", "models or images below assets/", false},
    {"prefabs", "array", "prefabs as prefabs/<name>", false},
    {"position", "array", "where the first one stands [x, y, z] in metres in the parent's frame (default [0, 0, 0]); the others follow along +x", false},
    {"parent", "string", "parent local id (default: roots of the scene)", false},
    {"index", "number", "position among the siblings (default: after them)", false}};
CommandResult asset_place(Session& s, const CommandArgs& a) {
    std::vector<std::string> raw_paths, models, images, prefabs;
    if (!read_list(a, "paths", raw_paths) || !read_list(a, "prefabs", prefabs) || (raw_paths.empty() && prefabs.empty())) return CommandResult::fail("pass paths: models or images below assets/, or prefabs: prefabs/<name>");
    for (std::string& path : raw_paths) {
        const auto record = s.assets() != nullptr ? s.assets()->find_path(path) : nullptr;
        if (record != nullptr && record->kind == assets::Kind::Texture) images.push_back(std::move(path));
        else models.push_back(std::move(path));
    }
    if (std::optional<CommandResult> reads = prefabs_first(s, "asset.place", a, prefabs)) return std::move(*reads);
    std::array<float, 3> at{0, 0, 0};
    if (const Value* p = a.get("position")) {
        if (p->type() != Type::Array || p->as_array().size() != 3 || !std::all_of(p->as_array().begin(), p->as_array().end(), [](const Value& v) { return v.is_number() && std::isfinite(v.as_double()); })) return CommandResult::fail("position is [x, y, z] in metres");
        for (std::size_t i = 0; i < 3; ++i) at[i] = static_cast<float>(p->as_array()[i].as_double());
    }
    const auto p = std::make_shared<PlaceRun>();
    p->index = a.get("index") != nullptr ? std::optional(static_cast<std::uint32_t>(std::max(0.0, a.num("index")))) : std::nullopt;
    p->given = a.get("position") != nullptr;
    p->parent = a.str("parent");
    p->home = s.active()->name;
    p->mark = p->newest = s.undo_mark();
    p->at = at;
    p->models = std::move(models);
    p->images = std::move(images);
    p->prefabs = std::move(prefabs);
    p->widths.assign(p->models.size(), 1.0f);
    p->image_widths.assign(p->images.size(), 1.0f);
    return in_steps(s, a, [p](Session& to) { return p->step(to); });
}

constexpr CommandParam kAssign[] = {
    {"id", "string", "the entity with the MeshRenderer ('primary' for the selection's primary)", true},
    {"path", "string", "the material below assets/", true},
    {"slot", "number", "the mesh part that takes it (default 0, the first)", false}};
constexpr std::uint64_t kCombineSlots = 8;  // CsgCombine's list

CommandResult material_assign(Session& s, const CommandArgs& a) {
    const scene::LocalId id = a.str("id") == "primary" ? s.primary() : scene::LocalId::parse(a.str("id"));
    const scene::Entity* e = s.active()->doc->find(id);
    if (e == nullptr) return CommandResult::fail("no entity " + a.str("id"));
    std::string why;
    const scene::LocalId target = material_target(*s.active()->doc, id, why);
    if (!target.valid()) return CommandResult::fail(why);
    const std::string material = field_asset(s, a.str("path"), core::fnv1a64("material"));
    if (material.empty()) return CommandResult::fail(a.str("path") + " is no material of the project");
    std::uint64_t slot = 0;
    std::string error;
    if (!a.whole("slot", 0, 0, 4095, slot, error)) return CommandResult::fail(error);
    const scene::Entity* on = s.active()->doc->find(target);
    const auto renderer = on->components.find("MeshRenderer");
    if (renderer == on->components.end()) {
        const Value* list = on->components.at("CsgCombine").find("materials");
        Array slots = list != nullptr && list->type() == Type::Array ? list->as_array() : Array{};
        if (slot > slots.size() || slot >= kCombineSlots) return CommandResult::fail(on->name + " has " + std::to_string(std::max<std::size_t>(1, slots.size())) + " material slots");
        if (slot == slots.size()) slots.push_back(Value(material)); else slots[static_cast<std::size_t>(slot)] = Value(material);
        const scene::Result set = s.apply(scene::cmd_set_property(target, "CsgCombine", "materials", Value(std::move(slots))));
        if (!set.ok) return CommandResult::fail(set.reason);
        return CommandResult::success(Value(Object{{"id", Value(target.str())}, {"material", Value(material)}, {"slot", Value(static_cast<std::int64_t>(slot))}}));
    }
    const Value* parts = renderer->second.find("materials");
    Array materials = parts != nullptr && parts->type() == Type::Array ? parts->as_array() : Array{};
    if (slot > 0 && slot >= materials.size()) return CommandResult::fail(e->name + " has " + std::to_string(std::max<std::size_t>(1, materials.size())) + " material slots");
    std::vector<scene::Command> edits;
    if (slot == 0) edits.push_back(scene::cmd_set_property(id, "MeshRenderer", "material", Value(material)));
    if (!materials.empty()) { materials[static_cast<std::size_t>(slot)] = Value(material); edits.push_back(scene::cmd_set_property(id, "MeshRenderer", "materials", Value(std::move(materials)))); }
    const scene::Result r = s.apply(edits.size() == 1 ? edits.front() : scene::cmd_batch(std::move(edits)));
    if (!r.ok) return CommandResult::fail(r.reason);
    return CommandResult::success(Value(Object{{"id", Value(id.str())}, {"material", Value(material)}, {"slot", Value(static_cast<std::int64_t>(slot))}}));
}
JAGE_EDITOR_COMMAND("asset.place", "Place Assets", "Entity", "", "places models, images (as sprites) and prefabs in the active scene as one undo step, beside each other from a position (a drop into the Scene view or the Hierarchy)", kPlace, &asset_place, true, true, false, None);  // the commands it runs are recorded
JAGE_EDITOR_COMMAND("material.assign", "Assign Material", "Entity", "", "gives a mesh part of an entity another material (a material dropped on it)", kAssign, &material_assign, true, true, true, None);

// a path part that is a whole number and nothing else
std::optional<std::size_t> whole_index(std::string_view part) {
    std::size_t i = 0;
    const auto [end, ec] = std::from_chars(part.data(), part.data() + part.size(), i);
    if (part.empty() || ec != std::errc() || end != part.data() + part.size()) return std::nullopt;
    return i;
}
// The reference field a dotted path of a component names: one reference, an entry of a list or fixed array, or a list.
struct ReferencePath { schema::Kind kind = schema::Kind::Bool; std::uint64_t tag = 0; bool list = false; std::string first_is; };
bool reference_path(const schema::Type& type, std::string_view path, ReferencePath& out, std::string& why) {
    const schema::Type* t = &type;
    for (;;) {
        const std::size_t dot = path.find('.');
        const std::string_view name = path.substr(0, dot);
        std::string_view rest = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
        const schema::Field* f = nullptr;
        for (const schema::Field& x : t->fields) if (x.name == name) f = &x;
        if (f == nullptr) { why = std::string(t->name) + " has no field " + std::string(name); return false; }
        const bool many = f->kind == schema::Kind::Buffer || f->count > 1;
        const schema::Kind kind = f->kind == schema::Kind::Buffer ? f->element : f->kind;
        bool entry = false;
        if (many && !rest.empty()) {
            const std::size_t end = rest.find('.');
            const std::string_view index = rest.substr(0, end);
            if (!whole_index(index) || (f->count > 1 && whole_index(index).value_or(0) >= f->count)) { why = std::string(f->name) + " has no entry " + std::string(index); return false; }
            rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);
            entry = true;
        }
        if (kind == schema::Kind::Struct && !rest.empty() && (!many || entry)) {
            t = schema::find_type(f->type);
            if (t == nullptr) { why = std::string(f->name) + " has a type the registry does not hold"; return false; }
            path = rest;
            continue;
        }
        if (!rest.empty() || (kind != schema::Kind::AssetRef && kind != schema::Kind::EntityRef)) { why = std::string(path) + " holds no asset or entity reference"; return false; }
        if (many && !entry && f->kind != schema::Kind::Buffer) { why = std::string(f->name) + " has " + std::to_string(f->count) + " fixed entries: name one (" + std::string(f->name) + ".0)"; return false; }
        out.kind = kind;
        out.tag = f->type;
        out.list = many && !entry;
        out.first_is = std::string(f->first_is);
        return true;
    }
}
const Value* json_at(const Value& v, std::string_view path) {
    const Value* at = &v;
    while (at != nullptr && !path.empty()) {
        const std::size_t dot = path.find('.');
        const std::string_view part = path.substr(0, dot);
        const std::optional<std::size_t> i = whole_index(part);
        if (at->type() != Type::Array) at = at->find(part);
        else at = i.has_value() && *i < at->as_array().size() ? &at->as_array()[*i] : nullptr;
        path = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
    }
    return at;
}

}  // namespace

namespace {
bool take_names(Session& s, const schema::Type& type, Value& value, const std::string& at, std::string& why);
bool take_names(Session& s, const schema::Field& f, bool entry, Value& value, const std::string& at, std::string& why) {
    const schema::Kind kind = f.kind == schema::Kind::Buffer ? f.element : f.kind;
    if (kind != schema::Kind::AssetRef && kind != schema::Kind::Struct) return true;
    if (!entry && (f.kind == schema::Kind::Buffer || f.count > 1)) {
        if (value.type() != Type::Array) return true;
        for (std::size_t i = 0; i < value.as_array().size(); ++i) if (!take_names(s, f, true, value.as_array()[i], at + "." + std::to_string(i), why)) return false;
        return true;
    }
    if (kind == schema::Kind::Struct) {
        const schema::Type* const t = schema::find_type(f.type);
        return t == nullptr || take_names(s, *t, value, at, why);
    }
    if (value.type() != Type::String || value.as_string().empty()) return true;
    const std::string text = value.as_string();
    if (text.size() == 16 && text.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) return true;
    std::string said;
    std::string id = asset_reference(s, text, f.type, said);
    if (id.empty()) { why = at + " takes an asset's id or its path below assets/: " + said; return false; }
    value = Value(std::move(id));
    return true;
}
bool take_names(Session& s, const schema::Type& type, Value& value, const std::string& at, std::string& why) {
    if (value.type() != Type::Object) return true;
    for (auto& [name, v] : value.as_object())
        for (const schema::Field& f : type.fields) if (f.name == name && !take_names(s, f, false, v, at + "." + name, why)) return false;
    return true;
}
}  // namespace

bool take_asset_names(Session& s, std::string_view type, std::string_view field, Value& value, std::string& why) {
    const schema::Type* t = schema::find_type(type);
    if (t == nullptr) return true;
    if (field.empty()) return take_names(s, *t, value, std::string(type), why);
    for (std::string_view path = field;;) {
        const std::string_view name = path.substr(0, path.find('.'));
        const schema::Field* f = nullptr;
        for (const schema::Field& x : t->fields) if (x.name == name) f = &x;
        if (f == nullptr) return true;  // the command names the field it does not find
        path = path.size() == name.size() ? std::string_view{} : path.substr(name.size() + 1);
        const bool entry = !path.empty() && (f->kind == schema::Kind::Buffer || f->count > 1);
        if (entry) path = path.find('.') == std::string_view::npos ? std::string_view{} : path.substr(path.find('.') + 1);
        if (path.empty()) return take_names(s, *f, entry, value, std::string(type) + "." + std::string(field), why);
        t = schema::find_type(f->type);
        if (t == nullptr) return true;
    }
}

bool reference_field(std::string_view type, std::string_view path) {
    const schema::Type* st = schema::find_type(type);
    ReferencePath at;
    std::string why;
    return st != nullptr && st->is_component && reference_path(*st, path, at, why);
}
bool sprite_field(std::string_view type, std::string_view path) {
    const schema::Type* st = schema::find_type(type);
    ReferencePath at;
    std::string why;
    return st != nullptr && st->is_component && reference_path(*st, path, at, why) && at.kind == schema::Kind::AssetRef && at.tag == core::fnv1a64("sprite");
}

namespace {
constexpr CommandParam kReference[] = {
    {"id", "string", "local id ('primary' for the selection's primary)", false},
    {"ids", "array", "local ids, all edited in one undo step (default: the whole selection, as the Inspector edits it)", false},
    {"type", "string", "component type", true},
    {"field", "string", "dotted path of an asset or entity reference (MeshRenderer: mesh), of a list of them (materials) or of one entry (materials.2)", true},
    {"assets", "array", "for an asset field: assets by path below assets/ (a model's part as <path>#<name>) or by id", false},
    {"entities", "array", "for an entity field: entities of the active scene by local id, else by their path of names from the root (Level/Door); an id is tried first", false},
    {"index", "number", "a list: the entry the references go in front of (default: after the last)", false}};
CommandResult property_assign(Session& s, const CommandArgs& a) {
    const scene::Document& doc = *s.active()->doc;
    std::vector<scene::LocalId> ids;
    if (const Value* v = a.get("ids"); v != nullptr) {
        std::vector<std::string> named;
        if (!read_list(a, "ids", named)) return CommandResult::fail("ids is a list of local ids");
        for (const std::string& id : named) ids.push_back(id == "primary" ? s.primary() : scene::LocalId::parse(id));
    } else if (!a.str("id").empty()) {
        ids.push_back(a.str("id") == "primary" ? s.primary() : scene::LocalId::parse(a.str("id")));
    } else {
        if (s.primary().valid()) ids.push_back(s.primary());
        for (const scene::LocalId id : s.selection()) if (id != s.primary()) ids.push_back(id);
    }
    if (ids.empty()) return CommandResult::fail("no entity named and none selected");
    const std::string type = a.str("type"), field = a.str("field");
    const schema::Type* st = schema::find_type(type);
    if (st == nullptr || !st->is_component) return CommandResult::fail("no component type " + type);
    ReferencePath at;
    std::string why;
    if (!reference_path(*st, field, at, why)) return CommandResult::fail(why);
    const bool takes_assets = at.kind == schema::Kind::AssetRef;
    std::vector<std::string> assets_named, entities_named;
    if (!read_list(a, "assets", assets_named) || !read_list(a, "entities", entities_named)) return CommandResult::fail("assets and entities are lists of text");
    const std::vector<std::string>& items = takes_assets ? assets_named : entities_named;
    if (!(takes_assets ? entities_named : assets_named).empty() || items.empty())
        return CommandResult::fail(type + "." + field + (takes_assets ? " holds " + asset_tag_title(at.tag) + " assets: pass assets" : " holds entities: pass entities"));
    std::vector<std::string> values, refused;
    for (const std::string& item : items) {
        std::string name, reason;
        const std::string value = takes_assets ? asset_reference(s, item, at.tag, reason) : entity_reference(s, item, {}, name, reason);
        if (value.empty()) refused.push_back(reason); else values.push_back(value);
    }
    if (!refused.empty()) {
        std::string text = type + "." + field + " takes " + (refused.size() == items.size() ? "none of them" : "not all of them") + ":";
        for (const std::string& r : refused) text += "\n  " + r;
        return CommandResult::fail(text);
    }
    if (!at.list && values.size() != 1) return CommandResult::fail(type + "." + field + " holds one reference: pass one (a list takes several)");
    if (a.get("index") != nullptr && !at.list) return CommandResult::fail("index is for a list; " + type + "." + field + " holds one reference");
    std::uint64_t index = 0;
    if (!a.whole("index", 0, 0, 1u << 20, index, why)) return CommandResult::fail(why);
    Array per_entity;
    for (std::size_t n = 0; n < ids.size(); ++n) {
        const scene::Entity* e = doc.find(ids[n]);
        if (e == nullptr) return CommandResult::fail("no entity " + ids[n].str() + " in " + s.active()->name);
        const std::map<std::string, Value> components = e->prefab != nullptr ? prefab_effective_root_components(s, *e) : e->components;
        const auto it = components.find(type);
        if (it == components.end()) return CommandResult::fail(e->name + " has no " + type);
        const Value* now = json_at(it->second, field);
        if (!at.list) {
            const std::size_t last = field.rfind('.');
            const Value* holder = now == nullptr && last != std::string::npos ? json_at(it->second, std::string_view(field).substr(0, last)) : nullptr;
            if (holder != nullptr && holder->type() == Type::Array) return CommandResult::fail(e->name + "'s " + field.substr(0, last) + " has no entry " + field.substr(last + 1));
            per_entity.emplace_back(values.front());
            continue;
        }
        Array list = now != nullptr && now->type() == Type::Array ? now->as_array() : Array{};
        // an empty first_is list starts with its field, so the field keeps its value and the items follow it
        const std::size_t last = field.rfind('.');
        const std::string beside = last == std::string::npos ? at.first_is : field.substr(0, last + 1) + at.first_is;
        if (const Value* first = at.first_is.empty() || !list.empty() ? nullptr : json_at(it->second, beside); first != nullptr && first->type() == Type::String && !first->as_string().empty()) list.push_back(*first);
        std::size_t at_entry = list.size();
        if (a.get("index") != nullptr) {
            if (n == 0 && index > list.size()) return CommandResult::fail("index " + std::to_string(index) + " is past the end of " + e->name + "'s " + field + " (" + std::to_string(list.size()) + " entries)");
            at_entry = std::min<std::size_t>(static_cast<std::size_t>(index), list.size());
        }
        if (at_entry == 0 && !list.empty() && !at.first_is.empty()) return CommandResult::fail("entry 0 of " + field + " is " + at.first_is + ": insert at index 1 or more, or set " + at.first_is);
        std::vector<Value> added;
        for (const std::string& v : values) added.emplace_back(v);
        list.insert(list.begin() + static_cast<std::ptrdiff_t>(at_entry), added.begin(), added.end());
        per_entity.emplace_back(Value(std::move(list)));
    }
    Array named, sprites;
    for (const scene::LocalId id : ids) named.emplace_back(id.str());
    const auto note_sprites = [&](const CommandResult& r) { if (const Value* made = r.value.find("made_sprites"); made != nullptr) for (const Value& path : made->as_array()) sprites.push_back(path); };
    // a prefab instance takes its edit as an override, which property.set makes for one entity: one call each, joined into one step
    const bool one_by_one = ids.size() > 1 && std::any_of(ids.begin(), ids.end(), [&](scene::LocalId id) { const scene::Entity* e = doc.find(id); return e != nullptr && e->prefab != nullptr; });
    if (one_by_one) {
        const std::size_t mark = s.undo_mark();
        CommandLogHold logged(s);
        for (std::size_t n = 0; n < ids.size(); ++n) {
            CommandResult r = s.run("property.set", Value(Object{{"id", named[n]}, {"type", Value(type)}, {"field", Value(field)}, {"value", per_entity[n]}}));
            if (r.ok) { note_sprites(r); continue; }
            s.join_undo(mark);
            if (n > 0) (void)s.undo();
            logged.drop();
            return r;
        }
        s.join_undo(mark);
    } else {
        const Value args = ids.size() == 1 ? Value(Object{{"id", named.front()}, {"type", Value(type)}, {"field", Value(field)}, {"value", per_entity.front()}})
                                           : Value(Object{{"ids", Value(named)}, {"type", Value(type)}, {"field", Value(field)}, {"values", Value(per_entity)}});
        CommandResult r = s.run("property.set", args);
        if (!r.ok) return r;
        note_sprites(r);
    }
    Array refs;
    for (const std::string& v : values) refs.emplace_back(v);
    Object out{{"ids", Value(std::move(named))}, {"field", Value(field)}, {"references", Value(std::move(refs))}, {"values", Value(std::move(per_entity))}};
    if (!sprites.empty()) out.emplace_back("made_sprites", Value(std::move(sprites)));
    return CommandResult::success(Value(std::move(out)));
}
JAGE_EDITOR_COMMAND("property.assign", "Assign Reference", "Entity", "", "assigns assets by path or entities to a reference field, or inserts them into a list of references, on every named entity in one undo step (a drop on an Inspector field)", kReference, &property_assign, true, true, false, None);  // the property.set it runs is recorded

// The part of an entity's mesh a world ray hits first; 0 when the mesh does not say. The model is read in the function it gives, on any thread.
std::function<std::size_t()> part_under(Session& s, const scene::Entity& e, scene::LocalId id, const float origin[3], const float direction[3]) {
    const auto none = [] { return std::size_t{0}; };
    const auto renderer = e.components.find("MeshRenderer");
    const Value* mesh = renderer != e.components.end() ? renderer->second.find("mesh") : nullptr;
    if (mesh == nullptr || mesh->type() != Type::String || s.assets() == nullptr) return none;
    const assets::AssetId want = assets::AssetId::parse(mesh->as_string());
    const auto record = s.assets()->find_subasset_owner(want);
    if (record == nullptr) return none;
    const scene::Mat4 to_local = prefab_world_matrix(s, *s.active()->doc, id).inverse();
    const auto apply = [&](const float v[3], float w) {
        std::array<float, 3> out{};
        for (int r = 0; r < 3; ++r) out[static_cast<std::size_t>(r)] = static_cast<float>(to_local.at(r, 0)) * v[0] + static_cast<float>(to_local.at(r, 1)) * v[1] + static_cast<float>(to_local.at(r, 2)) * v[2] + static_cast<float>(to_local.at(r, 3)) * w;
        return out;
    };
    const std::array<float, 3> o = apply(origin, 1), d = apply(direction, 0);
    return [record, want, o, d] {
        assets::Model m;
        if (!load_model(*record, m)) return std::size_t{0};
        float nearest = std::numeric_limits<float>::max();
        std::size_t part = 0;
        for (const assets::MeshData& data : m.meshes) {
            if (!(assets::AssetId::sub(record->id, "mesh:" + data.name) == want)) continue;
            for (std::size_t p = 0; p < data.primitives.size(); ++p) {
                const assets::MeshPrimitive& prim = data.primitives[p];
                for (std::size_t t = 0; t + 2 < prim.indices.size(); t += 3) {
                    const assets::Vec3 &a = prim.positions[prim.indices[t]], &b = prim.positions[prim.indices[t + 1]], &c = prim.positions[prim.indices[t + 2]];
                    const float e1[3] = {b.x - a.x, b.y - a.y, b.z - a.z}, e2[3] = {c.x - a.x, c.y - a.y, c.z - a.z};
                    const float h[3] = {d[1] * e2[2] - d[2] * e2[1], d[2] * e2[0] - d[0] * e2[2], d[0] * e2[1] - d[1] * e2[0]};
                    const float det = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
                    if (std::fabs(det) < 1e-12f) continue;
                    const float f[3] = {o[0] - a.x, o[1] - a.y, o[2] - a.z};
                    const float u = (f[0] * h[0] + f[1] * h[1] + f[2] * h[2]) / det;
                    const float q[3] = {f[1] * e1[2] - f[2] * e1[1], f[2] * e1[0] - f[0] * e1[2], f[0] * e1[1] - f[1] * e1[0]};
                    const float v = (d[0] * q[0] + d[1] * q[1] + d[2] * q[2]) / det, along = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) / det;
                    if (u < 0 || v < 0 || u + v > 1 || along <= 0 || along >= nearest) continue;
                    nearest = along;
                    part = p;
                }
            }
        }
        return part;
    };
}
// The dropped material, or texture set, goes on the part under the pointer; in a window the model that says which one is read beside the frames.
void assign_dropped(Session& s, const std::string& material, const std::vector<std::string>& pictures, const std::string& document, scene::LocalId id, std::function<std::size_t()> find) {
    const auto part = std::make_shared<std::size_t>(0);
    const auto assign = [material, pictures, document, id, part](Session& to) {
        const InDocument there(to, document);
        if (to.active() == nullptr || to.active()->name != document || to.active()->doc->find(id) == nullptr) {
            to.log(core::Severity::Warning, "editor", "the material was not set: the object it was dropped on is gone");
            return;
        }
        if (!pictures.empty()) { bring_in_on(to, pictures, id, *part); return; }
        (void)to.run("material.assign", Value(Object{{"id", Value(id.str())}, {"path", Value(material)}, {"slot", Value(static_cast<std::int64_t>(*part))}}));
    };
    static std::uint64_t drops = 0;
    std::string error;
    const auto look = [part, find = std::move(find)] { *part = find(); };
    if (s.saves_beside() && s.start_background("material-drop-" + std::to_string(++drops), "Set the material", look, assign, error)) return;
    look();
    assign(s);
}
}  // namespace

// ---- the Scene view ----
struct SceneDrop::Preview {
    struct Triangle { std::array<float, 3> p[3]; float area = 0; };
    std::vector<Triangle> triangles;
    std::atomic<bool> ready{false};
};

namespace {
constexpr std::size_t kPreviewTriangles = 6000;  // the largest ones: the shape, not its detail
}

std::array<float, 3> scene_point(Session& s, const ui::Rect& view, float x, float y, scene::LocalId* on, std::string* in) {
    const float px = x - view.x, py = y - view.y;
    const Camera ec = effective_scene_camera(s, view.width, view.height);
    float o[3], d[3];
    view_ray(ec, view.width, view.height, px, py, o, d);
    SceneView& scene = scene_view(s);
    player::annotate::Pick3D hit;
    std::string error;
    const float k = scene.scale();
    const auto cx = static_cast<std::uint32_t>(std::max(0.0f, px * k)), cy = static_cast<std::uint32_t>(std::max(0.0f, py * k));
    if (scene.available() && on != nullptr) {
        std::vector<scene::LocalId> ids;
        std::vector<SceneView::Under> under;
        if (scene.pick(cx, cy, 1, 1, ids, error, false, false, in) && !ids.empty()) *on = ids.front();
        else if (scene.pick_through(cx, cy, under, error) && !under.empty()) { *on = under.front().id; if (in != nullptr) *in = under.front().document; }
    }
    if (s.camera.mode_2d) {
        const float along = std::fabs(d[2]) > 1e-4f ? -o[2] / d[2] : 0.0f;
        double sx = static_cast<double>(o[0] + d[0] * along);
        double sy = static_cast<double>(o[1] + d[1] * along);
        snap_point_2d(s, sx, sy);
        return {static_cast<float>(sx), static_cast<float>(sy), 0.0f};
    }
    if (scene.available() && scene.pick_detail(cx, cy, hit, error) && hit.hit) return hit.world_pos;
    // the picked detail knows meshes; a shape made of brushes answers the ray
    if (SurfaceHit surface; scene.available() && surface_ray(s, {o[0], o[1], o[2]}, {d[0], d[1], d[2]}, 100000, {}, surface, false)) return {surface.point.x, surface.point.y, surface.point.z};
    // the ground where nothing stands, and the camera's focus where the ray never reaches it
    const float along = std::fabs(d[1]) > 1e-4f ? -o[1] / d[1] : -1;
    const float t = along > 0 && along < 500 ? along : std::max(1.0f, s.camera.focus);
    std::array<float, 3> at{o[0] + d[0] * t, along > 0 && along < 500 ? 0.0f : o[1] + d[1] * t, o[2] + d[2] * t};
    if (s.snap.enabled && s.snap.move > 0) for (const std::size_t i : {std::size_t{0}, std::size_t{2}}) at[i] = std::round(at[i] / s.snap.move) * s.snap.move;
    return at;
}

void SceneDrop::aim(Session& s, const ui::Rect& view, float x, float y) {
    if (x == x_ && y == y_) return;
    x_ = x;
    y_ = y;
    entity_ = {};
    in_.clear();
    at_ = scene_point(s, view, x, y, &entity_, &in_);
}

void SceneDrop::over(Session& s, const ui::Rect& view, ui::DragEvent& e) {
    if (s.active() == nullptr) return;
    const std::string material = material_drop(s, e.data);
    const Placeables things = material.empty() ? placeables(s, e.data, s.camera.mode_2d) : Placeables{};
    const bool pictures = material.empty() && !things.any() && !texture_set_drop(s, e.data).empty();  // sprites in the 2D view stay sprites
    if (material.empty() && !pictures && !things.any()) return;
    if (s.playing()) { e.refused = true; e.verb = "Stop the game to drop assets"; return; }
    aim(s, view, e.x, e.y);
    shown_ = true;
    placing_ = material.empty() && !pictures;
    if (!placing_) {
        std::string why = "No object here";
        const OpenDocument* d = s.document(in_);
        material_on_ = d != nullptr ? material_target(*d->doc, entity_, why) : scene::LocalId{};
        if (pictures && !material_on_.valid() && e.data.type == "files") why = "Drop the pictures on an object, or into the Project window";
        if (!material_on_.valid()) { e.refused = true; e.verb = std::move(why); return; }
        e.accepted = true;
        e.verb = (pictures ? "Put the texture set on " : "Set the material of ") + d->doc->find(material_on_)->name;
        return;
    }
    e.accepted = true;
    e.verb = "Place here";
    images_ = things.images;
    if (!images_.empty() && things.models.empty()) {
        model_.clear();
        preview_.reset();
        drop_size_ = {1.0f, 1.0f};
        if (s.assets() != nullptr) {
            if (const auto rec = s.assets()->find_path(images_.front()); rec != nullptr && rec->metadata.type() == Type::Object) {
                const auto manifest = s.assets()->manifest_snapshot();
                float ppu = 100.0f;
                if (s.project() != nullptr) {
                    std::string unread;
                    const Value np = assets::new_picture_settings(s.project()->settings(), unread);
                    if (const Value* p = np.type() == Type::Object ? np.find("pixels_per_unit") : nullptr; p != nullptr && p->is_number() && p->as_double() > 0.0)
                        ppu = static_cast<float>(p->as_double());
                }
                if (const assets::ManifestEntry* me = manifest != nullptr ? manifest->find(rec->id) : nullptr; me != nullptr && me->settings.type() == Type::Object) {
                    if (const Value* p = me->settings.find("pixels_per_unit"); p != nullptr && p->is_number() && p->as_double() > 0.0)
                        ppu = static_cast<float>(p->as_double());
                }
                const Value* w = rec->metadata.find("width");
                const Value* h = rec->metadata.find("height");
                if (w != nullptr && w->is_number() && w->as_double() > 0.0 && h != nullptr && h->is_number() && h->as_double() > 0.0) {
                    drop_size_ = {std::max(0.1f, static_cast<float>(w->as_double()) / ppu), std::max(0.1f, static_cast<float>(h->as_double()) / ppu)};
                }
            }
        }
        return;
    }
    const std::string first = things.models.empty() ? std::string() : things.models.front();
    if (first == model_) return;
    model_ = first;
    preview_.reset();
    const auto record = !first.empty() && s.assets() != nullptr ? s.assets()->find_path(first) : nullptr;
    if (record == nullptr) return;
    preview_ = std::make_shared<Preview>();
    jobs::JobDesc job;
    job.name = "drop-preview";
    job.subsystem = "editor";
    job.background = true;
    job.fn = [record, out = preview_] {
        assets::Model m;
        if (load_model(*record, m)) for (std::size_t n = 0; n < m.nodes.size(); ++n) {
            const int mesh = m.nodes[n].mesh;
            if (mesh < 0 || static_cast<std::size_t>(mesh) >= m.meshes.size()) continue;
            for (const assets::MeshPrimitive& prim : m.meshes[static_cast<std::size_t>(mesh)].primitives)
                for (std::size_t t = 0; t + 2 < prim.indices.size(); t += 3) {
                    Preview::Triangle tri;
                    for (std::size_t c = 0; c < 3; ++c) { const assets::Vec3& p = prim.positions[prim.indices[t + c]]; tri.p[c] = in_model(m, static_cast<int>(n), {p.x, p.y, p.z}); }
                    const float a[3] = {tri.p[1][0] - tri.p[0][0], tri.p[1][1] - tri.p[0][1], tri.p[1][2] - tri.p[0][2]}, b[3] = {tri.p[2][0] - tri.p[0][0], tri.p[2][1] - tri.p[0][1], tri.p[2][2] - tri.p[0][2]};
                    tri.area = std::hypot(a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]);
                    out->triangles.push_back(tri);
                }
        }
        if (out->triangles.size() > kPreviewTriangles) {
            std::nth_element(out->triangles.begin(), out->triangles.begin() + kPreviewTriangles, out->triangles.end(), [](const Preview::Triangle& a, const Preview::Triangle& b) { return a.area > b.area; });
            out->triangles.resize(kPreviewTriangles);
        }
        out->ready.store(true, std::memory_order_release);
        platform::wake_events();
    };
    jobs::run(std::move(job));
}

void SceneDrop::drop(Session& s, const ui::Rect& view, const ui::DragEvent& e) {
    const std::string material = material_drop(s, e.data);
    const Placeables things = placeables(s, e.data, s.camera.mode_2d);
    const std::vector<std::string> pictures = material.empty() && !things.any() ? texture_set_drop(s, e.data) : std::vector<std::string>{};
    x_ = y_ = -1;  // what stands under a resting pointer may have loaded since
    aim(s, view, e.x, e.y);
    if (!material.empty() || !pictures.empty()) {
        // the command works in the active document: the picked object's becomes it, or nothing is coloured
        const auto activated = [&] { const Session::AtOnce now(s); return s.run("scene.activate", Value(Object{{"name", Value(in_)}})).ok; };
        const bool there = s.active() != nullptr && entity_.valid() && (s.active()->name == in_ || activated()) && s.active()->name == in_;
        const scene::Entity* on = there ? s.active()->doc->find(entity_) : nullptr;
        if (entity_.valid() && on == nullptr) s.log(core::Severity::Warning, "editor", "the material was not set: the scene " + in_ + " that holds the object could not be made the active one");
        if (on != nullptr) {
            float o[3], d[3];
            view_ray(effective_scene_camera(s, view.width, view.height), view.width, view.height, e.x - view.x, e.y - view.y, o, d);
            assign_dropped(s, material, pictures, in_, entity_, part_under(s, *on, entity_, o, d));
        }
    } else if (things.any()) {
        Array paths, prefabs;
        for (const std::string& p : things.models) paths.emplace_back(p);
        for (const std::string& p : things.images) paths.emplace_back(p);
        for (const std::string& p : things.prefabs) prefabs.emplace_back(p);
        Array position;  // to the millimetre in 3D; exact in 2D so 1/ppu pixel steps stay exact
        if (s.camera.mode_2d) {
            double sx = static_cast<double>(at_[0]), sy = static_cast<double>(at_[1]);
            const double sw = !things.images.empty() ? static_cast<double>(drop_size_[0]) : 0.0;
            const double sh = !things.images.empty() ? static_cast<double>(drop_size_[1]) : 0.0;
            snap_point_2d(s, sx, sy, sw, sh);
            position.emplace_back(sx);
            position.emplace_back(sy);
            position.emplace_back(static_cast<double>(at_[2]));
        } else {
            for (const float v : at_) position.emplace_back(std::round(static_cast<double>(v) * 1000) / 1000 + 0.0);
        }
        (void)s.run("asset.place", Value(Object{{"paths", Value(std::move(paths))}, {"prefabs", Value(std::move(prefabs))}, {"position", Value(std::move(position))}}));
    }
    leave();
}

void SceneDrop::paint(Session& s, ui::DrawList& out, const ui::Rect& view) const {
    if (!shown_) return;
    if (s.camera.mode_2d && placing_ && !images_.empty() && preview_ == nullptr) {
        paint_scene_2d_drop(s, out, view, at_, drop_size_);
        return;
    }
    const Camera ec = effective_scene_camera(s, view.width, view.height);
    const auto screen = [&](const std::array<float, 3>& p, float& x, float& y, float& depth) {
        if (!world_to_view(ec, view.width, view.height, p.data(), x, y, depth)) return false;
        x += view.x;
        y += view.y;
        return true;
    };
    // a ring on the ground half a metre wide, then the model's shape
    const ui::Color accent = ui::Color::rgba(0.30f, 0.62f, 1.0f, 0.95f);
    if (!placing_) {
        float lo[3], hi[3];
        SceneView& scene = scene_view(s);
        if (!material_on_.valid() || !scene.drawn_bounds(scene.world_entities(std::span(&material_on_, 1), &in_), lo, hi, true)) return;
        const auto corner = [&](unsigned i) { return std::array<float, 3>{(i & 1u) != 0 ? hi[0] : lo[0], (i & 2u) != 0 ? hi[1] : lo[1], (i & 4u) != 0 ? hi[2] : lo[2]}; };
        for (unsigned i = 0; i < 8; ++i) for (const unsigned axis : {1u, 2u, 4u}) {
            float ax = 0, ay = 0, bx = 0, by = 0, depth = 0;
            if ((i & axis) == 0 && screen(corner(i), ax, ay, depth) && screen(corner(i | axis), bx, by, depth)) out.polyline(std::vector<float>{ax, ay, bx, by}, 2, accent, false);
        }
        return;
    }
    std::vector<float> ring;
    for (int i = 0; i < 32; ++i) {
        const float a = static_cast<float>(i) * 0.19634954f;
        float x = 0, y = 0, depth = 0;
        if (!screen({at_[0] + 0.5f * std::cos(a), at_[1], at_[2] + 0.5f * std::sin(a)}, x, y, depth)) { ring.clear(); break; }
        ring.push_back(x);
        ring.push_back(y);
    }
    if (!ring.empty()) out.polyline(ring, 2, accent, true);
    if (preview_ == nullptr || !preview_->ready.load(std::memory_order_acquire)) return;
    struct Shown { float depth; ui::MeshVertex v[3]; };
    std::vector<Shown> faces;
    faces.reserve(preview_->triangles.size());
    for (const Preview::Triangle& t : preview_->triangles) {
        Shown f{0, {}};
        bool ok = true;
        const float a[3] = {t.p[1][0] - t.p[0][0], t.p[1][1] - t.p[0][1], t.p[1][2] - t.p[0][2]}, b[3] = {t.p[2][0] - t.p[0][0], t.p[2][1] - t.p[0][1], t.p[2][2] - t.p[0][2]};
        const float ny = t.area > 0 ? (a[2] * b[0] - a[0] * b[2]) / t.area : 0;
        const float lit = 0.55f + 0.45f * std::max(0.0f, ny);
        for (std::size_t c = 0; c < 3 && ok; ++c) {
            float x = 0, y = 0, depth = 0;
            ok = screen({t.p[c][0] + at_[0], t.p[c][1] + at_[1], t.p[c][2] + at_[2]}, x, y, depth);
            f.depth += depth;
            f.v[c] = ui::MeshVertex{x, y, 0, 0, ui::Color::rgba(0.45f * lit, 0.70f * lit, 1.0f * lit, 0.85f)};
        }
        if (ok) faces.push_back(f);
    }
    std::sort(faces.begin(), faces.end(), [](const Shown& p, const Shown& q) { return p.depth > q.depth; });
    std::vector<ui::MeshVertex> vertices;
    std::vector<std::uint32_t> indices;
    for (const Shown& f : faces) for (const ui::MeshVertex& v : f.v) { indices.push_back(static_cast<std::uint32_t>(vertices.size())); vertices.push_back(v); }
    if (!vertices.empty()) out.mesh(vertices, indices, 0);
}

}  // namespace jage::editor
