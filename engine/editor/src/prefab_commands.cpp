#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/preferences.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "document_steps.hpp"
#include "held_prefabs.hpp"
#include "names_elsewhere.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/asset_create.hpp"
#include "jage/text/natural.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/migrate.hpp"
#include "jage/schema/schema.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

Value obj(std::initializer_list<std::pair<const char*, Value>> fields) {
    Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return Value(std::move(o));
}

bool json_equal(const Value& a, const Value& b) {
    if (a.type() != b.type()) return false;
    switch (a.type()) {
        case core::json::Type::Null: return true;
        case core::json::Type::Bool: return a.as_bool() == b.as_bool();
        case core::json::Type::Int: return a.as_int() == b.as_int();
        case core::json::Type::Double: return a.as_double() == b.as_double();
        case core::json::Type::String: return a.as_string() == b.as_string();
        case core::json::Type::Array: {
            const Array& x = a.as_array();
            const Array& y = b.as_array();
            if (x.size() != y.size()) return false;
            for (std::size_t i = 0; i < x.size(); ++i) if (!json_equal(x[i], y[i])) return false;
            return true;
        }
        case core::json::Type::Object: {
            const Object& x = a.as_object();
            const Object& y = b.as_object();
            if (x.size() != y.size()) return false;
            for (std::size_t i = 0; i < x.size(); ++i) if (x[i].first != y[i].first || !json_equal(x[i].second, y[i].second)) return false;
            return true;
        }
    }
    return false;
}

bool is_placement_component(std::string_view type) noexcept {
    return type == "Transform" || type == "AffineTransform" || type == "WorldPosition";
}

Value* walk_field(Value& v, std::string_view path) {
    Value* cur = &v;
    std::size_t i = 0;
    while (i <= path.size()) {
        const std::size_t dot = path.find('.', i);
        const std::string key(path.substr(i, dot == std::string_view::npos ? std::string_view::npos : dot - i));
        if (key.empty()) return nullptr;
        if (cur->type() == core::json::Type::Array) {
            std::size_t idx = 0;
            for (const char c : key) {
                if (c < '0' || c > '9') return nullptr;
                idx = idx * 10 + static_cast<std::size_t>(c - '0');
            }
            if (idx >= cur->as_array().size()) return nullptr;
            cur = &cur->as_array()[idx];
        } else {
            cur = cur->find(key);
            if (cur == nullptr) return nullptr;
        }
        if (dot == std::string_view::npos) break;
        i = dot + 1;
    }
    return cur;
}

const Value* walk_field_const(const Value& v, std::string_view path) {
    const Value* cur = &v;
    std::size_t i = 0;
    while (i <= path.size()) {
        const std::size_t dot = path.find('.', i);
        const std::string key(path.substr(i, dot == std::string_view::npos ? std::string_view::npos : dot - i));
        if (key.empty()) return nullptr;
        if (cur->type() == core::json::Type::Array) {
            std::size_t idx = 0;
            for (const char c : key) {
                if (c < '0' || c > '9') return nullptr;
                idx = idx * 10 + static_cast<std::size_t>(c - '0');
            }
            if (idx >= cur->as_array().size()) return nullptr;
            cur = &cur->as_array()[idx];
        } else {
            cur = cur->find(key);
            if (cur == nullptr) return nullptr;
        }
        if (dot == std::string_view::npos) break;
        i = dot + 1;
    }
    return cur;
}

scene::LocalId resolve_id_arg(const CommandArgs& a, std::string_view key, Session& s) {
    const std::string t = a.str(key);
    return t.empty() ? s.primary() : scene::LocalId::parse(t);
}

std::uint32_t sibling_index(const scene::Document& doc, scene::LocalId id) {
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return 0xFFFFFFFFu;
    const std::vector<scene::LocalId>& list = e->parent.valid() ? doc.find(e->parent)->children : doc.roots();
    const auto it = std::find(list.begin(), list.end(), id);
    return it == list.end() ? 0xFFFFFFFFu : static_cast<std::uint32_t>(it - list.begin());
}

std::string prefab_base_name(std::string_view name_or_path) {
    const std::size_t slash = name_or_path.rfind('/');
    return slash == std::string_view::npos ? std::string(name_or_path) : std::string(name_or_path.substr(slash + 1));
}

const scene::DocumentEntry* find_prefab_entry(const scene::Project& project, std::string_view spec) {
    if (spec.empty()) return nullptr;
    if (const scene::DocumentEntry* by_path = project.document_by_path(spec); by_path != nullptr && by_path->kind == "prefab") return by_path;
    if (const scene::DocumentEntry* by_name = project.document(spec); by_name != nullptr && by_name->kind == "prefab") return by_name;
    if (spec.starts_with("prefabs/")) {
        if (const scene::DocumentEntry* stripped = project.document(spec.substr(8)); stripped != nullptr && stripped->kind == "prefab") return stripped;
    }
    return nullptr;
}

}  // namespace

scene::Document clone_document(const scene::Document& src) {
    scene::Document dst;
    dst.set_name(src.name());
    dst.set_kind(src.kind());
    dst.set_layer(src.layer());
    dst.singletons() = src.singletons();
    std::vector<scene::Issue> ignored;
    for (const scene::LocalId r : src.roots()) (void)dst.entity_from_json(src.entity_json(r), {}, "clone", ignored);
    if (src.next_id().value > 1) dst.reserve_id(scene::LocalId{src.next_id().value - 1});
    return dst;
}

namespace {

// Filters a selection down to topmost entities in document preorder (sibling order).
std::vector<scene::LocalId> topmost_entities(const scene::Document& doc, const std::vector<scene::LocalId>& ids) {
    std::set<scene::LocalId> selected;
    for (const scene::LocalId id : ids) if (doc.find(id) != nullptr) selected.insert(id);
    std::set<scene::LocalId> topmost;
    for (const scene::LocalId id : selected) {
        bool under = false;
        for (const scene::LocalId other : selected) {
            if (other != id && doc.is_ancestor(other, id)) { under = true; break; }
        }
        if (!under) topmost.insert(id);
    }
    std::vector<scene::LocalId> ordered;
    std::function<void(scene::LocalId)> visit = [&](scene::LocalId cur) {
        if (topmost.contains(cur)) { ordered.push_back(cur); return; }
        const scene::Entity* e = doc.find(cur);
        if (e == nullptr) return;
        for (const scene::LocalId c : e->children) visit(c);
    };
    for (const scene::LocalId r : doc.roots()) visit(r);
    return ordered;
}

bool read_vec3(const Value* v, double out[3]) {
    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != 3) return false;
    for (std::size_t i = 0; i < 3; ++i) {
        const Value& e = v->as_array()[i];
        if (e.type() != core::json::Type::Double && e.type() != core::json::Type::Int) return false;
        out[i] = e.as_double();
    }
    return true;
}

bool read_affine12(const Value* comp, double out[12]) {
    if (comp == nullptr) return false;
    const Value* m = comp->find("matrix");
    if (m == nullptr || m->type() != core::json::Type::Array || m->as_array().size() != 12) return false;
    for (std::size_t i = 0; i < 12; ++i) {
        const Value& e = m->as_array()[i];
        if (e.type() != core::json::Type::Double && e.type() != core::json::Type::Int) return false;
        out[i] = e.as_double();
    }
    return true;
}

Value make_vec3(double x, double y, double z) {
    return Value(Array{Value(x), Value(y), Value(z)});
}

Value make_affine12_val(const double m[12]) {
    Array arr;
    arr.reserve(12);
    for (int i = 0; i < 12; ++i) arr.emplace_back(m[i]);
    return obj({{"matrix", Value(std::move(arr))}});
}

Value make_identity_transform(double x, double y, double z) {
    return obj({
        {"position", make_vec3(x, y, z)},
        {"rotation", Value(Array{Value(0.0), Value(0.0), Value(0.0), Value(1.0)})},
        {"scale", make_vec3(1.0, 1.0, 1.0)},
    });
}

Value transform_to_json(const scene::Transform& t) {
    return obj({
        {"position", make_vec3(static_cast<double>(t.position.x), static_cast<double>(t.position.y), static_cast<double>(t.position.z))},
        {"rotation", Value(Array{Value(static_cast<double>(t.rotation.x)), Value(static_cast<double>(t.rotation.y)), Value(static_cast<double>(t.rotation.z)), Value(static_cast<double>(t.rotation.w))})},
        {"scale", make_vec3(static_cast<double>(t.scale.x), static_cast<double>(t.scale.y), static_cast<double>(t.scale.z))},
    });
}

void mat4_to_affine12(const scene::Mat4& m, double out[12]) {
    for (int col = 0; col < 4; ++col) {
        out[col * 3 + 0] = static_cast<double>(m.at(0, col));
        out[col * 3 + 1] = static_cast<double>(m.at(1, col));
        out[col * 3 + 2] = static_cast<double>(m.at(2, col));
    }
}

void copy_subtree_into_prefab(const scene::Document& src, scene::LocalId id, scene::Document& dst, scene::LocalId parent,
                              std::map<scene::LocalId, scene::LocalId>& map, std::vector<scene::LocalId>& created,
                              const std::vector<std::uint64_t>* preset_stables, std::size_t& stable_cursor) {
    const scene::Entity* e = src.find(id);
    if (e == nullptr) return;
    const std::uint64_t preset = (preset_stables != nullptr && stable_cursor < preset_stables->size()) ? (*preset_stables)[stable_cursor++] : 0;
    scene::Entity& n = dst.create(e->name, parent, {}, preset);
    map[id] = n.id;
    created.push_back(n.id);
    n.components = e->components;
    n.component_order = e->component_order;
    if (e->prefab != nullptr) n.prefab = std::make_unique<scene::PrefabInstance>(*e->prefab);
    for (const scene::LocalId c : e->children) copy_subtree_into_prefab(src, c, dst, n.id, map, created, preset_stables, stable_cursor);
}

// Unified identity and reference rewrite table shared by create, apply, unpack and replace.
struct RefRewriteSpec {
    std::map<scene::LocalId, std::string> local_map;
    std::map<std::uint64_t, std::string> stable_map;
    bool clear_unmapped_local = false;
    bool clear_unmapped_stable = false;
};

struct ExternalRefHit {
    std::string field_path;
    std::string original_ref;
};

bool rewrite_one_ref_cell(core::json::Value& cell, const RefRewriteSpec& spec, std::string_view field_path,
                          std::vector<ExternalRefHit>* external_out) {
    if (cell.type() != core::json::Type::String) return false;
    const std::string orig = cell.as_string();
    if (orig.empty()) return false;
    if (std::uint64_t st_id = 0; scene::parse_stable_ref(orig, st_id)) {
        if (const auto it = spec.stable_map.find(st_id); it != spec.stable_map.end()) {
            if (it->second == orig) return false;
            cell = Value(it->second);
            return true;
        }
        if (spec.clear_unmapped_stable) {
            if (external_out != nullptr) external_out->push_back(ExternalRefHit{std::string(field_path), orig});
            cell = Value("");
            return true;
        }
        return false;
    }
    const scene::LocalId lid = scene::LocalId::parse(orig);
    if (!lid.valid()) return false;
    if (const auto it = spec.local_map.find(lid); it != spec.local_map.end()) {
        if (it->second == orig) return false;
        cell = Value(it->second);
        return true;
    }
    if (spec.clear_unmapped_local) {
        if (external_out != nullptr) external_out->push_back(ExternalRefHit{std::string(field_path), orig});
        cell = Value("");
        return true;
    }
    return false;
}

bool rewrite_component_refs(std::string_view comp_type, Value& comp_val, const RefRewriteSpec& spec,
                            std::vector<ExternalRefHit>* external_out = nullptr) {
    const schema::ReadScope read("scene");
    const schema::Type* st = schema::find_type(comp_type);
    if (st == nullptr) return false;
    bool changed = false;
    scene::visit_entity_refs(*st, comp_val, [&](std::string_view fpath, Value& cell) {
        if (rewrite_one_ref_cell(cell, spec, fpath, external_out)) changed = true;
    });
    return changed;
}

bool parse_override_comp_field(std::string_view ov_path, std::string& comp, std::string& field) {
    const std::size_t last = ov_path.rfind('/');
    if (last == std::string_view::npos) return false;
    const std::size_t prev = last > 0 ? ov_path.rfind('/', last - 1) : std::string_view::npos;
    comp = std::string(prev == std::string_view::npos ? ov_path.substr(0, last) : ov_path.substr(prev + 1, last - prev - 1));
    field = std::string(ov_path.substr(last + 1));
    return !comp.empty() && !field.empty();
}

bool rewrite_override_refs(std::string_view ov_path, Value& ov_val, const RefRewriteSpec& spec,
                           std::vector<ExternalRefHit>* external_out = nullptr) {
    std::string comp, field;
    if (!parse_override_comp_field(ov_path, comp, field)) return false;
    const schema::ReadScope read("scene");
    const schema::Type* st = schema::find_type(comp);
    if (st == nullptr) return false;
    bool changed = false;
    scene::visit_override_entity_refs(*st, field, ov_val, [&](std::string_view fpath, Value& cell) {
        if (rewrite_one_ref_cell(cell, spec, fpath, external_out)) changed = true;
    });
    return changed;
}

// Rewrites matching EntityRefs on all entities of `doc` (excluding `skip`) as scene commands appended to `batch`.
void append_doc_ref_rewrites(const scene::Document& doc, const std::set<scene::LocalId>& skip,
                             const RefRewriteSpec& spec, std::vector<scene::Command>& batch) {
    for (const scene::LocalId id : doc.all()) {
        if (skip.contains(id)) continue;
        const scene::Entity* e = doc.find(id);
        if (e == nullptr) continue;
        for (const auto& [type, val] : e->components) {
            Value updated = val;
            if (rewrite_component_refs(type, updated, spec)) batch.push_back(scene::cmd_put_component(id, type, std::move(updated)));
        }
        if (e->prefab != nullptr) {
            for (const scene::Override& ov : e->prefab->overrides) {
                Value updated = ov.value;
                if (rewrite_override_refs(ov.path, updated, spec)) batch.push_back(scene::cmd_put_override(id, ov.path, std::move(updated)));
            }
        }
    }
    for (const auto& [type, val] : doc.singletons()) {
        Value updated = val;
        if (!rewrite_component_refs(type, updated, spec)) continue;
        scene::Command c = scene::cmd_set_singleton(type, std::move(updated));
        c.as_is = true;
        batch.push_back(std::move(c));
    }
}

// Rewrites matching EntityRefs in place on every entity of `doc`.
void rewrite_document_refs_in_place(scene::Document& doc, const RefRewriteSpec& spec) {
    for (const scene::LocalId id : doc.all()) {
        scene::Entity* e = doc.find(id);
        if (e == nullptr) continue;
        for (auto& [type, val] : e->components) (void)rewrite_component_refs(type, val, spec);
        if (e->prefab != nullptr) {
            for (scene::Override& ov : e->prefab->overrides) (void)rewrite_override_refs(ov.path, ov.value, spec);
        }
    }
}

// The parameters of a command that runs again on the same objects, whatever is selected by then.
Value with_ids(Value params, const std::vector<scene::LocalId>& ids) {
    Array named;
    for (const scene::LocalId id : ids) named.emplace_back(id.str());
    params.set("ids", Value(std::move(named)));
    return params;
}

// While a command gives objects new stable ids, those are not gone (Session::set_renamed).
struct Renaming {
    Session& session;
    Renaming(Session& s, const std::map<std::uint64_t, std::string>& stables) : session(s) {
        std::set<std::uint64_t> ids;
        for (const auto& [was, _] : stables) ids.insert(was);
        session.set_renamed(std::move(ids));
        note_renamed(s, stables, s.active()->name, s.active()->name);
    }
    Renaming(const Renaming&) = delete;
    Renaming& operator=(const Renaming&) = delete;
    ~Renaming() { session.set_renamed(std::nullopt); }
};

// What a field in a chunk nobody could look into keeps, every id in the answer and the first three in the Console.
void warn_unreached_chunks(Session& s, const UnreachedNames& left, const std::map<std::uint64_t, std::string>& stables, std::vector<std::string>& warnings) {
    if (left.none()) return;
    const auto ids = [&](std::size_t most) {
        std::string out;
        std::size_t n = 0;
        for (const auto& [was, now] : stables) if (n++ < most) out += (out.empty() ? "" : ", ") + scene::stable_ref_text(was) + " is now " + now;
        return n > most ? out + " and " + std::to_string(n - most) + " more" : out;
    };
    const auto say = [&](const std::string& what, const std::string& cure) {
        warnings.push_back(what + ids(stables.size()) + cure);
        s.log(core::Severity::Warning, "prefab", what + ids(3) + cure);
    };
    const auto names = [](const std::vector<std::string>& all) {
        std::string out;
        for (const std::string& name : all) out += (out.empty() ? "" : ", ") + name;
        return out;
    };
    if (!left.world.empty()) say("The chunks of " + left.world + " that are not open were not looked at, and a field there keeps the old id of an object that has a new one: ", ". Undo this, open the world (world.open) and do it again, and those fields take the new id.");
    if (!left.closed.empty()) say(names(left.closed) + " did not open (" + left.why + "), and a field there keeps the old id of an object that has a new one: ", ". Undo this, mend the file and do it again, and those fields take the new id.");
    if (!left.partly.empty()) say(names(left.partly) + " could not be read whole when the world opened, and a field there may keep the old id of an object that has a new one: ", ". Undo this, mend the file, open the world again and do it again, and those fields take the new id.");
}

// Of `ids` those that `doc` has itself, in its instances too: its names of them mean its own objects.
std::set<std::uint64_t> own_ids(const scene::PrefabLoader& load, const scene::Document& doc, const std::map<std::uint64_t, std::string>& ids) {
    std::set<std::uint64_t> out;
    for (const std::uint64_t id : ids_below(load, doc, doc.roots())) if (ids.contains(id)) out.insert(id);
    return out;
}

// The project's documents no editor has open, for a search on any thread.
struct ClosedDocuments {
    struct One { std::string name, kind, path; };
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::vector<One> all;

    ClosedDocuments() = default;
    explicit ClosedDocuments(Session& s) {
        if (!s.has_project()) return;
        root = s.project()->resolved_root();
        for (const scene::DocumentEntry& e : s.project()->documents()) if (s.document(e.name) == nullptr) all.push_back({e.name, e.kind, e.path});
    }
    // One whose objects' files name one of these objects by its old id. A copied scene that has the object itself means its own, and so does every world but `world`.
    [[nodiscard]] std::vector<std::string> holding(const std::map<std::uint64_t, std::string>& renamed, std::string_view world) const {
        std::vector<std::string> out;
        std::vector<std::pair<std::uint64_t, std::string>> texts;
        for (const auto& [was, _] : renamed) texts.emplace_back(was, scene::stable_ref_text(was));
        scene::PrefabCache prefabs;
        const scene::PrefabLoader load = [&](std::string_view at) { return prefabs.get(root, at); };
        for (const One& d : all) {
            std::string folder, why;
            std::vector<platform::FileInfo> files;
            if (texts.empty() || (d.kind == "world" && d.name != world) || !root->inside(d.path, folder, why) || !platform::list_directory(folder + "/objects", files)) continue;
            std::set<std::uint64_t> hit;
            for (const platform::FileInfo& f : files) {
                std::string text;
                if (f.directory || !platform::read_text(folder + "/objects/" + f.name, text)) continue;
                for (const auto& [id, t] : texts) if (text.find(t) != std::string::npos) hit.insert(id);
            }
            scene::Document closed;
            std::vector<scene::Issue> ignored;
            if (!hit.empty() && closed.load(root, d.path, ignored)) for (const std::uint64_t id : own_ids(load, closed, renamed)) hit.erase(id);
            if (!hit.empty()) out.push_back(d.name);
        }
        return out;
    }
    // One with an instance of `owner` that overrides something of these objects of it.
    [[nodiscard]] std::vector<std::string> overriding(std::string_view owner, const std::set<scene::LocalId>& ids) const;
};

// What the closed documents say of an edit that was made; empty: nothing to look for.
struct ClosedLook {
    ClosedDocuments documents;
    std::map<std::uint64_t, std::string> renamed;  // stable ids that are gone, and the new ones
    std::string world;                             // of the edited document
    std::string owner;                             // a prefab whose objects `ids` are others now
    std::set<scene::LocalId> ids;
    UnreachedNames left;                           // of the edited world: what could not be looked into
};

// The rewrite of changed stable ids in the other open documents; the closed ones that hold one are for `look`. A copied scene that has the
// object under the old id keeps its names, and so does every other world: its names mean its own objects alone.
std::vector<DocumentsStep::Part> rewrite_open_documents(
    Session& s, std::string_view active_name, const std::map<std::uint64_t, std::string>& stable_map,
    std::vector<std::string>& warnings, ClosedLook& look) {
    std::vector<DocumentsStep::Part> other_steps;
    if (stable_map.empty() || !s.has_project()) return other_steps;
    RefRewriteSpec stable_only;
    stable_only.stable_map = stable_map;
    // the closed chunks of the world that name one of them take the new id with the open ones
    std::set<std::uint64_t> renamed;
    for (const auto& [old_st, _] : stable_map) renamed.insert(old_st);
    look.renamed = stable_map;
    look.world = s.world_of(std::string(active_name));
    look.left = s.open_documents_naming(std::string(active_name), renamed);
    warn_unreached_chunks(s, look.left, stable_map, warnings);
    const PrefabsNow prefabs(s);
    for (const auto& d : s.documents()) {
        const std::string world = s.world_of(d->name);
        if (d->name == active_name || (!world.empty() && world != look.world)) continue;
        std::vector<scene::Command> cmds;
        append_doc_ref_rewrites(*d->doc, {}, stable_only, cmds);
        if (cmds.empty()) continue;
        if (const std::set<std::uint64_t> own = world.empty() ? own_ids(prefabs.load, *d->doc, stable_map) : std::set<std::uint64_t>{}; !own.empty()) {
            RefRewriteSpec others = stable_only;
            for (const std::uint64_t id : own) others.stable_map.erase(id);
            cmds.clear();
            append_doc_ref_rewrites(*d->doc, {}, others, cmds);
            if (cmds.empty()) continue;
        }
        scene::Command batch = scene::cmd_batch(std::move(cmds));
        const scene::Result r = scene::apply(*d->doc, batch);
        if (r.ok) {
            s.mark_unsaved(*d);
            ++d->revision;
            if (d->doc->is_prefab()) {
                const scene::DocumentEntry* pe = s.project()->document(d->name);
                s.touch_prefabs(pe != nullptr ? std::string_view(pe->path) : std::string_view{});
            }
            other_steps.push_back(DocumentsStep::Part{d->name, std::move(batch), std::move(r.inverse)});
        }
    }
    return other_steps;
}

// Whether an instance of `owner` in `d` carries `<id>/...` overrides of these objects.
bool overrides_objects(const scene::Document& d, std::string_view owner, const std::set<scene::LocalId>& ids) {
    for (const scene::LocalId eid : d.all()) {
        const scene::Entity* ent = d.find(eid);
        if (ent == nullptr || ent->prefab == nullptr || ent->prefab->path != owner) continue;
        for (const scene::Override& ov : ent->prefab->overrides) {
            const std::size_t s1 = ov.path.find('/');
            if (s1 == std::string::npos || ov.path.find('/', s1 + 1) == std::string::npos) continue;
            if (ids.contains(scene::LocalId::parse(ov.path.substr(0, s1)))) return true;
        }
    }
    return false;
}

std::vector<std::string> ClosedDocuments::overriding(std::string_view owner, const std::set<scene::LocalId>& ids) const {
    std::vector<std::string> out;
    if (owner.empty() || ids.empty()) return out;
    for (const One& d : all) {
        scene::Document disk;
        std::vector<scene::Issue> ignored;
        if (disk.load(root, d.path, ignored) && overrides_objects(disk, owner, ids)) out.push_back(d.name);
    }
    return out;
}

// Warns of the open documents with overrides into objects of `owner` that are others now; the closed ones are for `look`.
void warn_open_overrides(Session& s, std::string_view owner, const std::set<scene::LocalId>& ids, std::vector<std::string>& warnings, ClosedLook& look) {
    if (owner.empty() || ids.empty() || !s.has_project()) return;
    for (const auto& d : s.documents()) {
        if (!overrides_objects(*d->doc, owner, ids)) continue;
        warnings.push_back("document " + d->name + " has child overrides into " + std::string(owner) + " whose local ids changed");
        s.log(core::Severity::Warning, "prefab", warnings.back());
    }
    look.owner = std::string(owner);
    look.ids = ids;
}

// The answer of a made edit with its warnings: the closed documents are searched beside the frames of a window, and only the answer waits for that.
CommandResult warned(Session& s, CommandResult r, std::vector<std::string> warnings, ClosedLook look) {
    struct Search { ClosedLook look; std::vector<std::string> overriding, holding, warnings; CommandResult answer; bool over = false; };
    const auto search = std::make_shared<Search>();
    put_unreached(r.value, look.left);
    search->look = std::move(look);
    search->warnings = std::move(warnings);
    search->answer = std::move(r);
    const auto work = [search] {
        const ClosedLook& l = search->look;
        search->overriding = l.documents.overriding(l.owner, l.ids);
        search->holding = l.documents.holding(l.renamed, l.world);
    };
    const auto end = [search](Session& to) {
        const auto say = [&](std::string line) { to.log(core::Severity::Warning, "prefab", line); search->warnings.push_back(std::move(line)); };
        for (const std::string& name : search->overriding) say("document " + name + " has child overrides into " + search->look.owner + " whose local ids changed");
        for (const std::string& name : search->holding) say("closed document " + name + " holds a stable reference whose target id changed");
        if (!search->warnings.empty()) {
            Array all;
            for (const std::string& w : search->warnings) all.emplace_back(w);
            search->answer.value.set("warnings", Value(std::move(all)));
        }
        search->over = true;
    };
    const bool searches = !search->look.renamed.empty() || !search->look.owner.empty();
    if (searches) search->look.documents = ClosedDocuments(s);
    static std::uint64_t number = 0;
    if (std::string error; searches && s.saves_beside() && s.start_background("prefab-names-" + std::to_string(++number), "Look for changed ids", work, end, error)) {
        CommandResult waits = CommandResult::success(Value(Object{{"running", Value(true)}}));
        waits.resolved = search->answer.resolved;
        waits.made = true;
        waits.later = [search](Session&, CommandResult& out) { out.made = true; if (search->over) out = search->answer; return search->over; };
        return waits;
    }
    if (searches) work();
    end(s);
    return search->answer;
}

bool change_field(const schema::Type* type, Value& on, std::string_view field, const Value& value, std::string& error) {
    schema::KeyedPath key;
    if (type != nullptr && schema::keyed_path(*type, field, key))
        return schema::set_keyed(on, key, value, scene::scene_ref_codec(), error);
    if (Value* slot = walk_field(on, field)) { *slot = value; return true; }
    error = "no field " + std::string(field);
    return false;
}

const Value* read_field(const schema::Type* type, const Value& on, std::string_view field) {
    schema::KeyedPath key;
    if (type != nullptr && schema::keyed_path(*type, field, key)) return schema::keyed_value(on, key);
    return walk_field_const(on, field);
}

// A list includes all its keyed edits, an entry includes just its own members.
bool includes_override(std::string_view selected, std::string_view path) {
    if (selected == path) return true;
    if (selected.ends_with(']')) {
        selected.remove_suffix(1);
        return path.starts_with(selected) && path.size() > selected.size() && path[selected.size()] == '.';
    }
    return path.starts_with(selected) && path.size() > selected.size() && path[selected.size()] == '[';
}

bool normalize_component_field(std::string_view type, std::string_view field, const Value& base_component, const Value& new_value,
                               Value& normalized_field, Value& normalized_component, std::string& error, std::vector<std::string>& lost,
                               std::vector<std::pair<std::string, Value>>* linked_out = nullptr, const Value* before = nullptr) {
    const schema::ReadScope read("scene");
    const schema::Type* st = schema::find_type(type);
    Value candidate = base_component;
    if (candidate.type() != core::json::Type::Object) {
        if (st == nullptr) { error = "unknown component type " + std::string(type); return false; }
        candidate = schema::to_json(*st, st->defaults, scene::scene_ref_codec());
    }
    if (st != nullptr) schema::migrate_in_place(*st, candidate);
    if (!change_field(st, candidate, field, new_value, error)) { error += " in " + std::string(type); return false; }
    std::vector<std::string> linked_fields;
    if (st != nullptr) {
        for (const schema::Field& b : st->fields) {
            if (b.first_is.empty()) continue;
            const std::string list(b.name);
            const Value* first = field == list + ".0" ? &new_value : field == list && new_value.type() == core::json::Type::Array && !new_value.as_array().empty() ? &new_value.as_array()[0] : nullptr;
            if (first == nullptr || first->is_null() || (first->type() == core::json::Type::String && first->as_string().empty())) continue;
            if (Value* to = walk_field(candidate, std::string(b.first_is))) {
                *to = *first;
                linked_fields.emplace_back(b.first_is);
            }
        }
        std::vector<std::uint8_t> storage(st->size);
        if (st->copy != nullptr) st->copy(storage.data(), st->defaults);
        else std::memcpy(storage.data(), st->defaults, st->size);
        std::vector<schema::Issue> si;
        (void)schema::from_json(*st, candidate, storage.data(), si, scene::scene_ref_codec());
        for (const schema::Issue& iss : si) {
            if (iss.error) {
                if (st->destroy != nullptr) st->destroy(storage.data());
                error = std::string(type) + "/" + std::string(field) + ": " + iss.message;
                return false;
            }
        }
        Value as_typed = schema::to_json(*st, storage.data(), scene::scene_ref_codec());
        if (st->destroy != nullptr) st->destroy(storage.data());
        (void)schema::carry_unknown(*st, candidate, as_typed);
        lost = schema::carry_unknown(*st, before != nullptr ? *before : base_component, as_typed);
        candidate = std::move(as_typed);
    }
    if (linked_out != nullptr) {
        for (const std::string& lf : linked_fields) {
            if (const Value* lv = walk_field_const(candidate, lf)) linked_out->emplace_back(lf, *lv);
        }
    }
    const Value* norm_slot = read_field(st, candidate, field);
    normalized_field = norm_slot != nullptr ? *norm_slot : new_value;
    normalized_component = std::move(candidate);
    return true;
}

// A warning for each unknown field that went with its element of a list.
void name_lost(const std::string& type, const std::vector<std::string>& lost, std::vector<std::string>& warnings) {
    for (const std::string& field : lost) warnings.push_back("the value of the unknown field " + type + "/" + field + " goes with its element of the list");
}

// Each prefab's root as read, kept until a prefab or the project changes: the Inspector asks for it at every build and menu.
// prefab.apply writes the prefab, so it reads the files themselves: a change from outside the editor may not have come here yet.
struct PrefabBaselines final : CommandState {
    std::uint64_t prefabs = 0, project = 0;
    std::map<std::string, std::pair<bool, std::map<std::string, Value>>, std::less<>> roots;
};

bool read_prefab_baseline_root(const Session& s, std::string_view prefab_path, std::map<std::string, Value>& out);

// Baseline root components of `prefab_path` (flattening nested variants so root inherits base components).
bool resolve_prefab_baseline_root(const Session& s, std::string_view prefab_path, std::map<std::string, Value>& out) {
    std::unique_ptr<CommandState>& state = const_cast<Session&>(s).command_state("prefab.baselines");
    if (state == nullptr) state = std::make_unique<PrefabBaselines>();
    auto& kept = static_cast<PrefabBaselines&>(*state);
    if (kept.prefabs != s.prefab_revision() || kept.project != s.project_revision()) {
        kept.roots.clear();
        kept.prefabs = s.prefab_revision(); kept.project = s.project_revision();
    }
    auto it = kept.roots.find(prefab_path);
    if (it == kept.roots.end()) {
        it = kept.roots.emplace(std::string(prefab_path), std::pair<bool, std::map<std::string, Value>>{}).first;
        it->second.first = read_prefab_baseline_root(s, prefab_path, it->second.second);
    }
    out = it->second.second;
    return it->second.first;
}

bool baseline_root(const scene::PrefabLoader& loader, const scene::PrefabCache& cache, std::string_view prefab_path, std::map<std::string, Value>& out) {
    out.clear();
    const scene::Document* doc = loader(prefab_path);
    if (doc == nullptr || doc->roots().empty()) return false;
    scene::Document expanded;
    std::vector<scene::Issue> ignored;
    (void)scene::expand_prefabs(*doc, loader, expanded, ignored, cache);
    if (expanded.roots().empty()) return false;
    const scene::Entity* root = expanded.find(expanded.roots()[0]);
    if (root == nullptr) return false;
    out = root->components;
    return true;
}

bool read_prefab_baseline_root(const Session& s, std::string_view prefab_path, std::map<std::string, Value>& out) {
    out.clear();
    if (!s.has_project()) return false;
    const PrefabsNow now(const_cast<Session&>(s));
    return baseline_root(now.load, now.cache, prefab_path, out);
}

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

// Counts a folder that cannot be read to its end: an instance may be in what is missing.
bool folder_references_prefab(const std::string& folder, const std::string& quoted_path) {
    std::vector<platform::FileInfo> files;
    if (!platform::list_if_there(platform::join(folder, "objects"), files)) return true;
    for (const platform::FileInfo& fi : files) {
        if (fi.directory || platform::extension(fi.name) != ".json") continue;
        std::string text;
        if (!platform::read_text(platform::join(platform::join(folder, "objects"), fi.name), text)) continue;
        if (text.find(quoted_path) != std::string::npos && text.find("\"prefab\"") != std::string::npos) return true;
    }
    return false;
}

// The open document with an instance of the prefab, but for the object `except`; empty: none.
std::string open_user_of_prefab(Session& s, std::string_view prefab_name, std::string_view prefab_path, std::uint64_t except) {
    for (const auto& d : s.documents()) {
        if (d->name == prefab_name) continue;
        for (const scene::LocalId eid : d->doc->all()) {
            const scene::Entity* ent = d->doc->find(eid);
            if (ent != nullptr && (ent->stable != except || except == 0) && ent->prefab != nullptr && ent->prefab->path == prefab_path) return d->name;
        }
    }
    return {};
}

// The saved documents that may name a prefab, for a search on any thread.
struct SavedDocuments {
    struct One { std::string name, folder; bool world = false; };
    std::string quoted_path;
    std::vector<One> all;  // the prefab's owner first
    SavedDocuments(Session& s, std::string_view prefab_path, std::string_view owner_doc_name) : quoted_path("\"" + std::string(prefab_path) + "\"") {
        if (!s.has_project()) return;
        std::string owner, err;
        if (!owner_doc_name.empty() && s.project()->scene_path(owner_doc_name, "", owner, err)) all.push_back({std::string(owner_doc_name), owner});
        for (const scene::DocumentEntry& entry : s.project()->documents()) {
            std::string full;
            if (entry.path == prefab_path || !s.project()->document_path(entry, "", full, err) || full == owner) continue;
            all.push_back({entry.name, full, entry.kind == "world"});
        }
    }
    // The first that has an instance of it; empty: none.
    [[nodiscard]] std::string user() const {
        for (const One& d : all) {
            if (!d.world) { if (folder_references_prefab(d.folder, quoted_path)) return d.name + " on disk"; continue; }
            std::vector<platform::FileInfo> chunks;
            const std::string folder = platform::join(d.folder, "chunks");
            if (!platform::list_if_there(folder, chunks)) return d.name + " on disk";
            for (const platform::FileInfo& c : chunks) {
                const std::string chunk = platform::join(folder, c.name);
                if (c.directory && chunk != all.front().folder && folder_references_prefab(chunk, quoted_path)) return d.name + "/" + c.name + " on disk";
            }
        }
        return {};
    }
};

void diff_json_values(const std::string& ptr, const Value& before, const Value& after,
                      const Value* disk, std::vector<ValueChange>& out) {
    if (json_equal(before, after)) return;
    if (disk == nullptr) {
        out.push_back(ValueChange{ptr, std::nullopt, after});
        return;
    }
    if (before.type() == core::json::Type::Object && after.type() == core::json::Type::Object &&
        disk->type() == core::json::Type::Object) {
        std::vector<std::string> keys;
        std::set<std::string> seen;
        for (const auto& [k, _] : before.as_object()) if (seen.insert(k).second) keys.push_back(k);
        for (const auto& [k, _] : after.as_object()) if (seen.insert(k).second) keys.push_back(k);
        for (const std::string& k : keys) {
            const Value* bv = before.find(k);
            const Value* av = after.find(k);
            const Value* dv = disk->find(k);
            if (bv != nullptr && av != nullptr && json_equal(*bv, *av)) continue;
            const std::string cptr = ptr + pointer_part(k);
            if (av == nullptr) {
                if (dv != nullptr) out.push_back(ValueChange{cptr, *dv, std::nullopt});
            } else if (bv == nullptr || dv == nullptr) {
                out.push_back(ValueChange{cptr, dv != nullptr ? std::optional<Value>(*dv) : std::nullopt, *av});
            } else {
                diff_json_values(cptr, *bv, *av, dv, out);
            }
        }
        return;
    }
    if (core::json::write_line(*disk) != core::json::write_line(after)) out.push_back(ValueChange{ptr, *disk, after});
}

const Value* find_child_by_id(const Value* arr, std::string_view id) {
    if (arr == nullptr || arr->type() != core::json::Type::Array) return nullptr;
    for (const Value& c : arr->as_array()) {
        const Value* iv = c.find("id");
        if (iv != nullptr && iv->type() == core::json::Type::String && iv->as_string() == id) return &c;
    }
    return nullptr;
}

void diff_entity_json(const std::string& ptr, const Value& before, const Value& after,
                      const Value* disk, std::vector<ValueChange>& out) {
    if (const Value *bp = before.find("prefab"), *ap = after.find("prefab"), *dp = disk != nullptr ? disk->find("prefab") : nullptr;
        bp != nullptr && ap != nullptr && dp != nullptr) {
        const Value *bo = bp->find("overrides"), *ao = ap->find("overrides"), *do_ = dp->find("overrides");
        if (bo != nullptr && ao != nullptr) diff_json_values(ptr + "/prefab/overrides", *bo, *ao, do_, out);
    }
    if (const Value *bc = before.find("components"), *ac = after.find("components"), *dc = disk != nullptr ? disk->find("components") : nullptr;
        bc != nullptr && ac != nullptr) {
        diff_json_values(ptr + "/components", *bc, *ac, dc, out);
    }
    const Value *bch = before.find("children"), *ach = after.find("children"), *dch = disk != nullptr ? disk->find("children") : nullptr;
    if (bch != nullptr && ach != nullptr && bch->type() == core::json::Type::Array && ach->type() == core::json::Type::Array) {
        for (const Value& ac_ent : ach->as_array()) {
            const Value* iv = ac_ent.find("id");
            if (iv == nullptr || iv->type() != core::json::Type::String) continue;
            const std::string& cid = iv->as_string();
            const Value* bc_ent = find_child_by_id(bch, cid);
            const Value* dc_ent = find_child_by_id(dch, cid);
            if (bc_ent != nullptr && dc_ent != nullptr) diff_entity_json(ptr + "/children" + entry_part("id", cid), *bc_ent, ac_ent, dc_ent, out);
        }
    }
}

void sync_entity_json_into_doc(scene::Document& doc, const Value& ej) {
    const Value* idv = ej.find("id");
    if (idv == nullptr || idv->type() != core::json::Type::String) return;
    scene::Entity* ent = doc.find(scene::LocalId::parse(idv->as_string()));
    if (ent == nullptr) return;
    if (const Value* comps = ej.find("components"); comps != nullptr && comps->type() == core::json::Type::Object) {
        std::map<std::string, Value> updated;
        for (const auto& [k, v] : comps->as_object()) updated.emplace(k, v);
        ent->components = std::move(updated);
    }
    if (ent->prefab != nullptr) {
        if (const Value* pf = ej.find("prefab"); pf != nullptr && pf->type() == core::json::Type::Object) {
            if (const Value* ovs = pf->find("overrides"); ovs != nullptr && ovs->type() == core::json::Type::Object) {
                ent->prefab->overrides.clear();
                for (const auto& [k, v] : ovs->as_object()) ent->prefab->overrides.push_back(scene::Override{k, v});
                std::sort(ent->prefab->overrides.begin(), ent->prefab->overrides.end(),
                          [](const scene::Override& a, const scene::Override& b) { return a.path < b.path; });
            }
        }
    }
    if (const Value* ch = ej.find("children"); ch != nullptr && ch->type() == core::json::Type::Array) {
        for (const Value& c : ch->as_array()) sync_entity_json_into_doc(doc, c);
    }
}

class CreatePrefabParticipant final : public FileParticipant {
public:
    CreatePrefabParticipant(Session& s, std::string name, std::string path, scene::Document doc)
        : s_(s), name_(std::move(name)), path_(std::move(path)), doc_(std::move(doc)) {}

    std::optional<FileProblem> refuse(bool forward) const override {
        if (!s_.has_project()) return FileProblem{path_, "no project open", false};
        if (forward && s_.project()->document(name_) != nullptr) return FileProblem{path_, "prefab already registered", false};
        if (!forward) {
            if (const OpenDocument* od = s_.document(name_); od != nullptr && od->dirty) {
                return FileProblem{path_, "prefab has unsaved edits", true};
            }
        }
        return std::nullopt;
    }

    bool turn(bool forward, OnChange, std::string& error) override {
        if (!s_.has_project()) { error = "no project open"; return false; }
        if (forward) {
            if (s_.project()->document(name_) == nullptr && !s_.project()->add_document(name_, "prefab", false, false, &error, path_)) return false;
            s_.hold_prefab(path_, std::make_unique<scene::Document>(doc_.copy()));
            return true;
        }
        if (s_.document(name_) != nullptr) s_.close_scene(name_);
        (void)s_.project()->remove_document(name_);
        s_.hold_prefab(path_, nullptr);
        return true;
    }

private:
    Session& s_;
    std::string name_;
    std::string path_;
    scene::Document doc_;  // as its files have it
};

class ApplyPrefabParticipant final : public FileParticipant {
public:
    ApplyPrefabParticipant(Session& s, std::string name, std::string path,
                           std::vector<std::pair<scene::LocalId, std::vector<ValueChange>>> changes)
        : s_(s), name_(std::move(name)), path_(std::move(path)), changes_(std::move(changes)) {}

    std::optional<FileProblem> refuse(bool forward) const override {
        if (!s_.has_project()) return FileProblem{path_, "no project open", false};
        if (forward) {
            if (const OpenDocument* od = s_.document(name_); od != nullptr && od->dirty) {
                return FileProblem{path_, "prefab " + name_ + " has unsaved edits: save or discard them first", true};
            }
        }
        return std::nullopt;
    }

    bool turn(bool forward, OnChange, std::string&) override {
        const auto follow = [&](scene::Document& doc) {
            for (const auto& [root_id, vc] : changes_) {
                if (doc.find(root_id) == nullptr) continue;
                Value ej = doc.entity_json(root_id);
                std::vector<std::string> left;
                apply_values(ej, vc, forward, &left);
                sync_entity_json_into_doc(doc, ej);
            }
        };
        if (OpenDocument* open_pf = s_.document(name_)) {
            follow(*open_pf->doc);
            ++open_pf->revision;
        } else if (s_.in_window()) (void)s_.held_prefabs().change(path_, follow);
        s_.touch_prefabs(path_);
        return true;
    }

private:
    Session& s_;
    std::string name_;
    std::string path_;
    std::vector<std::pair<scene::LocalId, std::vector<ValueChange>>> changes_;
};

// Turns a finished file step, beside the frames when `beside`; `then` hears how it ended. False: it cannot begin, `refused` says why and `then` does not run.
bool turn_files(Session& s, const std::shared_ptr<FileTransaction>& files, bool forward, OnChange on, bool beside, FileResult& refused, std::function<void(Session&, const FileResult&)> then) {
    if (!beside) { then(s, forward ? files->redo(on) : files->undo(on)); return true; }
    std::unique_ptr<FileRun> run = FileRun::begin(files, forward, on, refused);
    if (run == nullptr) return false;
    std::string error;
    if (s.start_file_run(std::move(run), true, forward ? "Redo" : "Undo", [files, then = std::move(then)](Session& to, FileRun& ended) { FileResult r; (void)ended.end(r); then(to, r); }, error)) return true;
    refused.problems.push_back({"the files of this step", error, false});
    return false;
}

// Leading file undo effect for prefab.create: refuses before mutating scene documents, keeping edited or referenced prefabs.
class CreatePrefabFileLead final : public scene::UndoEffect, public std::enable_shared_from_this<CreatePrefabFileLead> {
public:
    CreatePrefabFileLead(Session& s, std::string prefab_name, std::string prefab_path, std::string owner_doc_name,
                         std::uint64_t created_stable, std::shared_ptr<FileTransaction> tx)
        : s_(s), name_(std::move(prefab_name)), path_(std::move(prefab_path)),
          owner_doc_(std::move(owner_doc_name)), created_stable_(created_stable), tx_(std::move(tx)) {}

    bool leads() const noexcept override { return true; }
    std::size_t bytes() const noexcept override { return name_.size() + path_.size() + owner_doc_.size(); }  // the files' contents stay on disk

    // In a window the search for who still uses the prefab and the files go ahead beside the frames.
    bool begin(bool redo, std::function<void()> then) override {
        if (ahead_ || s_.files_choice == FilesChoice::Skip || !s_.has_project() || !s_.beside_frame() || s_.answers_now()) return false;
        const OnChange on = on_change(s_.files_choice);
        if (redo) {
            if (kept_) return false;
            go(true, on, std::move(then));
            return true;
        }
        if (!open_reason().empty()) return false;
        const auto search = std::make_shared<SavedDocuments>(s_, path_, owner_doc_);
        const auto user = std::make_shared<std::string>();
        std::string error;
        return s_.look_beside_frame("Undo", [search, user](core::Work&) { *user = search->user(); },
                                    [weak = weak_from_this(), user, on, then = std::move(then)](Session& s, bool cancelled) {
            const std::shared_ptr<CreatePrefabFileLead> self = weak.lock();
            if (cancelled || self == nullptr) { s.file_turn->reason = "cancelled, nothing was changed"; return; }
            if (s.next_lead(false) != self) { s.file_turn->reason = "the scene was edited meanwhile, nothing was changed"; return; }
            const std::string reason = user->empty() ? self->open_reason() : "is still referenced by " + *user;
            if (!reason.empty()) { self->keep(reason); self->went_ahead(then); }
            else self->go(false, on, then);
        }, error);
    }

    bool undo(std::string& error) override {
        if (!s_.has_project()) { error = "no project open"; return false; }
        if (ahead_) { if (!tx_->applied()) s_.touch("files"); return true; }
        if (s_.files_choice == FilesChoice::Skip) {
            kept_ = true;
            s_.log(core::Severity::Info, "files", "the files of this step stay as they are");
            return true;
        }
        std::string reason = open_reason();
        if (reason.empty()) if (const std::string user = SavedDocuments(s_, path_, owner_doc_).user(); !user.empty()) reason = "is still referenced by " + user;
        if (!reason.empty()) { keep(reason); return true; }
        const FileResult fr = tx_->undo(on_change(s_.files_choice));
        if (!fr.ok && fr.changed_since()) { keep(fr.text()); return true; }
        if (!fr.ok) { error = fr.text(); return false; }
        kept_ = false;
        s_.touch("files");
        return true;
    }

    bool redo(std::string& error) override {
        if (!s_.has_project()) { error = "no project open"; return false; }
        if (ahead_) { if (tx_->applied()) s_.touch("files"); return true; }
        if (s_.files_choice == FilesChoice::Skip) {
            s_.log(core::Severity::Info, "files", "the files of this step stay as they are");
            return true;
        }
        if (!kept_) {
            const FileResult fr = tx_->redo(on_change(s_.files_choice));
            if (!fr.ok) { error = fr.text(); return false; }
            s_.touch("files");
        }
        return true;
    }

private:
    static OnChange on_change(std::optional<FilesChoice> c) noexcept {
        return c == FilesChoice::Leave ? OnChange::Leave : c == FilesChoice::Replace ? OnChange::Replace : OnChange::Refuse;
    }
    std::string open_reason() const {
        if (const OpenDocument* open_pf = s_.document(name_); open_pf != nullptr && open_pf->dirty) return "has unsaved edits";
        const std::string user = open_user_of_prefab(s_, name_, path_, created_stable_);
        return user.empty() ? std::string() : "is still referenced by " + user;
    }
    void keep(const std::string& reason) {
        kept_ = true;
        s_.log(core::Severity::Warning, "prefab", "kept prefab " + name_ + " (" + path_ + "): " + reason);
    }
    void went_ahead(const std::function<void()>& then) { ahead_ = true; then(); ahead_ = false; }
    void go(bool forward, OnChange on, std::function<void()> then) {
        FileResult refused;
        const auto ended = [self = shared_from_this(), forward, on, then = std::move(then)](Session& s, const FileResult& r) {
            if (!r.ok && (forward || !r.changed_since())) { s.file_turn->reason = r.text(); return; }
            if (r.ok) {
                self->kept_ = false;
                s.file_turn->ahead = self->tx_;
                s.file_turn->on_change = on;
            } else self->keep(r.text());
            self->went_ahead(then);
        };
        if (!turn_files(s_, tx_, forward, on, true, refused, ended)) ended(s_, refused);
    }
    Session& s_;
    std::string name_;
    std::string path_;
    std::string owner_doc_;
    std::uint64_t created_stable_;  // its instance, which a streamed world may have put into another chunk
    std::shared_ptr<FileTransaction> tx_;
    bool kept_ = false;
    bool ahead_ = false;  // what the files do was done beside the frames
};

// Post-document undo effect for prefab.create: updates cross-document references, selection, and prefab revision.
class CreatePrefabPostEffect final : public scene::UndoEffect {
public:
    CreatePrefabPostEffect(Session& s, std::string prefab_path, std::vector<scene::LocalId> before_sel,
                           scene::LocalId before_primary, scene::LocalId created_id, std::uint64_t created_stable,
                           std::vector<DocumentsStep::Part> ref_steps)
        : s_(s), path_(std::move(prefab_path)), before_sel_(std::move(before_sel)),
          before_primary_(before_primary), created_id_(created_id), created_stable_(created_stable), refs_(s, std::move(ref_steps)) {}
    std::size_t bytes() const noexcept override { return path_.size() + before_sel_.capacity() * sizeof(scene::LocalId) + refs_.bytes(); }

    bool undo(std::string& error) override {
        if (!refs_.undo(error)) return false;
        s_.select(before_sel_, before_primary_);
        s_.touch_prefabs(path_);
        return true;
    }

    bool redo(std::string& error) override {
        if (!refs_.redo(error)) return false;
        // in a streamed world it goes on into its chunk after this, and another object may have its id here
        if (const scene::Entity* e = s_.active() != nullptr ? s_.active()->doc->find(created_id_) : nullptr; e != nullptr && e->stable == created_stable_) s_.select({created_id_}, created_id_);
        s_.touch_prefabs(path_);
        return true;
    }

private:
    Session& s_;
    std::string path_;
    std::vector<scene::LocalId> before_sel_;
    scene::LocalId before_primary_;
    scene::LocalId created_id_;
    std::uint64_t created_stable_;
    DocumentsStep refs_;
};


bool would_cycle(const scene::PrefabLoader& loader, std::string_view owner_prefab_path, std::string_view candidate_prefab_path, std::string& chain) {
    std::string owner, cand, err;
    if (!platform::fold_relative(owner_prefab_path, owner, err)) owner = std::string(owner_prefab_path);
    if (!platform::fold_relative(candidate_prefab_path, cand, err)) cand = std::string(candidate_prefab_path);
    if (owner.empty() || cand.empty()) return false;
    if (owner == cand) { chain = owner + " -> " + cand; return true; }

    std::set<std::string> visited;
    std::vector<std::string> path_stack{owner, cand};
    std::function<bool(const std::string&)> dfs = [&](const std::string& cur) -> bool {
        if (!visited.insert(cur).second) return false;
        const scene::Document* doc = loader(cur);
        if (doc == nullptr) return false;
        for (const scene::LocalId id : doc->all()) {
            const scene::Entity* e = doc->find(id);
            if (e == nullptr || e->prefab == nullptr) continue;
            std::string next, ferr;
            if (!platform::fold_relative(e->prefab->path, next, ferr)) next = e->prefab->path;
            if (next == owner) {
                chain.clear();
                for (const std::string& p : path_stack) chain += p + " -> ";
                chain += owner;
                return true;
            }
            path_stack.push_back(next);
            if (dfs(next)) return true;
            path_stack.pop_back();
        }
        return false;
    };
    return dfs(cand);
}

// Replaces objects of a scene with a prefab made from them: what the files say first, then the prefab from the scene, its files and the scene's edit.
struct CreateJob {
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::string in;            // the scene
    std::string folder, name;  // name: empty for a free one after `base`
    std::string base;
    std::vector<std::pair<std::string, std::string>> registered;  // the documents' names and paths
    std::map<std::string, scene::Document, std::less<>> open;     // the prefabs an editor has open stand for their files
    std::vector<std::string> nested;                              // the prefabs among the objects
    std::string owner;                                            // the prefab whose document the scene is
    std::vector<scene::LocalId> requested, before_sel;
    scene::LocalId before_primary;
    std::string wanted_id, wanted_stable;
    std::optional<std::vector<std::uint64_t>> presets;  // the stable ids of the prefab's objects, kept for a second try
    bool beside = false, client = false;
    std::string error;

    std::string path;
    std::vector<scene::LocalId> roots, created;
    std::set<scene::LocalId> taken;
    scene::Document prefab_doc;
    std::vector<std::pair<std::string, std::string>> files;
    scene::Command batch;
    scene::LocalId inst_id;
    std::uint64_t inst_stable = 0;
    std::map<std::uint64_t, std::string> renamed;
    std::uint64_t revision = 0;
    int tries = 0;
    std::optional<CommandResult> answer;

    void look();
    [[nodiscard]] bool build(Session& s, scene::Document& doc);
};

// Any thread: the folder, a free name and the cycles.
void CreateJob::look() {
    const schema::ReadScope reading("editor");
    std::string full, why;
    if (!root->inside(folder, full, error)) return;
    if (folder != "prefabs" && !platform::is_directory(full)) { error = "folder does not exist: " + folder; return; }
    if (name.empty()) {
        const auto free = [&](const std::string& candidate) {
            const std::string fold = text::fold_for_search(candidate), at = text::fold_for_search(folder + "/" + candidate);
            for (const auto& [known, where] : registered) if (text::fold_for_search(known) == fold || text::fold_for_search(where) == at) return false;
            return !platform::is_directory(full) || !name_taken(platform::join(full, candidate));
        };
        name = base;
        for (int n = 2; !free(name) && n < 10000; ++n) name = base + " " + std::to_string(n);
    }
    std::string folded;
    if (!platform::fold_relative(name, folded, error)) return;
    if (folded != name) { error = "prefab name is not in its folded form (" + folded + ")"; return; }
    if (!platform::fold_relative(folder + "/" + name, path, error)) return;
    const std::string name_lower = ascii_lower(name), path_lower = ascii_lower(path);
    for (const auto& [known, where] : registered) {
        const std::string at = ascii_lower(where);
        if (ascii_lower(known) == name_lower || at == path_lower) { error = "prefab already exists: " + known; return; }
        if (path_lower.starts_with(at + "/") || at.starts_with(path_lower + "/")) { error = "prefab folder " + path + " overlaps registered document " + where; return; }
    }
    scene::PrefabCache cache;
    const scene::PrefabLoader load = [&](std::string_view at) -> const scene::Document* {
        const auto it = open.find(at);
        return it != open.end() ? &it->second : cache.get(root, at);
    };
    for (const std::string& of : nested) {
        std::string chain;
        if (would_cycle(load, path, of, chain) || (!owner.empty() && would_cycle(load, owner, of, chain))) { error = "prefab cycle: " + chain; return; }
    }
}

// The prefab, its files and the scene's edit from the scene as it is now.
bool CreateJob::build(Session& s, scene::Document& doc) {
    roots = topmost_entities(doc, requested);
    if (roots.empty()) { error = "its objects are gone, nothing was created"; return false; }
    std::size_t stable_cursor = 0;
    prefab_doc = scene::Document();
    prefab_doc.set_name(name);
    prefab_doc.set_prefab(true);
    batch = scene::cmd_batch({});
    created.clear();
    std::map<scene::LocalId, scene::LocalId> map;
    scene::LocalId prefab_root_id;

    if (roots.size() == 1) {
        const scene::Entity* e = doc.find(roots[0]);
        copy_subtree_into_prefab(doc, e->id, prefab_doc, {}, map, created, presets ? &*presets : nullptr, stable_cursor);
        prefab_root_id = map[e->id];
        scene::Entity* proot = prefab_doc.find(prefab_root_id);
        if (proot != nullptr) {
            if (const auto tit = proot->components.find("Transform"); tit != proot->components.end()) {
                Value norm = tit->second;
                norm.set("position", make_vec3(0.0, 0.0, 0.0));
                norm.set("rotation", Value(Array{Value(0.0), Value(0.0), Value(0.0), Value(1.0)}));
                tit->second = std::move(norm);
            }
            if (const auto ait = proot->components.find("AffineTransform"); ait != proot->components.end()) {
                double m[12];
                if (read_affine12(&ait->second, m)) {
                    m[9] = 0.0; m[10] = 0.0; m[11] = 0.0;
                    ait->second = make_affine12_val(m);
                }
            }
            proot->components.erase("WorldPosition");
        }
        const scene::LocalId parent = e->parent;
        const std::uint32_t idx = sibling_index(doc, e->id);
        const std::string ename = e->name;
        inst_id = e->id;
        inst_stable = e->stable;

        batch.batch.push_back(scene::cmd_destroy(e->id));
        scene::Command inst = scene::cmd_instantiate_prefab(ename, path, parent, idx);
        inst.target = inst_id;
        inst.stable = inst_stable;
        batch.batch.push_back(std::move(inst));
        for (const auto& [type, val] : e->components) {
            if (is_placement_component(type)) batch.batch.push_back(scene::cmd_set_component(inst_id, type, val));
        }
    } else {
        scene::LocalId target_parent = doc.find(roots[0])->parent;
        bool shared_parent = true;
        std::uint32_t min_idx = sibling_index(doc, roots[0]);
        for (const scene::LocalId id : roots) {
            const scene::Entity* e = doc.find(id);
            if (e->parent != target_parent) shared_parent = false;
            else min_idx = std::min(min_idx, sibling_index(doc, id));
        }
        if (!shared_parent) { target_parent = {}; min_idx = 0xFFFFFFFFu; }

        double cx = 0.0, cy = 0.0, cz = 0.0;
        std::size_t posed = 0;
        std::map<scene::LocalId, Value> local_transforms;
        std::map<scene::LocalId, Value> local_affines;
        for (const scene::LocalId id : roots) {
            const scene::Entity* e = doc.find(id);
            if (e->parent == target_parent) {
                double m[12];
                if (const auto ait = e->components.find("AffineTransform"); ait != e->components.end() && read_affine12(&ait->second, m)) {
                    local_affines[id] = ait->second;
                    cx += m[9]; cy += m[10]; cz += m[11];
                    ++posed;
                } else if (const auto tit = e->components.find("Transform"); tit != e->components.end()) {
                    local_transforms[id] = tit->second;
                    double p[3] = {0, 0, 0};
                    if (read_vec3(tit->second.find("position"), p)) { cx += p[0]; cy += p[1]; cz += p[2]; ++posed; }
                }
            } else {
                const scene::Mat4 w = prefab_world_matrix(s, doc, id);
                double a12[12];
                mat4_to_affine12(w, a12);
                if (e->components.contains("AffineTransform")) {
                    local_affines[id] = make_affine12_val(a12);
                    cx += a12[9]; cy += a12[10]; cz += a12[11];
                } else {
                    const scene::Transform trs = scene::nearest_trs(a12);
                    local_transforms[id] = transform_to_json(trs);
                    cx += static_cast<double>(trs.position.x);
                    cy += static_cast<double>(trs.position.y);
                    cz += static_cast<double>(trs.position.z);
                }
                ++posed;
            }
        }
        if (posed > 0) { cx /= static_cast<double>(posed); cy /= static_cast<double>(posed); cz /= static_cast<double>(posed); }

        const std::string called = prefab_base_name(name);
        const std::uint64_t root_preset = (presets && stable_cursor < presets->size()) ? (*presets)[stable_cursor++] : 0;
        scene::Entity& proot = prefab_doc.create(called, {}, {}, root_preset);
        prefab_root_id = proot.id;
        created.push_back(proot.id);
        proot.components["Transform"] = make_identity_transform(0.0, 0.0, 0.0);

        for (const scene::LocalId id : roots) {
            copy_subtree_into_prefab(doc, id, prefab_doc, proot.id, map, created, presets ? &*presets : nullptr, stable_cursor);
            scene::Entity* pe = prefab_doc.find(map[id]);
            pe->components.erase("WorldPosition");
            if (const auto la = local_affines.find(id); la != local_affines.end()) {
                double m[12];
                if (read_affine12(&la->second, m)) {
                    m[9] -= cx; m[10] -= cy; m[11] -= cz;
                    pe->components["AffineTransform"] = make_affine12_val(m);
                }
            }
            if (const auto lt = local_transforms.find(id); lt != local_transforms.end()) {
                Value t = lt->second;
                double p[3] = {0, 0, 0};
                if (read_vec3(t.find("position"), p)) t.set("position", make_vec3(p[0] - cx, p[1] - cy, p[2] - cz));
                pe->components["Transform"] = std::move(t);
            }
        }

        for (auto it = roots.rbegin(); it != roots.rend(); ++it) batch.batch.push_back(scene::cmd_destroy(*it));
        inst_id = wanted_id.empty() ? doc.next_id() : scene::LocalId::parse(wanted_id);
        if (inst_stable == 0 && (wanted_stable.empty() || !scene::parse_stable_ref(wanted_stable, inst_stable))) inst_stable = scene::random_stable_id();
        scene::Command inst = scene::cmd_instantiate_prefab(called, path, target_parent, min_idx);
        inst.target = inst_id;
        inst.stable = inst_stable;
        batch.batch.push_back(std::move(inst));
        batch.batch.push_back(scene::cmd_set_component(inst_id, "Transform", make_identity_transform(cx, cy, cz)));
    }

    // 1. Remap references inside the created prefab; refs pointing out of the selection become instance overrides.
    RefRewriteSpec in_prefab_spec;
    in_prefab_spec.clear_unmapped_local = true;
    for (const auto& [old_id, pf_id] : map) {
        in_prefab_spec.local_map[old_id] = pf_id.str();
        if (const scene::Entity* oe = doc.find(old_id)) in_prefab_spec.stable_map[oe->stable] = pf_id.str();
    }
    std::vector<std::pair<std::string, Value>> ext_overrides;
    for (const scene::LocalId pf_id : created) {
        scene::Entity* pe = prefab_doc.find(pf_id);
        if (pe == nullptr) continue;
        for (auto& [type, val] : pe->components) {
            std::vector<ExternalRefHit> hits;
            (void)rewrite_component_refs(type, val, in_prefab_spec, &hits);
            for (const ExternalRefHit& h : hits) {
                const std::string ov_path = pf_id == prefab_root_id ? (type + "/" + h.field_path) : (pf_id.str() + "/" + type + "/" + h.field_path);
                ext_overrides.emplace_back(ov_path, Value(h.original_ref));
            }
        }
        if (pe->prefab != nullptr) {
            for (scene::Override& ov : pe->prefab->overrides) {
                std::vector<ExternalRefHit> hits;
                (void)rewrite_override_refs(ov.path, ov.value, in_prefab_spec, &hits);
                for (const ExternalRefHit& h : hits) {
                    const std::string ov_path = pf_id == prefab_root_id ? ov.path : (pf_id.str() + "/" + ov.path);
                    ext_overrides.emplace_back(ov_path, Value(h.original_ref));
                }
            }
        }
    }
    for (const auto& [ov_path, ov_val] : ext_overrides) batch.batch.push_back(scene::cmd_put_override(inst_id, ov_path, ov_val));

    // 2. Rewrite references in the rest of the scene and other documents pointing into destroyed selection entities.
    taken.clear();
    renamed.clear();
    RefRewriteSpec ext_ref_spec;
    for (const auto& [old_id, pf_id] : map) {
        taken.insert(old_id);
        if (roots.size() == 1 && old_id == inst_id) continue;
        const scene::Entity* pe = prefab_doc.find(pf_id);
        const scene::Entity* oe = doc.find(old_id);
        if (pe == nullptr || oe == nullptr) continue;
        const std::string new_st = scene::stable_ref_text(scene::instance_stable_id(inst_stable, pe->stable));
        ext_ref_spec.local_map[old_id] = new_st;
        ext_ref_spec.stable_map[oe->stable] = new_st;
        renamed[oe->stable] = new_st;
    }
    if (!ext_ref_spec.local_map.empty()) append_doc_ref_rewrites(doc, taken, ext_ref_spec, batch.batch);

    presets.emplace();
    for (const scene::LocalId of : created) presets->push_back(prefab_doc.find(of)->stable);
    files.clear();
    files.emplace_back(path + "/" + prefab_doc.file_name(), core::json::write(prefab_doc.scene_json()) + "\n");
    for (const scene::LocalId of : prefab_doc.roots()) files.emplace_back(path + "/objects/" + of.str() + ".json", core::json::write(prefab_doc.entity_json(of)) + "\n");
    return true;
}

CommandResult created_answer(Session& s, const CreateJob& job, scene::LocalId at, std::uint64_t stable, std::vector<std::string> warnings, ClosedLook look) {
    Array ids, stables;
    for (const scene::LocalId id : job.roots) ids.emplace_back(id.str());
    for (const scene::LocalId id : job.created) stables.emplace_back(scene::stable_ref_text(job.prefab_doc.find(id)->stable));
    Object resolved;
    resolved.emplace_back("name", Value(job.name));
    resolved.emplace_back("ids", Value(std::move(ids)));
    resolved.emplace_back("id", Value(job.inst_id.str()));
    resolved.emplace_back("stable", Value(scene::stable_ref_text(stable)));
    resolved.emplace_back("prefab_stables", Value(std::move(stables)));
    Object out;
    out.emplace_back("created", Value(at.str()));
    out.emplace_back("id", Value(at.str()));
    out.emplace_back("stable", Value(scene::stable_ref_text(stable)));
    out.emplace_back("name", Value(job.name));
    out.emplace_back("path", Value(job.path));
    out.emplace_back("entities", Value(static_cast<std::int64_t>(job.prefab_doc.entity_count())));
    CommandResult res = CommandResult::success(Value(std::move(out)));
    res.resolved = Value(std::move(resolved));
    return warned(s, std::move(res), std::move(warnings), std::move(look));
}

// The scene's edit once the files are there, one step with them.
CommandResult place_created(Session& s, const CreateJob& job, const std::shared_ptr<FileTransaction>& files) {
    const bool shown = s.active() != nullptr && s.active()->name == job.in;
    std::vector<std::string> warnings;
    ClosedLook look;
    scene::Result r;
    LandedEntity at;
    s.in_scene(job.in, [&] {
        warn_open_overrides(s, job.owner, job.taken, warnings, look);
        const Renaming renaming(s, job.renamed);
        std::vector<DocumentsStep::Part> other_steps = rewrite_open_documents(s, job.in, job.renamed, warnings, look);
        const std::size_t mark = s.undo_mark();
        const auto lead = std::make_shared<CreatePrefabFileLead>(s, job.name, job.path, job.in, job.inst_stable, files);
        const auto post = std::make_shared<CreatePrefabPostEffect>(s, job.path, job.before_sel, job.before_primary, job.inst_id, job.inst_stable, std::move(other_steps));
        const scene::Result r_lead = s.apply(scene::cmd_batch({}), false, lead);
        r = r_lead.ok ? s.apply(job.batch, false, post) : r_lead;
        if (!r.ok) {
            std::string ignored;
            const Session::AtOnce at_once(s);
            if (r_lead.ok) (void)s.undo(); else (void)lead->undo(ignored);
            (void)post->undo(ignored);
            return;
        }
        s.join_undo(mark);
        at = s.landed(job.inst_id);
        if (shown) (void)s.select_created(job.inst_id);
        s.touch_prefabs(job.path);
    });
    if (!r.ok) return CommandResult::fail(r.reason);
    const OpenDocument* const d = s.document(at.document);
    const scene::Entity* const placed = d != nullptr ? d->doc->find(at.id) : nullptr;
    return created_answer(s, job, at.id, placed != nullptr ? placed->stable : job.inst_stable, std::move(warnings), std::move(look));
}

void write_created(Session& s, const std::shared_ptr<CreateJob>& job);

// An edit of the objects while the files were written makes them once more; one beside them only the scene's part.
void land_created(Session& s, const std::shared_ptr<CreateJob>& job, const std::shared_ptr<FileTransaction>& files, const FileResult& written) {
    if (files == nullptr) { job->answer = CommandResult::fail("cannot save prefab " + job->name + ": " + written.text()); return; }
    OpenDocument* const d = s.document(job->in);
    bool again = false;
    if (d == nullptr) job->error = "the scene " + job->in + " was closed, nothing was created";
    else if (s.playing()) job->error = "Play was started meanwhile, nothing was created: stop it and create the prefab again";
    else if (d->revision != job->revision) {
        const std::vector<std::pair<std::string, std::string>> before = job->files;
        job->revision = d->revision;
        again = job->build(s, *d->doc) && job->files != before;
        if (again && ++job->tries == 3) job->error = "its objects changed each time their files were written, nothing was created: create the prefab again";
    }
    if (job->error.empty() && !again) { job->answer = place_created(s, *job, files); return; }
    FileResult refused;
    const auto back = [job](Session& to, const FileResult& r) {
        if (!r.ok) job->error += (job->error.empty() ? "" : "; ") + ("the prefab's files could not be taken back: " + r.text());
        if (job->error.empty()) write_created(to, job); else job->answer = CommandResult::fail(job->error);
    };
    if (!turn_files(s, files, false, OnChange::Refuse, job->beside, refused, back)) back(s, refused);
}

void write_created(Session& s, const std::shared_ptr<CreateJob>& job) {
    OpenDocument* const d = s.document(job->in);
    if (d == nullptr) { job->answer = CommandResult::fail("the scene " + job->in + " was closed, nothing was created"); return; }
    if (!job->build(s, *d->doc)) { job->answer = CommandResult::fail(job->error); return; }
    job->revision = d->revision;
    FilePlan plan("Create prefab " + job->name);
    plan.make_new_folder(job->path);
    plan.make_folder(job->path + "/objects");
    for (const auto& [at, text] : job->files) plan.write(at, text);
    Object entry;
    entry.emplace_back("name", Value(job->name));
    entry.emplace_back("kind", Value("prefab"));
    entry.emplace_back("path", Value(job->path));
    entry.emplace_back("boot", Value(false));
    entry.emplace_back("persistent", Value(false));
    plan.change("project.json", {ValueChange{"/documents" + entry_part("name", job->name), std::nullopt, Value(std::move(entry))}});
    plan.with(std::make_shared<CreatePrefabParticipant>(s, job->name, job->path, job->prefab_doc.copy()));
    if (!job->folder.starts_with("prefabs")) plan.with(scanned_state(s, plan));
    FileResult refused;
    std::string error;
    std::unique_ptr<FileRun> run = FileRun::begin(s.file_host(), std::move(plan), refused);
    if (run == nullptr) { job->answer = CommandResult::fail("cannot save prefab " + job->name + ": " + refused.text()); return; }
    const auto end = [job](Session& to, FileRun& ended) {
        FileResult r;
        const std::shared_ptr<FileTransaction> files = ended.end(r);
        land_created(to, job, files, r);
    };
    if (!job->beside) { run->files(); end(s, *run); }
    else if (!s.start_file_run(std::move(run), false, "Create prefab " + job->name, end, error, job->client)) job->answer = CommandResult::fail(error);
}

CommandResult prefab_create(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("prefab.create refuses while in play mode: stop play mode first");
    if (!s.files_running().empty()) return s.saves_beside() ? in_turn(s, "prefab.create", a) : CommandResult::fail(s.files_refusal(": create the prefab when it is done"));
    OpenDocument* active = s.active();
    if (active == nullptr || !s.has_project()) return CommandResult::fail("no active scene");
    if (const std::string ro = platform::read_only_root(s.project_folder()); !ro.empty()) {
        return CommandResult::fail("project is read-only: " + ro);
    }
    const auto job = std::make_shared<CreateJob>();
    if (const Value* arr = a.get("ids"); arr != nullptr && arr->type() == core::json::Type::Array) {
        for (const Value& v : arr->as_array()) job->requested.push_back(scene::LocalId::parse(v.as_string()));
    } else {
        job->requested = s.selection();
    }
    const scene::Document& doc = *active->doc;
    const std::vector<scene::LocalId> roots = topmost_entities(doc, job->requested);
    if (roots.empty()) return CommandResult::fail("nothing is selected");
    if (std::optional<CommandResult> waits = read_names_first(s, "prefab.create", with_ids(a.params, job->requested), roots)) return std::move(*waits);

    std::string folder = a.str("folder");
    for (char& c : folder) if (c == '\\') c = '/';
    while (!folder.empty() && folder.back() == '/') folder.pop_back();
    if (folder.empty() || folder == "#prefabs") folder = "prefabs";
    else if (folder != "prefabs" && !folder.starts_with("prefabs/") && folder != "assets" && !folder.starts_with("assets/")) {
        folder = "assets/" + folder;
    }
    std::string fold_err;
    if (!platform::fold_relative(folder, job->folder, fold_err)) return CommandResult::fail(fold_err);
    const bool in_prefabs = job->folder == "prefabs" || job->folder.starts_with("prefabs/");
    const bool under_assets = job->folder == "assets" || job->folder.starts_with("assets/");
    if (!in_prefabs && !under_assets) {
        return CommandResult::fail("folder must stay inside prefabs/ or assets/: " + job->folder);
    }
    if (under_assets && s.assets() != nullptr) {
        const std::string sub = job->folder.size() > 7 ? job->folder.substr(7) : std::string();
        if (s.assets()->package_asset(sub.empty() ? "x" : sub + "/x")) {
            return CommandResult::fail(job->folder + " belongs to a package and is read-only");
        }
    }

    job->name = a.str("name");
    if (job->folder == "prefabs" && job->name.starts_with("prefabs/")) job->name = job->name.substr(8);
    if (job->name.empty()) {
        std::string& base = job->base;
        base = "Prefab";
        if (const scene::Entity* primary = doc.find(roots.front()); primary != nullptr && !primary->name.empty()) {
            base = primary->name;
            for (char& c : base) {
                const auto u = static_cast<unsigned char>(c);
                if (u < 0x20 || u == 0x7F || std::string_view("/\\:*?\"<>|").find(c) != std::string_view::npos) c = '_';
            }
            while (!base.empty() && (base.front() == '.' || base.front() == ' ')) base.erase(base.begin());
            while (!base.empty() && (base.back() == '.' || base.back() == ' ')) base.pop_back();
            std::string folded_base, base_err;
            if (base.empty() || !asset_create_name_error(base).empty() ||
                !platform::fold_relative(base, folded_base, base_err) || folded_base != base) {
                base = "Prefab";
            }
        }
    } else {
        std::size_t pos = 0;
        while (pos <= job->name.size()) {
            const std::size_t next = job->name.find('/', pos);
            const std::string_view seg = next == std::string::npos ? std::string_view(job->name).substr(pos) : std::string_view(job->name).substr(pos, next - pos);
            if (const std::string why = asset_create_name_error(seg); !why.empty()) return CommandResult::fail(why);
            if (next == std::string::npos) break;
            pos = next + 1;
        }
    }

    job->root = s.project()->resolved_root();
    job->in = active->name;
    job->before_sel = s.selection();
    job->before_primary = s.primary();
    job->wanted_id = a.str("id");
    job->wanted_stable = a.str("stable");
    // a replay passes the stable ids of the prefab's objects
    if (const Value* arr = a.get("prefab_stables"); arr != nullptr && arr->type() == core::json::Type::Array) {
        job->presets.emplace();
        for (const Value& v : arr->as_array()) {
            std::uint64_t st = 0;
            job->presets->push_back(v.type() == core::json::Type::String && scene::parse_stable_ref(v.as_string(), st) ? st : 0);
        }
    }
    for (const scene::DocumentEntry& e : s.project()->documents()) job->registered.emplace_back(e.name, e.path);
    for (const auto& d : s.documents())
        if (const scene::DocumentEntry* const of = d->doc->is_prefab() ? s.project()->document(d->name) : nullptr; of != nullptr) {
            job->open.emplace(of->path, d->doc->copy());
            if (d.get() == active) job->owner = of->path;
        }
    std::vector<scene::LocalId> left = roots;
    while (!left.empty()) {
        const scene::Entity* const e = doc.find(left.back());
        left.pop_back();
        if (e == nullptr) continue;
        if (e->prefab != nullptr && std::ranges::find(job->nested, e->prefab->path) == job->nested.end()) job->nested.push_back(e->prefab->path);
        left.insert(left.end(), e->children.begin(), e->children.end());
    }
    job->beside = s.saves_beside();
    job->client = s.unattended();
    return looked_first(s, "prefab.create", a, "Create prefab", [job] { job->look(); }, [job](Session& to) {
        if (!job->error.empty()) return CommandResult::fail(job->error);
        write_created(to, job);
        if (job->answer) return std::move(*job->answer);
        CommandResult r = CommandResult::success(Value(Object{{"running", Value(true)}}));
        r.later = [job](Session& in, CommandResult& out) {
            if (!job->answer) return false;
            if (job->answer->later) { out.resolved = job->answer->resolved; return job->answer->later(in, out); }
            out = *job->answer;
            return true;
        };
        return r;
    });
}

CommandResult prefab_open(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("prefab.open refuses while in play mode: stop play mode first");
    if (!s.has_project()) return CommandResult::fail("no project open");
    std::string spec = a.str("path");
    if (spec.empty()) {
        OpenDocument* active = s.active();
        if (active == nullptr) return CommandResult::fail("path is required when no scene is open");
        const scene::LocalId id = resolve_id_arg(a, "id", s);
        const scene::Entity* e = active->doc->find(id);
        if (e == nullptr || e->prefab == nullptr) return CommandResult::fail("select a prefab instance or pass path");
        spec = e->prefab->path;
    }
    const scene::DocumentEntry* entry = find_prefab_entry(*s.project(), spec);
    if (entry == nullptr) return CommandResult::fail("no prefab named " + spec);

    if (std::optional<CommandResult> waits = s.after_read("prefab.open", obj({{"path", Value(entry->path)}}), entry->name); waits.has_value()) return std::move(*waits);
    const std::string return_to = s.active() != nullptr ? s.active()->name : std::string();
    const bool should_push = s.active() != nullptr && s.active()->name != entry->name;
    const SelectionMark mark = should_push ? s.selection_mark() : SelectionMark{};

    std::string error;
    OpenDocument* opened = s.open_scene(entry->name, error);
    if (opened == nullptr) return CommandResult::fail(error);
    if (should_push) s.push_prefab_return(mark);
    if (!opened->doc->roots().empty()) s.select({opened->doc->roots().front()}, opened->doc->roots().front());

    Object out;
    out.emplace_back("name", Value(entry->name));
    out.emplace_back("path", Value(entry->path));
    if (!return_to.empty()) out.emplace_back("return_to", Value(return_to));
    CommandResult res = CommandResult::success(Value(std::move(out)));
    res.resolved = obj({{"path", Value(entry->path)}});
    return res;
}

CommandResult prefab_back(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("prefab.back refuses while in play mode: stop play mode first");
    OpenDocument* active = s.active();
    if (active == nullptr) return CommandResult::fail("no active scene");
    if (!active->doc->is_prefab() && s.prefab_return_top() == nullptr) return CommandResult::fail("not editing a prefab");

    const std::string from = active->name;
    const bool saves = a.flag("save") && active->doc->is_prefab();
    const bool closes = a.flag("close");
    const auto back = [from, closes](Session& to) {
        if (to.playing()) return CommandResult::fail("prefab.back refuses while in play mode: stop play mode first");
        // whoever went elsewhere while it was saved stays there
        if (to.active() == nullptr || to.active()->name != from) return CommandResult::fail(from + " is no longer the document being edited");
        SelectionMark ret;
        bool found = false;
        while (to.pop_prefab_return(ret)) {
            if (to.document(ret.document) != nullptr && ret.document != from) { found = true; break; }
        }
        if (!found) {
            for (const auto& d : to.documents()) {
                if (d->name != from && !d->doc->is_prefab()) { ret = SelectionMark{d->name, {}, {}}; found = true; break; }
            }
        }
        if (!found) return CommandResult::fail("no open scene to return to");

        to.set_active(ret.document);
        to.select(ret.ids, ret.primary);
        if (closes && from != ret.document) {
            if (const OpenDocument* closing = to.document(from); closing != nullptr && !closing->dirty) to.close_scene(from);
        }
        Object out;
        out.emplace_back("scene", Value(ret.document));
        out.emplace_back("from", Value(from));
        return CommandResult::success(Value(std::move(out)));
    };
    return saves ? saved_first(s, "prefab.back", a, {.scenes = {from}}, false, back) : back(s);
}

// Apply on a copy of the scene and the files as they are, on any thread.
struct ApplyJob {
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::string name, path;  // of the prefab
    std::map<std::string, scene::Document, std::less<>> open;  // the prefabs an editor has open stand for their files
    scene::Document edited;
    scene::LocalId id;  // of the instance
    std::string filter_path, filter_comp, filter_field;
    bool include_transform = false;

    // What the instance gives to the prefab: one override, or a component of its own.
    struct Taken {
        std::string path;
        bool component = false, goes = true;                // goes: the instance loses it
        std::vector<std::pair<std::string, Value>> kept;  // what stays with the instance as an override
    };
    std::string error;
    std::size_t applied = 0;
    std::vector<std::string> warnings;
    std::vector<Taken> taken;
    std::vector<std::pair<scene::LocalId, std::vector<ValueChange>>> root_changes;

    void run();
    // The instance's part, as far as it still has what was taken: an edit made since stays.
    [[nodiscard]] std::optional<scene::Command> command(const scene::Document& now) const;

private:
    void fail(std::string why) { error = std::move(why); }
    // Whether a reference names an object only the expanded scene has.
    [[nodiscard]] bool names_expanded(const scene::Entity& e) const {
        RefRewriteSpec own;
        own.clear_unmapped_local = true;
        std::vector<ExternalRefHit> hits;
        for (const auto& [type, val] : e.components) { Value v = val; (void)rewrite_component_refs(type, v, own, &hits); }
        for (const scene::Override& ov : e.prefab->overrides) { Value v = ov.value; (void)rewrite_override_refs(ov.path, v, own, &hits); }
        return std::any_of(hits.begin(), hits.end(), [&](const ExternalRefHit& h) { return edited.find(scene::LocalId::parse(h.original_ref)) == nullptr; });
    }
};

void ApplyJob::run() {
    const schema::ReadScope reading("editor");
    scene::PrefabCache files;
    const scene::PrefabLoader load = [&](std::string_view at) -> const scene::Document* {
        const auto it = open.find(at);
        return it != open.end() ? &it->second : files.get(root, at);
    };
    const scene::Entity* const e = edited.find(id);
    const scene::Document* const before = files.get(root, path);
    if (before == nullptr) return fail("cannot load prefab " + name + ": " + files.issue(path));
    const scene::Document& before_doc = *before;
    if (before_doc.roots().empty()) return fail("prefab " + name + " has no root entity");

    // Check cycle before writing back into the prefab.
    {
        std::string chain;
        for (const scene::LocalId pid : before_doc.all()) {
            const scene::Entity* pe = before_doc.find(pid);
            if (pe != nullptr && pe->prefab != nullptr && would_cycle(load, path, pe->prefab->path, chain)) {
                return fail("prefab cycle: " + chain);
            }
        }
    }

    scene::Document after_doc = clone_document(before_doc);
    scene::Entity* proot = after_doc.find(after_doc.roots().front());
    std::map<std::string, Value> baseline;
    (void)baseline_root(load, files, path, baseline);

    // Map instance root and expanded children back to prefab local ids; external scene refs stay on the instance.
    RefRewriteSpec apply_ref_spec;
    apply_ref_spec.clear_unmapped_local = true;
    apply_ref_spec.clear_unmapped_stable = true;
    apply_ref_spec.local_map[e->id] = proot->id.str();
    apply_ref_spec.stable_map[e->stable] = proot->id.str();
    for (const scene::LocalId pf_id : after_doc.all()) {
        if (pf_id == proot->id) continue;
        const scene::Entity* pe = after_doc.find(pf_id);
        if (pe != nullptr) apply_ref_spec.stable_map[scene::instance_stable_id(e->stable, pe->stable)] = pf_id.str();
    }
    if (names_expanded(*e)) {
        files.read_named(root, edited);
        scene::Document exp;
        std::vector<scene::Issue> ignored;
        if (scene::expand_prefabs(edited, load, exp, ignored, files)) {
            for (const scene::LocalId eid : exp.all()) {
                const scene::Entity* ee = exp.find(eid);
                if (ee == nullptr) continue;
                if (const auto it = apply_ref_spec.stable_map.find(ee->stable); it != apply_ref_spec.stable_map.end()) {
                    apply_ref_spec.local_map[eid] = it->second;
                }
            }
        }
    }

    const bool filtered = !filter_path.empty() || !filter_comp.empty();
    const std::string target_ov_path = !filter_path.empty() ? filter_path : (!filter_field.empty() ? (filter_comp + "/" + filter_field) : std::string());

    // 1. Apply own root components first (matching expand_into precedence: own components before overrides).
    for (const auto& [type, val] : e->components) {
        if (is_placement_component(type) && !include_transform) continue;
        std::string single_field;
        if (filtered) {
            if (!filter_path.empty()) {
                const std::size_t s1 = filter_path.find('/');
                if (s1 == std::string::npos || filter_path.find('/', s1 + 1) != std::string::npos) continue;
                if (filter_path.substr(0, s1) != type) continue;
                single_field = filter_path.substr(s1 + 1);
            } else {
                if (type != filter_comp) continue;
                single_field = filter_field;
            }
        }
        const auto bit = baseline.find(type);
        if (!single_field.empty()) {
            const Value* src_f = read_field(schema::find_type(type), val, single_field);
            if (src_f == nullptr) continue;
            const Value* base_f = bit != baseline.end() ? read_field(schema::find_type(type), bit->second, single_field) : nullptr;
            if (base_f != nullptr && json_equal(*base_f, *src_f)) continue;
            Value cleaned_f = *src_f;
            std::vector<ExternalRefHit> ext_hits;
            (void)rewrite_override_refs(type + "/" + single_field, cleaned_f, apply_ref_spec, &ext_hits);
            if (!ext_hits.empty() && cleaned_f.type() == core::json::Type::String && cleaned_f.as_string().empty()) {
                const std::string msg = "external entity reference in " + type + "/" + single_field + " kept on instance";
                warnings.push_back(msg);
                continue;
            }
            if (proot->prefab != nullptr && !proot->components.contains(type)) {
                const auto path_to_field = type + "/" + single_field;
                const auto change = single_field.contains('[') ? scene::cmd_set_override(proot->id, path_to_field, cleaned_f) : scene::cmd_put_override(proot->id, path_to_field, cleaned_f);
                if (const auto result = scene::apply(after_doc, change); !result.ok) return fail(result.reason);
            } else {
                const auto pit = proot->components.find(type);
                Value pbase = pit != proot->components.end() ? pit->second : Value();
                Value norm_f, norm_c;
                std::string nerr;
                std::vector<std::string> lost;
                if (!normalize_component_field(type, single_field, pbase, cleaned_f, norm_f, norm_c, nerr, lost)) continue;
                name_lost(type, lost, warnings);
                proot->components[type] = std::move(norm_c);
            }
            if (!is_placement_component(type) && bit != baseline.end()) {
                Value next_base = bit->second;
                std::string ignored;
                (void)change_field(schema::find_type(type), next_base, single_field, cleaned_f, ignored);
                if (json_equal(val, next_base)) taken.push_back({type, true, true, {}});
            }
            ++applied;
            continue;
        }
        if (bit != baseline.end() && json_equal(bit->second, val)) continue;
        Value cleaned = val;
        std::vector<ExternalRefHit> ext_hits;
        (void)rewrite_component_refs(type, cleaned, apply_ref_spec, &ext_hits);
        if (const auto was = proot->components.find(type); was != proot->components.end())
            if (const schema::Type* st = schema::find_type(type)) name_lost(type, schema::carry_unknown(*st, was->second, cleaned), warnings);
        proot->components[type] = std::move(cleaned);
        if (proot->prefab != nullptr) {
            const std::string prefix = type + "/";
            auto& ovs = proot->prefab->overrides;
            ovs.erase(std::remove_if(ovs.begin(), ovs.end(), [&](const scene::Override& o) { return o.path.starts_with(prefix); }), ovs.end());
        }
        taken.push_back({type, true, !is_placement_component(type), {}});
        for (const ExternalRefHit& h : ext_hits) {
            const std::string ov_path = type + "/" + h.field_path;
            taken.back().kept.emplace_back(ov_path, Value(h.original_ref));
            const std::string msg = "external entity reference in " + ov_path + " kept as instance override";
            warnings.push_back(msg);
        }
        ++applied;
    }

    // 2. Apply explicit PrefabInstance::overrides on top of own components.
    for (const scene::Override& ov : e->prefab->overrides) {
        const std::size_t s1 = ov.path.find('/');
        if (s1 == std::string::npos) continue;
        const std::size_t s2 = ov.path.find('/', s1 + 1);
        scene::Entity* target = proot;
        std::string comp, field;
        if (s2 != std::string::npos) {
            target = after_doc.find(scene::LocalId::parse(ov.path.substr(0, s1)));
            comp = ov.path.substr(s1 + 1, s2 - s1 - 1);
            field = ov.path.substr(s2 + 1);
        } else {
            comp = ov.path.substr(0, s1);
            field = ov.path.substr(s1 + 1);
            if (is_placement_component(comp) && !include_transform) continue;
        }
        if (filtered) {
            if (!target_ov_path.empty()) {
                if (!includes_override(target_ov_path, ov.path)) continue;
            } else {
                if (s2 != std::string::npos || comp != filter_comp) continue;
            }
        }
        if (target == nullptr) {
            const std::string msg = "stale override skipped: " + ov.path;
            warnings.push_back(msg);
            continue;
        }
        Value cleaned_ov = ov.value;
        std::vector<ExternalRefHit> ext_hits;
        (void)rewrite_override_refs(ov.path, cleaned_ov, apply_ref_spec, &ext_hits);
        if (!ext_hits.empty() && cleaned_ov.type() == core::json::Type::String && cleaned_ov.as_string().empty()) {
            const std::string msg = "external entity reference in " + ov.path + " kept on instance";
            warnings.push_back(msg);
            continue;
        }
        if (target->prefab != nullptr && !target->components.contains(comp)) {
            const auto path_to_field = comp + "/" + field;
            const auto change = field.contains('[') ? scene::cmd_set_override(target->id, path_to_field, cleaned_ov) : scene::cmd_put_override(target->id, path_to_field, cleaned_ov);
            if (const auto result = scene::apply(after_doc, change); !result.ok) return fail(result.reason);
            taken.push_back({ov.path, false, true, {}});
            ++applied;
            continue;
        }
        const auto cit = target->components.find(comp);
        const schema::Type* made = cit == target->components.end() ? schema::find_type(comp) : nullptr;
        const Value base = cit != target->components.end() ? cit->second : made != nullptr ? scene::override_base(*made) : Value();
        Value norm_field, norm_comp;
        std::string err;
        std::vector<std::string> lost;
        if (!normalize_component_field(comp, field, base, cleaned_ov, norm_field, norm_comp, err, lost)) {
            const std::string msg = "stale override skipped (" + ov.path + "): " + err;
            warnings.push_back(msg);
            continue;
        }
        name_lost(comp, lost, warnings);
        target->components[comp] = std::move(norm_comp);
        taken.push_back({ov.path, false, true, {}});
        for (const ExternalRefHit& h : ext_hits) {
            const std::string keep_path = target == proot ? (comp + "/" + h.field_path) : (target->id.str() + "/" + comp + "/" + h.field_path);
            taken.back().kept.emplace_back(keep_path, Value(h.original_ref));
            const std::string msg = "external entity reference in " + keep_path + " kept as instance override";
            warnings.push_back(msg);
        }
        ++applied;
    }
    if (applied == 0) return fail("prefab.apply: no overrides to apply");

    PrefabFileChange change{name, path, {}};
    std::string why;
    if (!prefab_file_change(*root, before_doc, after_doc, change, why)) return fail(why);
    root_changes = std::move(change.roots);
}

std::optional<scene::Command> ApplyJob::command(const scene::Document& now) const {
    scene::Command batch = scene::cmd_batch({});
    const scene::Entity *const was = edited.find(id), *const is = now.find(id);
    if (is == nullptr || is->prefab == nullptr || is->stable != was->stable || is->prefab->path != was->prefab->path) return std::nullopt;
    const auto value = [](const scene::Entity& of, const Taken& t) -> const Value* {
        if (t.component) { const auto it = of.components.find(t.path); return it != of.components.end() ? &it->second : nullptr; }
        const auto& ov = of.prefab->overrides;
        const auto it = std::find_if(ov.begin(), ov.end(), [&](const scene::Override& o) { return o.path == t.path; });
        return it != ov.end() ? &it->value : nullptr;
    };
    const auto same = [&](const Taken& t) { const Value *const a = value(*was, t), *const b = value(*is, t); return a != nullptr && b != nullptr && json_equal(*a, *b); };
    for (const Taken& t : taken) if (t.goes && !t.component && same(t)) batch.batch.push_back(scene::cmd_clear_override(id, t.path));
    for (const Taken& t : taken) if (t.goes && t.component && same(t)) batch.batch.push_back(scene::cmd_remove_component(id, t.path));
    for (const Taken& t : taken) if (same(t)) for (const auto& [at, kept] : t.kept) batch.batch.push_back(scene::cmd_put_override(id, at, kept));
    if (batch.batch.empty()) return std::nullopt;
    return batch;
}

CommandResult applied_answer(const ApplyJob& job, const scene::Result& r, const std::string& why) {
    if (!r.ok) return CommandResult::fail(why);
    Object out;
    out.emplace_back("id", Value(job.id.str()));
    out.emplace_back("prefab", Value(job.name));
    out.emplace_back("path", Value(job.path));
    out.emplace_back("applied", Value(static_cast<std::int64_t>(job.applied)));
    if (!job.warnings.empty()) {
        Array warr;
        for (const std::string& w : job.warnings) warr.emplace_back(w);
        out.emplace_back("warnings", Value(std::move(warr)));
    }
    CommandResult res = CommandResult::success(Value(std::move(out)));
    Object resolved;
    resolved.emplace_back("id", Value(job.id.str()));
    if (job.include_transform) resolved.emplace_back("include_transform", Value(true));
    if (!job.filter_comp.empty()) resolved.emplace_back("component", Value(job.filter_comp));
    if (!job.filter_field.empty()) resolved.emplace_back("field", Value(job.filter_field));
    if (!job.filter_path.empty()) resolved.emplace_back("path", Value(job.filter_path));
    res.resolved = Value(std::move(resolved));
    return res;
}

// The files and the instance's part of a worked out Apply, one undo step.
CommandResult write_applied(Session& s, const std::shared_ptr<ApplyJob>& job, const std::string& in, bool beside) {
    for (const std::string& w : job->warnings) s.log(core::Severity::Warning, "prefab", w);
    if (!job->error.empty()) return CommandResult::fail(job->error);
    const OpenDocument* const d = s.document(in);
    if (d == nullptr) return CommandResult::fail("the scene " + in + " was closed, nothing was applied");
    if (job->root_changes.empty()) {
        const scene::Result r = s.apply_in(in, job->command(*d->doc).value_or(scene::cmd_batch({})));
        return applied_answer(*job, r, r.reason);
    }
    FilePlan plan("Apply overrides to " + job->name);
    plan_prefab_change(s, plan, {job->name, job->path, job->root_changes});
    plan.beside = beside;
    const auto ended = std::make_shared<std::optional<CommandResult>>();
    const auto done = [job, ended](Session&, const scene::Result& r, const FileResult& fr) {
        *ended = applied_answer(*job, r, "cannot write prefab " + job->name + ": " + (fr.problems.empty() ? r.reason : fr.text()));
    };
    if (beside) {
        const Session::Beside waits(s);
        s.run_files(std::move(plan), in, [job](const scene::Document& now) { return job->command(now); }, done);
    } else {
        const scene::Command command = job->command(*d->doc).value_or(scene::cmd_batch({}));
        FileResult fr;
        const scene::Result r = s.apply_files(plan, fr, &command);
        done(s, r, fr);
    }
    if (ended->has_value()) return std::move(**ended);
    CommandResult r = CommandResult::success(Value(Object{{"running", Value(true)}}));
    r.later = [ended](Session&, CommandResult& out) { if (ended->has_value()) out = **ended; return ended->has_value(); };
    return r;
}

CommandResult prefab_apply(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("prefab.apply refuses while in play mode: stop play mode first");
    OpenDocument* active = s.active();
    if (active == nullptr || !s.has_project()) return CommandResult::fail("no active scene");
    const scene::LocalId id = resolve_id_arg(a, "id", s);
    const scene::Entity* e = active->doc->find(id);
    if (e == nullptr || e->prefab == nullptr) return CommandResult::fail("select a prefab instance");
    const scene::DocumentEntry* entry = find_prefab_entry(*s.project(), e->prefab->path);
    if (entry == nullptr) return CommandResult::fail("prefab not found: " + e->prefab->path);

    if (const OpenDocument* open_pf = s.document(entry->name); open_pf != nullptr && open_pf->dirty) {
        return CommandResult::fail("prefab " + entry->name + " has unsaved edits: save or discard them first");
    }
    const auto job = std::make_shared<ApplyJob>();
    job->filter_path = a.str("path");
    job->filter_comp = a.str("component");
    job->filter_field = a.str("field");
    if (!job->filter_field.empty() && job->filter_comp.empty()) return CommandResult::fail("field requires component");
    job->include_transform = a.flag("include_transform");
    job->root = s.project()->resolved_root();
    job->name = entry->name;
    job->path = entry->path;
    job->id = id;
    job->edited = active->doc->copy();
    for (const auto& d : s.documents())
        if (const scene::DocumentEntry* const of = d->doc->is_prefab() ? s.project()->document(d->name) : nullptr; of != nullptr) job->open.emplace(of->path, d->doc->copy());
    const bool beside = s.saves_beside();
    return looked_first(s, "prefab.apply", a, "Apply overrides to " + entry->name, [job] { job->run(); },
                        [job, beside, in = active->name](Session& to) { return write_applied(to, job, in, beside); });
}

CommandResult prefab_revert(Session& s, const CommandArgs& a) {
    OpenDocument* active = s.active();
    if (active == nullptr || !s.has_project()) return CommandResult::fail("no active scene");

    std::vector<scene::LocalId> targets;
    if (const Value* arr = a.get("ids"); arr != nullptr && arr->type() == core::json::Type::Array) {
        for (const Value& v : arr->as_array()) {
            const scene::LocalId tid = scene::LocalId::parse(v.as_string());
            if (const scene::Entity* te = active->doc->find(tid); te != nullptr && te->prefab != nullptr) targets.push_back(tid);
        }
    } else {
        const scene::LocalId id = resolve_id_arg(a, "id", s);
        if (const scene::Entity* te = active->doc->find(id); te != nullptr && te->prefab != nullptr) targets.push_back(id);
    }
    if (targets.empty()) return CommandResult::fail("select a prefab instance");

    const std::string path = a.str("path");
    const std::string comp = a.str("component");
    const std::string field = a.str("field");
    if (!field.empty() && comp.empty()) return CommandResult::fail("field requires component");

    scene::Command batch = scene::cmd_batch({});
    for (const scene::LocalId id : targets) {
        const scene::Entity* e = active->doc->find(id);
        if (e == nullptr || e->prefab == nullptr) continue;
        std::map<std::string, Value> baseline;
        (void)read_prefab_baseline_root(s, e->prefab->path, baseline);

        auto revert_root_field = [&](const std::string& c, const std::string& f) {
            const auto eit = e->components.find(c);
            const auto bit = baseline.find(c);
            if (eit == e->components.end() || bit == baseline.end()) return;
            const Value* bval = read_field(schema::find_type(c), bit->second, f);
            if (bval == nullptr) return;
            Value updated = eit->second;
            std::string ignored;
            if (!change_field(schema::find_type(c), updated, f, *bval, ignored) || json_equal(eit->second, updated)) return;
            if (!is_placement_component(c) && json_equal(updated, bit->second)) batch.batch.push_back(scene::cmd_remove_component(id, c));
            else batch.batch.push_back(scene::cmd_put_component(id, c, std::move(updated)));
        };

        if (!path.empty()) {
            for (const scene::Override& ov : e->prefab->overrides) if (includes_override(path, ov.path)) batch.batch.push_back(scene::cmd_clear_override(id, ov.path));
            const std::size_t s1 = path.find('/');
            if (s1 != std::string::npos && path.find('/', s1 + 1) == std::string::npos) revert_root_field(path.substr(0, s1), path.substr(s1 + 1));
        } else if (!comp.empty() && !field.empty()) {
            const std::string full = comp + "/" + field;
            for (const scene::Override& ov : e->prefab->overrides) if (includes_override(full, ov.path)) batch.batch.push_back(scene::cmd_clear_override(id, ov.path));
            revert_root_field(comp, field);
        } else if (!comp.empty()) {
            for (const scene::Override& ov : e->prefab->overrides) {
                const std::size_t s1 = ov.path.find('/');
                if (s1 == std::string::npos) continue;
                const std::size_t s2 = ov.path.find('/', s1 + 1);
                const std::string ov_comp = s2 == std::string::npos ? ov.path.substr(0, s1) : ov.path.substr(s1 + 1, s2 - s1 - 1);
                if (ov_comp == comp) batch.batch.push_back(scene::cmd_clear_override(id, ov.path));
            }
            if (e->components.contains(comp)) {
                if (is_placement_component(comp) && baseline.contains(comp)) batch.batch.push_back(scene::cmd_set_component(id, comp, baseline.at(comp)));
                else batch.batch.push_back(scene::cmd_remove_component(id, comp));
            }
        } else {
            for (const scene::Override& ov : e->prefab->overrides) {
                const std::size_t s1 = ov.path.find('/');
                if (s1 != std::string::npos && ov.path.find('/', s1 + 1) == std::string::npos && is_placement_component(ov.path.substr(0, s1))) continue;
                batch.batch.push_back(scene::cmd_clear_override(id, ov.path));
            }
            for (const auto& [type, _] : e->components) if (!is_placement_component(type)) batch.batch.push_back(scene::cmd_remove_component(id, type));
        }
    }

    if (batch.batch.empty()) return CommandResult::fail("prefab.revert: nothing to revert");
    const scene::Result r = s.apply(batch);
    if (!r.ok) return CommandResult::fail(r.reason);

    Object out;
    out.emplace_back("id", Value(targets.front().str()));
    out.emplace_back("reverted", Value(static_cast<std::int64_t>(batch.batch.size())));
    CommandResult res = CommandResult::success(Value(std::move(out)));
    Object resolved;
    if (targets.size() > 1) {
        Array rids;
        for (const scene::LocalId tid : targets) rids.emplace_back(tid.str());
        resolved.emplace_back("ids", Value(std::move(rids)));
    } else {
        resolved.emplace_back("id", Value(targets.front().str()));
    }
    if (!comp.empty()) resolved.emplace_back("component", Value(comp));
    if (!field.empty()) resolved.emplace_back("field", Value(field));
    if (!path.empty()) resolved.emplace_back("path", Value(path));
    res.resolved = Value(std::move(resolved));
    return res;
}

CommandResult prefab_unpack(Session& s, const CommandArgs& a) {
    OpenDocument* active = s.active();
    if (active == nullptr || !s.has_project()) return CommandResult::fail("no active scene");
    const scene::LocalId id = resolve_id_arg(a, "id", s);
    const scene::Entity* e = active->doc->find(id);
    if (e == nullptr || e->prefab == nullptr) return CommandResult::fail("select a prefab instance");

    const bool complete = a.flag("complete");
    const PrefabsNow prefabs(s);
    if (std::optional<CommandResult> waits = read_names_first(s, "prefab.unpack", obj({{"id", Value(id.str())}, {"complete", Value(complete)}}), {id})) return std::move(*waits);
    scene::Document unpacked;
    std::vector<scene::Issue> issues;
    std::map<std::uint64_t, std::uint64_t> stable_remap;
    if (!scene::unpack_prefab_instance(*active->doc, id, prefabs.load, complete, unpacked, issues, &prefabs.cache, &stable_remap)) {
        const scene::Issue* const why = scene::first_fault(issues);
        return CommandResult::fail(why == nullptr ? "cannot unpack prefab " + e->prefab->path : why->text());
    }

    std::vector<std::string> warnings;
    ClosedLook look;
    RefRewriteSpec unpack_ref_spec;
    std::map<std::uint64_t, std::string> cross_doc_stables;
    for (const auto& [old_st, new_st] : stable_remap) {
        const std::string text = scene::stable_ref_text(new_st);
        unpack_ref_spec.stable_map[old_st] = text;
        cross_doc_stables[old_st] = text;
    }
    if (!unpack_ref_spec.stable_map.empty()) rewrite_document_refs_in_place(unpacked, unpack_ref_spec);

    const scene::LocalId parent = e->parent;
    const std::uint32_t idx = sibling_index(*active->doc, id);
    scene::Command create;
    create.type = scene::CommandType::CreateEntity;
    create.target = id;
    create.parent = parent;
    create.index = idx;
    create.payload = unpacked.entity_json(id);

    scene::Command batch = scene::cmd_batch({scene::cmd_destroy(id), std::move(create)});
    if (!unpack_ref_spec.stable_map.empty()) {
        append_doc_ref_rewrites(*active->doc, {id}, unpack_ref_spec, batch.batch);
    }

    if (active->doc->is_prefab()) {
        if (const scene::DocumentEntry* ae = s.project()->document(active->name)) {
            warn_open_overrides(s, ae->path, {id}, warnings, look);
        }
    }
    const Renaming renaming(s, cross_doc_stables);
    std::vector<DocumentsStep::Part> other_steps = rewrite_open_documents(s, active->name, cross_doc_stables, warnings, look);
    std::shared_ptr<scene::UndoEffect> effect = other_steps.empty() ? nullptr : std::make_shared<DocumentsStep>(s, std::move(other_steps));

    const scene::Result r = s.apply(batch, false, effect);
    if (!r.ok) {
        if (effect != nullptr) { std::string ignored; (void)effect->undo(ignored); }
        return CommandResult::fail(r.reason);
    }
    const scene::LocalId at = s.select_created(id);

    Object out;
    out.emplace_back("id", Value(at.str()));
    out.emplace_back("complete", Value(complete));
    out.emplace_back("entities", Value(static_cast<std::int64_t>(unpacked.entity_count())));
    CommandResult res = CommandResult::success(Value(std::move(out)));
    res.resolved = obj({{"id", Value(id.str())}, {"complete", Value(complete)}});
    return warned(s, std::move(res), std::move(warnings), std::move(look));
}

CommandResult prefab_select_instances(Session& s, const CommandArgs& a) {
    if (!s.has_project()) return CommandResult::fail("no project open");
    std::string spec = a.str("path");
    if (spec.empty() && s.active() != nullptr) {
        if (s.active()->doc->is_prefab()) spec = s.active()->name;
        else if (const scene::Entity* e = s.active()->doc->find(s.primary()); e != nullptr && e->prefab != nullptr) spec = e->prefab->path;
    }
    const scene::DocumentEntry* entry = find_prefab_entry(*s.project(), spec);
    if (entry == nullptr) return CommandResult::fail("select a prefab instance, open a prefab, or pass path");

    std::vector<scene::LocalId> active_ids;
    Array docs_out;
    std::size_t total = 0;
    const OpenDocument* active = s.active();
    for (const auto& d : s.documents()) {
        Array doc_ids;
        for (const scene::LocalId id : d->doc->all()) {
            const scene::Entity* e = d->doc->find(id);
            if (e != nullptr && e->prefab != nullptr && e->prefab->path == entry->path) {
                doc_ids.emplace_back(id.str());
                ++total;
                if (d.get() == active) active_ids.push_back(id);
            }
        }
        if (!doc_ids.empty()) {
            Object dobj;
            dobj.emplace_back("document", Value(d->name));
            dobj.emplace_back("ids", Value(std::move(doc_ids)));
            docs_out.emplace_back(Value(std::move(dobj)));
        }
    }
    if (active != nullptr && !active->doc->is_prefab()) {
        s.select_undoable(active_ids, active_ids.empty() ? scene::LocalId{} : active_ids.front());
    }

    Array sel_out;
    for (const scene::LocalId id : active_ids) sel_out.emplace_back(id.str());
    Object out;
    out.emplace_back("path", Value(entry->path));
    out.emplace_back("selected", Value(std::move(sel_out)));
    out.emplace_back("documents", Value(std::move(docs_out)));
    out.emplace_back("total", Value(static_cast<std::int64_t>(total)));
    CommandResult res = CommandResult::success(Value(std::move(out)));
    res.resolved = obj({{"path", Value(entry->path)}});
    return res;
}

CommandResult prefab_replace(Session& s, const CommandArgs& a) {
    OpenDocument* active = s.active();
    if (active == nullptr || !s.has_project()) return CommandResult::fail("no active scene");
    const std::string spec = a.str("path");
    const scene::DocumentEntry* entry = find_prefab_entry(*s.project(), spec);
    if (entry == nullptr) return CommandResult::fail("no prefab named " + spec);
    if (std::optional<CommandResult> reads = prefabs_first(s, "prefab.replace", a, {entry->path})) return std::move(*reads);

    if (active->doc->is_prefab()) {
        if (const scene::DocumentEntry* owner = s.project()->document(active->name)) {
            std::string chain;
            if (prefab_would_cycle(s, owner->path, entry->path, chain)) return CommandResult::fail("prefab cycle: " + chain);
        }
    }

    std::vector<scene::LocalId> requested;
    if (const Value* arr = a.get("ids"); arr != nullptr && arr->type() == core::json::Type::Array) {
        for (const Value& v : arr->as_array()) requested.push_back(scene::LocalId::parse(v.as_string()));
    } else {
        requested = s.selection();
    }
    const std::vector<scene::LocalId> targets = topmost_entities(*active->doc, requested);
    if (targets.empty()) return CommandResult::fail("nothing is selected");
    if (std::optional<CommandResult> waits = read_names_first(s, "prefab.replace", with_ids(a.params, requested), targets)) return std::move(*waits);

    const bool keep_name = a.flag("keep_name");
    const std::string base = prefab_base_name(entry->name);
    scene::Command batch = scene::cmd_batch({});
    for (const scene::LocalId id : targets) {
        const scene::Entity* e = active->doc->find(id);
        const scene::LocalId parent = e->parent;
        const std::uint32_t idx = sibling_index(*active->doc, id);
        const std::uint64_t stable = e->stable;
        const std::string ename = keep_name ? e->name : base;

        batch.batch.push_back(scene::cmd_destroy(id));
        scene::Command inst = scene::cmd_instantiate_prefab(ename, entry->path, parent, idx);
        inst.target = id;
        inst.stable = stable;
        batch.batch.push_back(std::move(inst));
        for (const auto& [type, val] : e->components) {
            if (is_placement_component(type)) batch.batch.push_back(scene::cmd_set_component(id, type, val));
        }
    }
    const scene::Result r = s.apply(batch);
    if (!r.ok) return CommandResult::fail(r.reason);
    s.select(targets, targets.front());

    Array replaced, resolved_ids;
    for (const scene::LocalId id : targets) { replaced.emplace_back(id.str()); resolved_ids.emplace_back(id.str()); }
    Object out;
    out.emplace_back("path", Value(entry->path));
    out.emplace_back("replaced", Value(std::move(replaced)));
    CommandResult res = CommandResult::success(Value(std::move(out)));
    Object resolved;
    resolved.emplace_back("path", Value(entry->path));
    resolved.emplace_back("ids", Value(std::move(resolved_ids)));
    if (keep_name) resolved.emplace_back("keep_name", Value(true));
    res.resolved = Value(std::move(resolved));
    return res;
}

constexpr CommandParam kPrefabCreate[] = {
    {"name", "string", "prefab name (default: free name derived from the primary entity)", false},
    {"ids", "array", "local ids to turn into the prefab (default: current selection)", false},
    {"folder", "string", "target folder (default: prefabs, or any folder below assets/)", false},
    {"id", "string", "the instance's local id (a replay passes the logged one)", false},
    {"stable", "string", "the instance's stable id, 16 hex digits (a replay passes the logged one)", false},
    {"prefab_stables", "array", "the stable ids of the prefab's entities (a replay passes the logged ones)", false},
};
constexpr CommandParam kPrefabOpen[] = {
    {"path", "string", "prefab path (prefabs/<name>) or name (default: selected instance's prefab)", false},
    {"id", "string", "local id of a prefab instance (default: primary selection)", false},
};
constexpr CommandParam kPrefabBack[] = {
    {"save", "bool", "save the prefab before returning (default: false)", false},
    {"close", "bool", "close the prefab document if clean (default: false)", false},
};
constexpr CommandParam kPrefabApply[] = {
    {"id", "string", "local id of the prefab instance (default: primary selection)", false},
    {"include_transform", "bool", "also apply the instance root placement (Transform, AffineTransform, WorldPosition) to the prefab (default: false)", false},
    {"component", "string", "apply only this root component's changes", false},
    {"field", "string", "apply only this field of component", false},
    {"path", "string", "exact override path (<Component>/<field> or <id>/<Component>/<field>)", false},
};
constexpr CommandParam kPrefabRevert[] = {
    {"id", "string", "local id of the prefab instance (default: primary selection)", false},
    {"ids", "array", "local ids of prefab instances to revert together", false},
    {"component", "string", "revert only this component", false},
    {"field", "string", "revert only this field of component", false},
    {"path", "string", "exact override path (<Component>/<field> or <id>/<Component>/<field>)", false},
};
constexpr CommandParam kPrefabUnpack[] = {
    {"id", "string", "local id of the prefab instance (default: primary selection)", false},
    {"complete", "bool", "unpack nested prefabs recursively (default: false, one level)", false},
};
constexpr CommandParam kPrefabSelectInstances[] = {
    {"path", "string", "prefab path or name (default: active prefab or selected instance's prefab)", false},
};
constexpr CommandParam kPrefabReplace[] = {
    {"path", "string", "target prefab path (prefabs/<name>) or name", true},
    {"ids", "array", "local ids to replace (default: current selection)", false},
    {"keep_name", "bool", "keep each entity's existing name (default: false)", false},
};

}  // namespace

bool prefab_file_change(const platform::ResolvedRoot& root, const scene::Document& before, const scene::Document& after, PrefabFileChange& change, std::string& error) {
    change.roots.clear();
    for (const scene::LocalId rid : after.roots()) {
        const std::string rel = change.path + "/objects/" + rid.str() + ".json";
        std::string full, refused, text;
        if (!root.inside(rel, full, refused) || !platform::read_text(full, text)) { error = "cannot read prefab file " + rel; return false; }
        Value disk;
        core::json::ParseError at;
        if (!core::json::parse(text, disk, at)) { error = "cannot parse prefab file " + rel; return false; }
        std::vector<ValueChange> changes;
        diff_entity_json("", before.entity_json(rid), after.entity_json(rid), &disk, changes);
        if (!changes.empty()) change.roots.emplace_back(rid, std::move(changes));
    }
    return true;
}

void plan_prefab_change(Session& s, FilePlan& plan, PrefabFileChange change) {
    if (change.roots.empty()) return;
    for (const auto& [rid, values] : change.roots) plan.change(change.path + "/objects/" + rid.str() + ".json", values);
    plan.with(std::make_shared<ApplyPrefabParticipant>(s, std::move(change.name), std::move(change.path), std::move(change.roots)));
}

bool project_has_prefabs(const Session& s) noexcept {
    if (!s.has_project()) return false;
    for (const scene::DocumentEntry& e : const_cast<Session&>(s).project()->documents()) if (e.kind == "prefab") return true;
    return false;
}

bool prefab_would_cycle(const Session& s, std::string_view owner_prefab_path,
                        std::string_view candidate_prefab_path, std::string& chain) {
    if (!s.has_project()) return would_cycle([](std::string_view) -> const scene::Document* { return nullptr; }, owner_prefab_path, candidate_prefab_path, chain);
    const PrefabsNow prefabs(const_cast<Session&>(s));
    return would_cycle(prefabs.load, owner_prefab_path, candidate_prefab_path, chain);
}

bool prefab_instance_has_overrides(const Session& s, const scene::Entity& entity) {
    if (entity.prefab == nullptr) return false;
    for (const scene::Override& ov : entity.prefab->overrides) {
        const std::size_t s1 = ov.path.find('/');
        if (s1 != std::string::npos && ov.path.find('/', s1 + 1) == std::string::npos && is_placement_component(ov.path.substr(0, s1))) continue;
        return true;
    }
    std::map<std::string, Value> baseline;
    (void)resolve_prefab_baseline_root(s, entity.prefab->path, baseline);
    for (const auto& [type, val] : entity.components) {
        if (is_placement_component(type)) continue;
        const auto it = baseline.find(type);
        if (it == baseline.end() || !json_equal(it->second, val)) return true;
    }
    return false;
}

bool prefab_component_has_overrides(const Session& s, const scene::Entity& entity, std::string_view component) {
    if (entity.prefab == nullptr) return false;
    for (const scene::Override& ov : entity.prefab->overrides) {
        const std::size_t s1 = ov.path.find('/');
        if (s1 == std::string::npos) continue;
        const std::size_t s2 = ov.path.find('/', s1 + 1);
        const std::string_view ov_comp = s2 == std::string::npos ? std::string_view(ov.path).substr(0, s1) : std::string_view(ov.path).substr(s1 + 1, s2 - s1 - 1);
        if (ov_comp == component) return true;
    }
    std::map<std::string, Value> baseline;
    (void)resolve_prefab_baseline_root(s, entity.prefab->path, baseline);
    const auto eit = entity.components.find(std::string(component));
    if (eit == entity.components.end()) return false;
    const auto bit = baseline.find(std::string(component));
    return bit == baseline.end() || !json_equal(bit->second, eit->second);
}

std::vector<PrefabOverrideItem> prefab_instance_overrides(const Session& s, const scene::Entity& entity) {
    std::vector<PrefabOverrideItem> out;
    if (entity.prefab == nullptr) return out;
    auto compact_val = [](const Value& v) {
        std::string txt = core::json::write_line(v);
        while (!txt.empty() && (txt.back() == '\n' || txt.back() == '\r')) txt.pop_back();
        if (txt.size() > 32) txt = txt.substr(0, 29) + "...";
        return txt;
    };
    std::map<std::string, Value> baseline;
    (void)resolve_prefab_baseline_root(s, entity.prefab->path, baseline);

    const PrefabsNow prefabs(const_cast<Session&>(s));
    const scene::Document* pf_doc = s.has_project() ? prefabs.load(entity.prefab->path) : nullptr;

    for (const auto& [type, val] : entity.components) {
        if (is_placement_component(type)) continue;
        const auto bit = baseline.find(type);
        if (bit == baseline.end()) {
            out.push_back(PrefabOverrideItem{"", type + " (added component)", type, "", "added", true});
            continue;
        }
        if (json_equal(bit->second, val)) continue;
        if (val.type() == core::json::Type::Object && bit->second.type() == core::json::Type::Object) {
            for (const auto& [k, fv] : val.as_object()) {
                const Value* bv = bit->second.find(k);
                if (bv != nullptr && json_equal(*bv, fv)) continue;
                const std::string summary = (bv != nullptr ? compact_val(*bv) + " -> " : "") + compact_val(fv);
                out.push_back(PrefabOverrideItem{type + "/" + k, type + " / " + k, type, k, summary, true});
            }
        } else {
            out.push_back(PrefabOverrideItem{"", type, type, "", compact_val(val), true});
        }
    }

    for (const scene::Override& ov : entity.prefab->overrides) {
        const std::size_t s1 = ov.path.find('/');
        if (s1 == std::string::npos) continue;
        const std::size_t s2 = ov.path.find('/', s1 + 1);
        if (s2 == std::string::npos) {
            const std::string comp = ov.path.substr(0, s1);
            const std::string field = ov.path.substr(s1 + 1);
            if (is_placement_component(comp)) continue;
            std::string before_txt;
            if (const auto bit = baseline.find(comp); bit != baseline.end()) {
                if (const Value* bv = read_field(schema::find_type(comp), bit->second, field)) before_txt = compact_val(*bv) + " -> ";
            }
            out.push_back(PrefabOverrideItem{ov.path, comp + " / " + field, comp, field, before_txt + compact_val(ov.value), false});
        } else {
            const std::string cid = ov.path.substr(0, s1);
            const std::string comp = ov.path.substr(s1 + 1, s2 - s1 - 1);
            const std::string field = ov.path.substr(s2 + 1);
            std::string prefix = cid;
            if (pf_doc != nullptr) {
                if (const scene::Entity* ce = pf_doc->find(scene::LocalId::parse(cid))) prefix = ce->name;
            }
            out.push_back(PrefabOverrideItem{ov.path, prefix + " > " + comp + " / " + field, comp, field, compact_val(ov.value), false});
        }
    }
    return out;
}

std::string prefab_command_refusal(const Session& s, std::string_view command) {
    if (s.playing() && (command == "prefab.create" || command == "prefab.apply" || command == "prefab.open" || command == "prefab.back")) {
        return "not available in play mode";
    }
    const OpenDocument* d = const_cast<Session&>(s).active();
    const scene::Entity* primary = d != nullptr ? d->doc->find(s.primary()) : nullptr;
    const bool is_inst = primary != nullptr && primary->prefab != nullptr;
    if (command == "prefab.create") return s.selection().empty() ? "nothing is selected" : std::string();
    if (command == "prefab.instantiate") return project_has_prefabs(s) ? std::string() : "the project has no prefabs";
    if (command == "prefab.replace") {
        if (s.selection().empty()) return "nothing is selected";
        return project_has_prefabs(s) ? std::string() : "the project has no prefabs";
    }
    if (command == "prefab.open") {
        if (is_inst) return {};
        return project_has_prefabs(s) ? std::string() : "the project has no prefabs";
    }
    if (command == "prefab.back") {
        if (d == nullptr || !d->doc->is_prefab()) return "not editing a prefab";
        if (s.prefab_return_top() != nullptr) return {};
        for (const auto& open : s.documents()) if (open.get() != d && !open->doc->is_prefab()) return {};
        return "no open scene to return to";
    }
    if (command == "prefab.apply" || command == "prefab.revert") {
        if (!is_inst) return "select a prefab instance";
        if (!prefab_instance_has_overrides(s, *primary)) return "the instance has no overrides";
        return {};
    }
    if (command == "prefab.unpack") return is_inst ? std::string() : "select a prefab instance";
    if (command == "prefab.select-instances") {
        if (is_inst || (d != nullptr && d->doc->is_prefab())) return {};
        return "select a prefab instance or open a prefab";
    }
    return {};
}

namespace {
// The instance's own components and overrides over its prefab's; `places` leaves out all that does not place it.
std::map<std::string, Value> over_prefab(const scene::Entity& entity, std::map<std::string, Value> effective, bool places) {
    for (const auto& [type, val] : entity.components) if (!places || is_placement_component(type)) effective[type] = val;
    if (entity.prefab == nullptr) return effective;
    for (const scene::Override& ov : entity.prefab->overrides) {
        const std::size_t s1 = ov.path.find('/');
        if (s1 == std::string::npos || ov.path.find('/', s1 + 1) != std::string::npos) continue;
        const std::string comp = ov.path.substr(0, s1);
        if (places && !is_placement_component(comp)) continue;
        const std::string field = ov.path.substr(s1 + 1);
        auto it = effective.find(comp);
        if (it == effective.end()) {
            const schema::ReadScope read("scene");
            const schema::Type* st = schema::find_type(comp);
            if (st == nullptr) continue;
            it = effective.emplace(comp, scene::override_base(*st)).first;
        }
        std::string error;
        (void)change_field(schema::find_type(comp), it->second, field, ov.value, error);
    }
    return effective;
}

// What places each prefab's root, kept until a prefab or the project changes: reading one expands the whole prefab.
struct PrefabPlaces final : CommandState {
    std::uint64_t prefabs = 0, project = 0;
    std::map<std::string, std::map<std::string, Value>, std::less<>> roots;
};
const std::map<std::string, Value>& prefab_place(Session& s, const std::string& path) {
    std::unique_ptr<CommandState>& state = s.command_state("prefab.places");
    if (state == nullptr) state = std::make_unique<PrefabPlaces>();
    auto& kept = static_cast<PrefabPlaces&>(*state);
    if (kept.prefabs != s.prefab_revision() || kept.project != s.project_revision()) {
        kept.roots.clear();
        kept.prefabs = s.prefab_revision(); kept.project = s.project_revision();
    }
    const auto [it, first] = kept.roots.try_emplace(path);
    if (first) {
        (void)resolve_prefab_baseline_root(s, path, it->second);
        std::erase_if(it->second, [](const auto& c) { return !is_placement_component(c.first); });
    }
    return it->second;
}
}  // namespace

std::map<std::string, Value> prefab_effective_root_components(const Session& s, const scene::Entity& entity,
                                                              std::map<std::string, Value>* baseline_out) {
    std::map<std::string, Value> baseline;
    if (entity.prefab != nullptr) (void)resolve_prefab_baseline_root(s, entity.prefab->path, baseline);
    if (baseline_out != nullptr) *baseline_out = baseline;
    return over_prefab(entity, std::move(baseline), false);
}

bool entity_has(const Session& s, const scene::Entity& entity, std::string_view type) {
    const std::string name(type);
    return entity.components.contains(name) || (entity.prefab != nullptr && prefab_effective_root_components(s, entity).contains(name));
}

const std::map<std::string, Value>& placed_components(Session& s, const scene::Entity& entity, std::map<std::string, Value>& room) {
    if (entity.prefab == nullptr) return entity.components;
    room = over_prefab(entity, prefab_place(s, entity.prefab->path), true);
    return room;
}

scene::Mat4 prefab_world_matrix(Session& s, const scene::Document& doc, scene::LocalId id) {
    std::vector<const scene::Entity*> chain;
    for (const scene::Entity* e = doc.find(id); e != nullptr && chain.size() < 1024; e = e->parent.valid() ? doc.find(e->parent) : nullptr) chain.push_back(e);
    scene::Mat4 world;
    std::map<std::string, Value> room;
    for (std::size_t i = chain.size(); i-- > 0;) world = world * scene::components_local_matrix(placed_components(s, *chain[i], room));
    return world;
}

void append_transform(std::vector<scene::Command>& batch, const scene::Entity& entity, Value transform) {
    if (entity.prefab != nullptr)
        for (const scene::Override& ov : entity.prefab->overrides) if (ov.path.starts_with("Transform/")) batch.push_back(scene::cmd_clear_override(entity.id, ov.path));
    batch.push_back(scene::cmd_set_component(entity.id, "Transform", std::move(transform)));
}

bool prefab_build_property_set_commands(const Session& s, scene::LocalId id, std::string_view type, std::string_view field,
                                        const Value& value, std::vector<scene::Command>& out, std::string& error) {
    if (s.playing()) return false;
    const OpenDocument* active = const_cast<Session&>(s).active();
    const scene::Entity* e = active != nullptr ? active->doc->find(id) : nullptr;
    return e != nullptr && prefab_property_commands(s, *e, type, field, value, out, error);
}

// Diff the edited list against the effective one. A member override on another entry stays a member override.
static void list_commands(const scene::Entity& e, const std::string& prefix, const schema::Field& list, const Value& base,
                   const Value& before, const Value& after, std::vector<scene::Command>& out) {
    struct Change { const Value *base = nullptr, *before = nullptr, *after = nullptr; };
    std::map<std::string, Change> changes;
    const auto index = [&](const Value& on, const Value* Change::*slot) {
        const auto* entries = on.find(list.name);
        if (entries != nullptr && entries->type() == core::json::Type::Array)
            for (const auto& entry : entries->as_array()) changes[prefix + schema::entry_path(list, entry)].*slot = &entry;
    };
    index(base, &Change::base);
    index(before, &Change::before);
    index(after, &Change::after);
    const auto equal = [](const Value* a, const Value* b) { return a == b || (a != nullptr && b != nullptr && json_equal(*a, *b)); };
    for (const auto& [path, change] : changes) {
        if (equal(change.before, change.after)) continue;
        const bool revert = equal(change.base, change.after);
        for (const auto& ov : e.prefab->overrides)
            if ((revert || ov.path != path) && includes_override(path, ov.path)) out.push_back(scene::cmd_clear_override(e.id, ov.path));
        if (!revert) out.push_back(scene::cmd_set_override(e.id, path, change.after != nullptr ? *change.after : Value{}));
    }
}

bool prefab_property_commands(const Session& s, const scene::Entity& entity, std::string_view type, std::string_view field,
                              const Value& value, std::vector<scene::Command>& out, std::string& error) {
    const scene::Entity* const e = &entity;
    const scene::LocalId id = entity.id;
    if (e->prefab == nullptr || e->components.contains(std::string(type))) return false;
    std::map<std::string, Value> baseline;
    if (!read_prefab_baseline_root(s, e->prefab->path, baseline)) return false;
    const auto bit = baseline.find(std::string(type));
    if (bit == baseline.end()) return false;

    Value norm_field, norm_comp;
    std::vector<std::pair<std::string, Value>> linked;
    std::vector<std::string> lost;
    Value given = value;  // without a version it is the current one's
    const schema::Type* st = schema::find_type(type);
    if (st != nullptr) (void)schema::stamp_field_version(*st, field, given);
    // the instance's own component, whose unknown fields stay
    const std::string ov_path = std::string(type) + "/" + std::string(field), own = std::string(type) + "/";
    Value before = bit->second;
    bool overridden = false;
    for (const scene::Override& ov : e->prefab->overrides) {
        if (!ov.path.starts_with(own)) continue;
        std::string ignored;
        (void)change_field(st, before, ov.path.substr(own.size()), ov.value, ignored);
        overridden = overridden || ov.path == ov_path;
    }
    if (!normalize_component_field(type, field, field.contains('[') ? before : bit->second, given, norm_field, norm_comp, error, lost, &linked, &before)) {
        error = "set-property: " + error;
        return true;
    }
    // set-override names what goes from a value the instance has itself
    std::vector<std::string> warnings;
    if (!overridden) name_lost(std::string(type), lost, warnings);
    for (const std::string& line : warnings) core::emit(core::Severity::Warning, "prefab", line);

    // Placement components belong to the instance itself so they never leak into the prefab or reset on revert-all.
    if (is_placement_component(type)) {
        out.push_back(scene::cmd_set_component(id, type, std::move(norm_comp)));
        return true;
    }

    if (st != nullptr) {
        const auto list = std::ranges::find(st->fields, field, &schema::Field::name);
        if (list != st->fields.end() && !list->keyed.empty()) {
            list_commands(entity, own, *list, bit->second, before, norm_comp, out);
            return true;
        }
    }

    out.push_back(scene::cmd_set_override(id, ov_path, std::move(norm_field)));
    for (auto& [lf, lv] : linked) out.push_back(scene::cmd_set_override(id, std::string(type) + "/" + lf, std::move(lv)));
    return true;
}

bool prefab_try_property_set(Session& s, scene::LocalId id, std::string_view type, std::string_view field,
                             const Value& value, bool merge, CommandResult& out) {
    std::vector<scene::Command> ops;
    std::string err;
    if (!prefab_build_property_set_commands(s, id, type, field, value, ops, err)) return false;
    if (!err.empty()) { out = CommandResult::fail(err); return true; }
    if (ops.empty()) { out = CommandResult::success(Value(Object{})); return true; }
    scene::Command cmd = ops.size() == 1 ? std::move(ops.front()) : scene::cmd_batch(std::move(ops));
    const scene::Result r = s.apply(cmd, merge);
    if (!r.ok) { out = CommandResult::fail(r.reason); return true; }
    Object res;
    res.emplace_back("override", Value(std::string(type) + "/" + std::string(field)));
    res.emplace_back("edits", Value(static_cast<std::int64_t>(s.edit_count())));
    out = CommandResult::success(Value(std::move(res)));
    return true;
}

std::vector<ui::MenuItem> prefab_hierarchy_menu_items(Session& s, scene::LocalId id, const CommandChoice& choose) {
    std::vector<ui::MenuItem> items;
    const OpenDocument* d = s.active();
    const scene::Entity* e = d != nullptr ? d->doc->find(id) : nullptr;
    if (e == nullptr) return items;

    const auto make_item = [&](std::string_view cmd, Value params, std::string title = {}) {
        const EditorCommand* c = find_editor_command(cmd);
        ui::MenuItem m;
        m.name = std::string(cmd);
        if (c == nullptr) return m;
        m.text = title.empty() ? std::string(c->title) : std::move(title);
        const CommandAsk* ask = command_ask(cmd);
        if (ask != nullptr && params.find(ask->param) == nullptr && !m.text.ends_with("...")) m.text += "...";
        m.shortcut = shortcut_label(command_shortcut(s, c->name));
        m.tooltip = command_refusal(s, *c);
        m.enabled = m.tooltip.empty();
        m.run = [choose, name = std::string(cmd), params = std::move(params)] { choose(name, params); };
        return m;
    };

    const std::string sid = id.str();
    items.push_back(make_item("prefab.create", Value(Object{})));
    if (e->prefab != nullptr) {
        items.push_back(make_item("prefab.open", obj({{"path", Value(e->prefab->path)}})));
        items.push_back(make_item("prefab.apply", obj({{"id", Value(sid)}})));
        items.push_back(make_item("prefab.revert", obj({{"id", Value(sid)}})));
        items.push_back(ui::MenuItem::line());
        items.push_back(make_item("prefab.unpack", obj({{"id", Value(sid)}, {"complete", Value(false)}}), "Unpack Prefab"));
        items.push_back(make_item("prefab.unpack", obj({{"id", Value(sid)}, {"complete", Value(true)}}), "Unpack Prefab Completely"));
        items.push_back(ui::MenuItem::line());
        items.push_back(make_item("prefab.select-instances", obj({{"path", Value(e->prefab->path)}})));
    }
    items.push_back(make_item("prefab.replace", Value(Object{})));
    return items;
}

JAGE_EDITOR_COMMAND("prefab.create", "Create Prefab", "Entity", "", "creates a prefab from the selection and turns the selection into an instance in one undoable step; children get new ids, which every name of them takes, in the open world's closed chunks too: not_reached lists chunks that did not open, not_whole documents that did not read whole, not_searched a world open without its stream", kPrefabCreate, &prefab_create, true, true, true, None);
JAGE_EDITOR_COMMAND("prefab.open", "Open Prefab", "Entity", "", "opens a prefab document for editing and remembers the scene to return to", kPrefabOpen, &prefab_open, true, false, true, None);
JAGE_EDITOR_COMMAND("prefab.back", "Return to Scene", "Entity", "", "returns from editing a prefab to the scene and selection it was opened from", kPrefabBack, &prefab_back, true, true, true, None);
JAGE_EDITOR_COMMAND("prefab.apply", "Apply Prefab", "Entity", "", "applies an instance's overrides to its prefab document and clears them on the instance in one undoable step", kPrefabApply, &prefab_apply, true, true, true, None);
JAGE_EDITOR_COMMAND("prefab.revert", "Revert Prefab Overrides", "Entity", "", "reverts all, one component, or one field of a prefab instance's overrides", kPrefabRevert, &prefab_revert, true, true, true, None);
JAGE_EDITOR_COMMAND("prefab.unpack", "Unpack Prefab", "Entity", "", "unpacks a prefab instance one level or completely while keeping entity references valid; not_reached, not_whole and not_searched as in prefab.create", kPrefabUnpack, &prefab_unpack, true, true, true, None);
JAGE_EDITOR_COMMAND("prefab.select-instances", "Select Prefab Instances", "Entity", "", "selects all instances of a prefab in the active scene and lists instances across open scenes", kPrefabSelectInstances, &prefab_select_instances, true, false, true, None);
JAGE_EDITOR_COMMAND("prefab.replace", "Replace with Prefab", "Entity", "", "replaces the selected entities with instances of another prefab preserving ids and transforms", kPrefabReplace, &prefab_replace, true, true, true, None);

}  // namespace jage::editor
