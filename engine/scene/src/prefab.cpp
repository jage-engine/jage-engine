#include "jage/scene/prefab.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"

#include <memory>
#include <charconv>
#include <cstdio>
#include <algorithm>
#include <iterator>

#include "jage/core/hash.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/schema/migrate.hpp"
#include "jage/schema/schema.hpp"

namespace jage::scene {
namespace {

std::string ref_to_text(std::uint64_t id) { return id == 0 ? std::string() : id >= kFirstStableRef ? stable_ref_text(id) : LocalId{static_cast<std::uint32_t>(id)}.str(); }
bool ref_from_text(std::string_view text, std::uint64_t& id) {
    if (text.empty()) { id = 0; return true; }
    if (parse_stable_ref(text, id)) return true;
    const LocalId l = LocalId::parse(text);
    if (!l.valid()) return false;
    id = l.value;
    return true;
}
std::string asset_to_text(std::uint64_t id, std::uint64_t) {
    if (id == 0 || core::is_script_local_id(id)) return {};
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(id));
    return std::string(buf);
}
bool asset_from_text(std::string_view text, std::uint64_t, std::uint64_t& id) { if (text.empty()) { id = 0; return true; } id = std::strtoull(std::string(text).c_str(), nullptr, 16); return true; }

void visit_fields(const schema::Type& type, core::json::Value& object, const std::string& prefix,
                  const std::function<void(std::string_view, core::json::Value&)>& fn) {
    if (object.type() != core::json::Type::Object) return;
    for (const schema::Field& f : type.fields) {
        core::json::Value* v = object.find(std::string(f.name));
        if (v == nullptr) continue;
        const std::string base = prefix.empty() ? std::string(f.name) : prefix.ends_with(']') ?
            prefix.substr(0, prefix.size() - 1) + "." + std::string(f.name) + "]" : prefix + "." + std::string(f.name);
        auto visit_one = [&](core::json::Value& cell, const std::string& path, schema::Kind kind, std::uint64_t nested) {
            if (kind == schema::Kind::EntityRef) {
                if (cell.type() == core::json::Type::String) fn(path, cell);
            } else if (kind == schema::Kind::Struct) {
                if (const schema::Type* n = schema::find_type(nested)) visit_fields(*n, cell, path, fn);
            }
        };
        if (f.kind == schema::Kind::Buffer && v->type() == core::json::Type::Array) {
            auto& arr = v->as_array();
            for (std::size_t idx = 0; idx < arr.size(); ++idx)
                visit_one(arr[idx], !f.keyed.empty() && prefix.empty() ? schema::entry_path(f, arr[idx]) : base + "." + std::to_string(idx), f.element, f.type);
        } else if (f.count > 1 && v->type() == core::json::Type::Array) {
            auto& arr = v->as_array();
            for (std::size_t idx = 0; idx < arr.size(); ++idx) visit_one(arr[idx], base + "." + std::to_string(idx), f.kind, f.type);
        } else {
            visit_one(*v, base, f.kind, f.type);
        }
    }
}

void visit_override_fields(const schema::Type& type, std::string_view field_path, const std::string& full_prefix,
                           core::json::Value& value, const std::function<void(std::string_view, core::json::Value&)>& fn) {
    schema::KeyedPath entry;
    if (schema::keyed_path(type, field_path, entry)) {
        const auto* element = schema::find_type(entry.list->type);
        if (entry.member.empty()) visit_fields(*element, value, std::string(field_path), fn);
        else visit_override_fields(*element, entry.member, {}, value, [&](std::string_view tail, core::json::Value& cell) {
            fn(std::string(field_path.substr(0, field_path.size() - entry.member.size() - 1)) + std::string(tail) + "]", cell);
        });
        return;
    }
    const std::size_t dot = field_path.find('.');
    const std::string_view head = dot == std::string_view::npos ? field_path : field_path.substr(0, dot);
    const schema::Field* f = nullptr;
    for (const schema::Field& cand : type.fields) if (cand.name == head) { f = &cand; break; }
    if (f == nullptr) return;
    const std::string base = full_prefix.empty() ? std::string(head) : full_prefix + "." + std::string(head);
    auto visit_one = [&](core::json::Value& cell, const std::string& path, schema::Kind kind, std::uint64_t nested) {
        if (kind == schema::Kind::EntityRef) {
            if (cell.type() == core::json::Type::String) fn(path, cell);
        } else if (kind == schema::Kind::Struct) {
            if (const schema::Type* n = schema::find_type(nested)) visit_fields(*n, cell, path, fn);
        }
    };
    if (dot != std::string_view::npos) {
        const std::string_view tail = field_path.substr(dot + 1);
        if (f->kind == schema::Kind::Buffer || f->count > 1) {
            const std::size_t dot2 = tail.find('.');
            const std::string_view idx_part = dot2 == std::string_view::npos ? tail : tail.substr(0, dot2);
            const std::string elem_path = base + "." + std::string(idx_part);
            const schema::Kind elem_kind = f->kind == schema::Kind::Buffer ? f->element : f->kind;
            if (dot2 == std::string_view::npos) {
                visit_one(value, elem_path, elem_kind, f->type);
            } else if (elem_kind == schema::Kind::Struct) {
                if (const schema::Type* nested = schema::find_type(f->type))
                    visit_override_fields(*nested, tail.substr(dot2 + 1), elem_path, value, fn);
            }
            return;
        }
        if (f->kind == schema::Kind::Struct) {
            if (const schema::Type* nested = schema::find_type(f->type))
                visit_override_fields(*nested, tail, base, value, fn);
        }
        return;
    }
    if (f->kind == schema::Kind::Buffer && value.type() == core::json::Type::Array) {
        auto& arr = value.as_array();
        for (std::size_t idx = 0; idx < arr.size(); ++idx) visit_one(arr[idx], base + "." + std::to_string(idx), f->element, f->type);
    } else if (f->count > 1 && value.type() == core::json::Type::Array) {
        auto& arr = value.as_array();
        for (std::size_t idx = 0; idx < arr.size(); ++idx) visit_one(arr[idx], base + "." + std::to_string(idx), f->kind, f->type);
    } else {
        visit_one(value, base, f->kind, f->type);
    }
}

void remap_fields(const schema::Type& type, core::json::Value& object, const std::map<LocalId, LocalId>& map) {
    visit_fields(type, object, {}, [&](std::string_view, core::json::Value& cell) {
        const auto it = map.find(LocalId::parse(cell.as_string()));
        if (it != map.end()) cell = core::json::Value(it->second.str());
    });
}

core::json::Value* walk(core::json::Value& v, std::string_view path) {
    core::json::Value* cur = &v;
    std::size_t i = 0;
    while (i <= path.size()) {
        const std::size_t dot = path.find('.', i);
        const std::string key(path.substr(i, dot == std::string_view::npos ? std::string_view::npos : dot - i));
        if (key.empty()) return nullptr;
        if (cur->type() == core::json::Type::Array) {
            std::size_t at = 0;
            const auto [end, ec] = std::from_chars(key.data(), key.data() + key.size(), at);
            if (ec != std::errc{} || end != key.data() + key.size() || at >= cur->as_array().size()) return nullptr;
            cur = &cur->as_array()[at];
            if (dot == std::string_view::npos) break;
            i = dot + 1;
            continue;
        }
        cur = cur->find(key);
        if (cur == nullptr) return nullptr;
        if (dot == std::string_view::npos) break;
        i = dot + 1;
    }
    return cur;
}

// a prefab entity's stable id inside an instance: the same for every expansion of that instance
std::uint64_t instance_stable(std::uint64_t instance, std::uint64_t prefab_entity) noexcept {
    const std::uint64_t h = core::hash_combine(instance, prefab_entity);
    return h == 0 ? 1 : h;
}

// copies the prefab's subtree under `parent` of `out` with fresh local ids; stable ids derive from `instance` (0: kept)
void copy_subtree(const Document& prefab, LocalId src, Document& out, LocalId parent, std::map<LocalId, LocalId>& map, std::vector<LocalId>& created, std::uint64_t instance) {
    const Entity* e = prefab.find(src);
    if (e == nullptr) return;
    Entity& n = out.create(e->name, parent, {}, instance != 0 ? instance_stable(instance, e->stable) : e->stable);
    map[src] = n.id;
    created.push_back(n.id);
    n.components = e->components;
    n.component_order = e->component_order;
    if (e->prefab != nullptr) { n.prefab = std::make_unique<PrefabInstance>(*e->prefab); }
    for (const LocalId c : e->children) copy_subtree(prefab, c, out, n.id, map, created, instance);
}

void copy_subtree_verbatim(const Document& src_doc, LocalId src, Document& out, LocalId parent) {
    const Entity* e = src_doc.find(src);
    if (e == nullptr) return;
    Entity& n = out.create(e->name, parent, e->id, e->stable);
    n.components = e->components;
    n.component_order = e->component_order;
    if (e->prefab != nullptr) n.prefab = std::make_unique<PrefabInstance>(*e->prefab);
    for (const LocalId c : e->children) copy_subtree_verbatim(src_doc, c, out, n.id);
}

bool overlay(Document& doc, LocalId id, const std::string& path, const core::json::Value& value, std::vector<Issue>& issues) {
    const schema::ReadScope read("scene");
    const auto command = path.contains('[') ? cmd_set_override(id, path, value) : cmd_put_override(id, path, value);
    const auto result = apply(doc, command);
    if (!result.ok) issues.push_back(Issue{std::string(doc.directory()), id.str(), "", path, "", result.reason});
    return result.ok;
}

void remap_override_value(const schema::Type& type, std::string_view field_path, core::json::Value& value, const std::map<LocalId, LocalId>& map) {
    visit_override_fields(type, field_path, {}, value, [&](std::string_view, core::json::Value& cell) {
        if (const auto it = map.find(LocalId::parse(cell.as_string())); it != map.end()) cell = core::json::Value(it->second.str());
    });
}

void collect_stable_pairs(const Document& before_doc, LocalId b_id, const Document& after_doc, LocalId a_id,
                          std::map<std::uint64_t, std::uint64_t>& remap) {
    const Entity* be = before_doc.find(b_id);
    const Entity* ae = after_doc.find(a_id);
    if (be == nullptr || ae == nullptr) return;
    if (be->stable != ae->stable) remap[be->stable] = ae->stable;
    const std::size_t n = std::min(be->children.size(), ae->children.size());
    for (std::size_t i = 0; i < n; ++i) collect_stable_pairs(before_doc, be->children[i], after_doc, ae->children[i], remap);
}

// False when a name of the dotted path is no field of its struct: a newer engine or other code of the game declares it.
bool declares(const schema::Type& type, std::string_view path) {
    schema::KeyedPath entry;
    if (schema::keyed_path(type, path, entry)) return entry.member.empty() || declares(*schema::find_type(entry.list->type), entry.member);
    const schema::Type* t = &type;
    while (!path.empty()) {
        const std::string_view key = path.substr(0, path.find('.'));
        path.remove_prefix(std::min(path.size(), key.size() + 1));
        if (key.find_first_not_of("0123456789") == std::string_view::npos) continue;  // a place in a list
        const auto f = std::ranges::find(t->fields, key, &schema::Field::name);
        if (f == t->fields.end()) return false;
        t = (f->kind == schema::Kind::Buffer ? f->element : f->kind) == schema::Kind::Struct ? schema::find_type(f->type) : nullptr;
        if (t == nullptr) return true;
    }
    return true;
}
// An override path's parts: "[<prefab id>/]<component>/<field>".
struct OverridePath {
    std::string_view child, component, field;
    explicit OverridePath(std::string_view path) {
        const std::size_t end = path.rfind('/');
        if (end == std::string_view::npos) return;
        field = path.substr(end + 1);
        const std::string_view owner = path.substr(0, end);
        const std::size_t begin = owner.rfind('/');
        component = owner.substr(begin == std::string_view::npos ? 0 : begin + 1);
        if (begin != std::string_view::npos) child = owner.substr(0, begin);
    }
};
// An override of a field that no loaded code declares goes onto the component as data; false for every other one.
bool put_unknown(Document& out, LocalId root, const std::map<LocalId, LocalId>& map, const Override& ov) {
    const OverridePath path(ov.path);
    const schema::ReadScope read("scene");
    const schema::Type* st = schema::find_type(path.component);
    if (st == nullptr || path.field.empty() || declares(*st, path.field)) return false;
    if (path.field.contains('[')) return false;
    LocalId target = root;
    if (!path.child.empty()) {
        const auto it = map.find(LocalId::parse(path.child));
        if (it == map.end()) return false;
        target = it->second;
    }
    Entity* e = out.find(target);
    if (e == nullptr) return false;
    const auto it = e->components.find(std::string(path.component));
    if (it == e->components.end()) return false;
    // a struct on the way that the prefab's file does not hold is made: it is as undeclared as the field in it. A number names a
    // place in a list, and no list is made; the component changes only when the whole path is laid
    const auto number = [](std::string_view part) { return !part.empty() && std::ranges::all_of(part, [](char c) { return c >= '0' && c <= '9'; }); };
    core::json::Value laid = it->second;
    core::json::Value* owner = &laid;
    std::string_view rest = path.field;
    for (std::size_t dot = rest.find('.'); dot != std::string_view::npos; dot = rest.find('.')) {
        const std::string_view key = rest.substr(0, dot);
        rest.remove_prefix(dot + 1);
        if (owner->type() == core::json::Type::Object && number(key)) return false;
        core::json::Value* next = owner->type() == core::json::Type::Object || owner->type() == core::json::Type::Array ? walk(*owner, key) : nullptr;
        if (next == nullptr && owner->type() == core::json::Type::Object && !key.empty()) {
            owner->set(std::string(key), core::json::Value(core::json::Object{}));
            next = owner->find(key);
        }
        if (next == nullptr) return false;
        owner = next;
    }
    if (owner->type() != core::json::Type::Object || rest.empty() || number(rest)) return false;
    owner->set(std::string(rest), ov.value);
    it->second = std::move(laid);
    return true;
}
// Puts an override onto its expanded instance, with an issue for one of an unknown field and one that goes nowhere.
void put_override(const Document& doc, const Entity& instance, Document& out, LocalId root, const std::map<LocalId, LocalId>& map, const Override& ov, std::vector<Issue>& issues) {
    const OverridePath path(ov.path);
    // apply_override gives an instance a component its prefab lacks; an unknown field is kept only on one the prefab has
    bool had = false;
    if (const auto at = path.child.empty() ? map.end() : map.find(LocalId::parse(path.child)); path.child.empty() || at != map.end())
        if (const Entity* e = out.find(path.child.empty() ? root : at->second)) had = e->components.find(std::string(path.component)) != e->components.end();
    const bool resolves = apply_override(out, root, map, ov.path, ov.value);
    const schema::ReadScope read("scene");
    const schema::Type* st = schema::find_type(path.component);
    const bool unknown = resolves ? st != nullptr && !path.field.empty() && !declares(*st, path.field) : had && put_unknown(out, root, map, ov);
    if (resolves && !unknown) return;
    if (!unknown) { issues.push_back(object_issue(instance.stable, Issue{std::string(doc.directory()), instance.name, "", ov.path, "", "override path does not resolve"})); return; }
    const Entity* top = &instance;
    while (const Entity* above = top->parent.valid() ? doc.find(top->parent) : nullptr) top = above;
    Issue i{platform::join(doc.directory(), "objects/" + top->id.str() + ".json"), instance.name, std::string(path.component), std::string(path.field), "", "unknown field, kept as data in the prefab override " + ov.path + ": neither this engine nor the game's code declares it"};
    i.unknown_field = true;
    issues.push_back(object_issue(instance.stable, std::move(i)));
}

// `later`: takes the entity's own children, which the caller expands below it next, in their order.
bool expand_into(const Document& doc, const PrefabLoader& load, Document& out, LocalId parent, LocalId src,
                 std::vector<Issue>& issues, int depth, const PrefabCache* reasons, std::vector<std::string>& stack, std::vector<LocalId>* later = nullptr);

// A prefab with its own instances expanded. The overrides of its instances name objects by the ids given here, so these never change.
bool flatten_prefab(const Document& prefab, const PrefabLoader& load, Document& flat, std::vector<Issue>& issues, int depth, const PrefabCache* reasons, std::vector<std::string>& stack) {
    flat.set_name(prefab.name());
    flat.set_prefab(true);
    for (const LocalId id : prefab.all()) flat.reserve_id(id);
    bool ok = true;
    for (const LocalId r : prefab.roots()) if (!expand_into(prefab, load, flat, {}, r, issues, depth, reasons, stack)) ok = false;
    return ok;
}

bool expand_into(const Document& doc, const PrefabLoader& load, Document& out, LocalId parent, LocalId src,
                 std::vector<Issue>& issues, int depth, const PrefabCache* reasons, std::vector<std::string>& stack, std::vector<LocalId>* later) {
    const Entity* e = doc.find(src);
    if (e == nullptr) return false;
    if (e->prefab == nullptr) {
        Entity& n = out.create(e->name, parent, e->id, e->stable);
        n.components = e->components;
        n.component_order = e->component_order;
        if (later != nullptr) { *later = e->children; return true; }
        bool ok = true;
        for (const LocalId c : e->children) if (!expand_into(doc, load, out, n.id, c, issues, depth, reasons, stack)) ok = false;
        return ok;
    }
    if (const auto cyc = std::find(stack.begin(), stack.end(), e->prefab->path); cyc != stack.end()) {
        std::string chain;
        for (auto it = cyc; it != stack.end(); ++it) chain += *it + " -> ";
        chain += e->prefab->path;
        Entity& n = out.create(e->name, parent, e->id, e->stable);
        n.components = e->components;
        n.component_order = e->component_order;
        issues.push_back(object_issue(e->stable, Issue{std::string(doc.directory()), e->name, "", "prefab", e->prefab->path, "prefab cycle (" + chain + "), placeholder kept"}));
        return false;
    }
    // the instance root keeps its own id, stable id and transform; the prefab's root components merge under it
    if (depth > 16) { issues.push_back(object_issue(e->stable, Issue{std::string(doc.directory()), e->name, "", "prefab", "", "prefab nesting deeper than 16, instance left empty"})); return false; }
    const Document* prefab = load ? load(e->prefab->path) : nullptr;  // no loader: every prefab is missing
    Entity& n = out.create(e->name, parent, e->id, e->stable);
    n.components = e->components;
    n.component_order = e->component_order;
    if (prefab == nullptr) {
        // a name Windows cannot hold is a missing prefab there; every other refusal says that the path leaves the project
        const std::string why = reasons != nullptr ? reasons->issue(e->prefab->path) : std::string();
        const platform::PathRefusal cls = reasons != nullptr ? reasons->refusal(e->prefab->path) : platform::PathRefusal::None;
        const char* what = cls == platform::PathRefusal::None || cls == platform::PathRefusal::WindowsName ? "prefab not found, placeholder kept" : "prefab refused, placeholder kept";
        issues.push_back(object_issue(e->stable, Issue{std::string(doc.directory()), e->name, "", "prefab", e->prefab->path, why.empty() ? std::string(what) : std::string(what) + ": " + why}));
        return false;
    }
    // a prefab holding instances (a variant's root, nested prefabs) expands first; its own entities keep their ids
    Document flat;
    bool nested = false;
    bool nested_ok = true;
    for (const LocalId id : prefab->all()) if (prefab->find(id)->prefab != nullptr) { nested = true; break; }
    if (nested) {
        stack.push_back(e->prefab->path);
        nested_ok = flatten_prefab(*prefab, load, flat, issues, depth + 1, reasons, stack);
        stack.pop_back();
        prefab = &flat;
    }
    std::map<LocalId, LocalId> map;
    std::vector<LocalId> created;
    // the prefab's roots: components of the first root merge into the instance (the instance's own values win), its children and other roots hang below
    const std::vector<LocalId> proots = prefab->roots();
    for (std::size_t i = 0; i < proots.size(); ++i) {
        const Entity* pr = prefab->find(proots[i]);
        if (i == 0) {
            map[pr->id] = n.id;
            for (const auto& [type, value] : pr->components) if (!n.components.contains(type)) n.components[type] = value;
            for (const LocalId c : pr->children) copy_subtree(*prefab, c, out, n.id, map, created, n.stable);
        } else {
            copy_subtree(*prefab, proots[i], out, n.id, map, created, n.stable);
        }
    }
    // references inside the expanded subtree point at the new ids
    for (const LocalId id : created) {
        Entity* ce = out.find(id);
        for (auto& [type, value] : ce->components) {
            const schema::ReadScope read("scene");
            if (const schema::Type* st = schema::find_type(type)) remap_references(*st, value, map);
        }
    }
    for (auto& [type, value] : n.components) {
        const schema::ReadScope read("scene");
        if (const schema::Type* st = schema::find_type(type)) remap_references(*st, value, map);
    }
    for (const Override& ov : e->prefab->overrides) put_override(doc, *e, out, n.id, map, ov, issues);
    // the instance's own children (objects added to the instance) follow the prefab's
    if (later != nullptr) { *later = e->children; return nested_ok; }
    for (const LocalId c : e->children) if (!expand_into(doc, load, out, n.id, c, issues, depth, reasons, stack)) nested_ok = false;
    return nested_ok;
}

}  // namespace

const schema::RefCodec& scene_ref_codec() noexcept {
    static const schema::RefCodec codec{&ref_to_text, &ref_from_text, &asset_to_text, &asset_from_text};
    return codec;
}

void visit_entity_refs(const schema::Type& type, core::json::Value& value, const std::function<void(std::string_view, core::json::Value&)>& fn) { visit_fields(type, value, {}, fn); }
void visit_override_entity_refs(const schema::Type& type, std::string_view field_path, core::json::Value& value,
                                const std::function<void(std::string_view, core::json::Value&)>& fn) { visit_override_fields(type, field_path, {}, value, fn); }
void remap_references(const schema::Type& type, core::json::Value& value, const std::map<LocalId, LocalId>& map) { remap_fields(type, value, map); }

std::uint32_t unnamed_version(const schema::Type& type) noexcept {
    struct Risen { std::string_view type; std::uint32_t from; };
    // the engine's components that rose since stored edits name their version, with the one before
    static constexpr Risen kRisen[] = {{"CharacterMotor", 1}, {"CsgBody", 1}, {"CsgCombine", 1}, {"NetSendSettings", 3}, {"PaintedBy", 1}, {"PaintedObjects", 1}, {"PaintedStroke", 1}, {"ReflectionProbe", 1}, {"TileChunk2D", 1}, {"TileLayer2D", 1}, {"TileRule2D", 1}, {"WaterExcluder", 1}, {"Weather", 1}};
    for (const Risen& r : kRisen) if (r.type == type.name) return std::min(r.from, type.version);
    return type.version;
}

core::json::Value override_base(const schema::Type& type) {
    core::json::Value base = schema::to_json(type, type.defaults, scene_ref_codec());
    const std::uint32_t version = unnamed_version(type);
    core::json::Value older{core::json::Object{}};
    std::string error;
    if (version >= type.version || !schema::migrate_fields(type, older, version, error)) return base;
    for (const auto& [name, value] : older.as_object()) base.set(name, value);
    base.set("$v", core::json::Value(static_cast<std::int64_t>(type.version)));
    return base;
}

bool apply_override(Document& doc, LocalId root, const std::map<LocalId, LocalId>& prefab_to_local, std::string_view path, const core::json::Value& value) {
    // "<prefab id>/<component>/<field>" or "<component>/<field>"
    std::vector<std::string> parts;
    std::size_t i = 0;
    while (i <= path.size()) { const std::size_t s = path.find('/', i); parts.emplace_back(path.substr(i, s == std::string_view::npos ? std::string_view::npos : s - i)); if (s == std::string_view::npos) break; i = s + 1; }
    LocalId target = root;
    std::size_t k = 0;
    if (parts.size() == 3) { const auto it = prefab_to_local.find(LocalId::parse(parts[0])); if (it == prefab_to_local.end()) return false; target = it->second; k = 1; }
    else if (parts.size() != 2) return false;
    Entity* e = doc.find(target);
    if (e == nullptr) return false;
    const std::string& type = parts[k];
    const std::string& field = parts[k + 1];
    auto it = e->components.find(type);
    if (it == e->components.end()) {
        const schema::ReadScope read("scene");
        const schema::Type* st = schema::find_type(type);
        if (st == nullptr) return false;
        it = e->components.emplace(type, override_base(*st)).first;
    }
    if (field.contains('[')) {
        const schema::ReadScope read("scene");
        const auto* st = schema::find_type(type);
        schema::KeyedPath entry;
        std::string error;
        return st != nullptr && schema::keyed_path(*st, field, entry) && schema::set_keyed(it->second, entry, value, scene_ref_codec(), error);
    }
    core::json::Value* slot = walk(it->second, field);
    if (slot == nullptr) return false;
    *slot = value;
    return true;
}

bool expand_prefabs(const Document& doc, const PrefabLoader& load, Document& out, std::vector<Issue>& issues) { return expand_prefabs(doc, load, out, issues, std::function<void(std::size_t, std::size_t)>{}, nullptr); }
bool expand_prefabs(const Document& doc, const PrefabLoader& load, Document& out, std::vector<Issue>& issues, const PrefabCache& reasons) { return expand_prefabs(doc, load, out, issues, std::function<void(std::size_t, std::size_t)>{}, &reasons); }

const Document* PrefabCache::get(const Project& project, std::string_view path) {
    {
        const std::lock_guard lock(mutex_);
        if (const auto it = entries_.find(path); it != entries_.end()) return it->second.doc.get();
    }
    return get(project.resolved_root(), path);
}

const Document* PrefabCache::get(const std::shared_ptr<const platform::ResolvedRoot>& root, std::string_view path) {
    {
        const std::lock_guard lock(mutex_);
        if (const auto it = entries_.find(path); it != entries_.end()) return it->second.doc.get();
    }
    Entry e;
    std::string full;
    if (root == nullptr) e.issue = "no project open";
    else if (!root->inside(path, full, e.issue, platform::FolderItself::Refused, &e.refusal)) {}
    else {
        auto doc = std::make_unique<Document>();
        std::vector<Issue> issues;
        if (doc->load(root, path, issues)) {
            e.assets = document_asset_ids(*doc);
            e.doc = std::move(doc);
        } else {
            const Issue* const why = first_fault(issues);
            e.issue = why == nullptr ? "does not load" : why->text();
        }
    }
    const std::lock_guard lock(mutex_);
    return entries_.try_emplace(std::string(path), std::move(e)).first->second.doc.get();
}

void PrefabCache::read_named(const std::shared_ptr<const platform::ResolvedRoot>& root, const Document& doc) {
    for (const LocalId id : doc.all()) {
        const Entity* e = doc.find(id);
        if (e == nullptr || e->prefab == nullptr) continue;
        {
            const std::lock_guard lock(mutex_);
            if (entries_.contains(e->prefab->path)) continue;  // a cycle ends here
        }
        if (const Document* named = get(root, e->prefab->path)) read_named(root, *named);
    }
}

const Document* PrefabCache::held(std::string_view path) const {
    const std::lock_guard lock(mutex_);
    const auto it = entries_.find(path);
    return it != entries_.end() ? it->second.doc.get() : nullptr;
}

bool PrefabCache::empty() const {
    const std::lock_guard lock(mutex_);
    return entries_.empty();
}

bool PrefabCache::knows(std::string_view path) const {
    const std::lock_guard lock(mutex_);
    return entries_.contains(path);
}

std::map<std::string, FileHashes, std::less<>> PrefabCache::files() const {
    const std::lock_guard lock(mutex_);
    std::map<std::string, FileHashes, std::less<>> out;
    for (const auto& [path, e] : entries_) out.emplace(path, e.doc != nullptr ? e.doc->files() : FileHashes{});
    return out;
}

void PrefabCache::put(std::string_view path, std::unique_ptr<Document> doc) {
    Entry e;
    if (doc != nullptr) e.assets = document_asset_ids(*doc);
    else e.issue = "does not load";
    e.doc = std::move(doc);
    const std::lock_guard lock(mutex_);
    entries_.insert_or_assign(std::string(path), std::move(e));
}

void PrefabCache::take(PrefabCache& from, std::string_view path) {
    const std::scoped_lock lock(mutex_, from.mutex_);
    const auto it = from.entries_.find(path);
    if (it == from.entries_.end()) return;
    entries_.insert_or_assign(it->first, std::move(it->second));
    from.entries_.erase(it);
}

void PrefabCache::take_new(PrefabCache& from) {
    const std::scoped_lock lock(mutex_, from.mutex_);
    entries_.merge(from.entries_);
}

bool PrefabCache::change(std::string_view path, const std::function<void(Document&)>& with) {
    const std::lock_guard lock(mutex_);
    const auto it = entries_.find(path);
    if (it == entries_.end() || it->second.doc == nullptr) return false;
    with(*it->second.doc);
    it->second.assets = document_asset_ids(*it->second.doc);
    return true;
}

std::string PrefabCache::issue(std::string_view path) const {
    const std::lock_guard lock(mutex_);
    const auto it = entries_.find(path);
    return it != entries_.end() ? it->second.issue : std::string();
}

platform::PathRefusal PrefabCache::refusal(std::string_view path) const {
    const std::lock_guard lock(mutex_);
    const auto it = entries_.find(path);
    return it != entries_.end() ? it->second.refusal : platform::PathRefusal::None;
}

std::size_t PrefabCache::drop_unused(const std::set<std::string, std::less<>>& used, std::vector<std::string>& dropped) {
    const std::lock_guard lock(mutex_);
    std::size_t n = 0;
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (used.contains(it->first)) { ++it; continue; }
        dropped.push_back(it->first);
        it = entries_.erase(it);
        ++n;
    }
    return n;
}

void PrefabCache::forget_misses() {
    const std::lock_guard lock(mutex_);
    for (auto it = entries_.begin(); it != entries_.end();) it = it->second.doc == nullptr ? entries_.erase(it) : std::next(it);
}

void PrefabCache::clear() {
    const std::lock_guard lock(mutex_);
    entries_.clear();
}

void PrefabCache::add_assets(std::vector<std::uint64_t>& out) const {
    const std::lock_guard lock(mutex_);
    for (const auto& [path, e] : entries_) out.insert(out.end(), e.assets.begin(), e.assets.end());
}

PrefabLoader project_prefab_loader(const Project& project, PrefabCache& cache) {
    return [&project, &cache](std::string_view path) { return cache.get(project, path); };
}

// What an expansion holds before its first root.
static void begin_expansion(const Document& doc, Document& out) {
    out = Document{};
    out.set_name(doc.name());
    // a prefab and a chunk stand in the space of the world that holds them
    const bool spaced = doc.names_space() || doc.space() != WorldSpace::Local;
    if (spaced && (doc.kind() == DocumentKind::Scene || doc.kind() == DocumentKind::World)) out.set_space(doc.space());
    out.singletons() = doc.singletons();
    // a prefab entity's fresh id is none the document has or had: a field that names a deleted object finds nothing
    for (const LocalId id : doc.all()) out.reserve_id(id);
    if (const LocalId next = doc.next_id(); next.value > 1) out.reserve_id(LocalId{next.value - 1});
}

bool expand_prefabs(const Document& doc, const PrefabLoader& load, Document& out, std::vector<Issue>& issues, const std::function<void(std::size_t, std::size_t)>& step, const PrefabCache* reasons) {
    JAGE_PROFILE_ZONE("scene.expand", "scene");
    begin_expansion(doc, out);
    bool ok = true;
    const std::vector<LocalId> roots = doc.roots();
    std::size_t done = 0;
    std::vector<std::string> stack;
    for (const LocalId r : roots) {
        if (!expand_into(doc, load, out, {}, r, issues, 0, reasons, stack)) ok = false;
        if (step) step(++done, roots.size());
    }
    return ok;
}

PrefabExpansion::PrefabExpansion(const Document& doc, PrefabLoader load, Document& out, std::vector<Issue>& issues, const PrefabCache* reasons)
    : doc_(doc), load_(std::move(load)), out_(out), issues_(issues), reasons_(reasons), next_(doc.roots()), total_(doc.all().size()) {
    begin_expansion(doc, out_);
    std::reverse(next_.begin(), next_.end());
}

bool PrefabExpansion::step() {
    if (next_.empty()) return true;
    const LocalId id = next_.back();
    next_.pop_back();
    const Entity* e = doc_.find(id);
    std::vector<LocalId> children;
    if (!expand_into(doc_, load_, out_, e != nullptr ? e->parent : LocalId{}, id, issues_, 0, reasons_, stack_, &children)) ok_ = false;
    next_.insert(next_.end(), children.rbegin(), children.rend());
    ++done_;
    return next_.empty();
}

bool expand_entity(const Document& doc, LocalId id, const PrefabLoader& load, Document& out, std::vector<Issue>& issues, const PrefabCache* reasons) {
    const Entity* e = doc.find(id);
    if (e == nullptr) return false;
    Document one;
    Entity& n = one.create(e->name, {}, e->id, e->stable);
    n.components = e->components;
    n.component_order = e->component_order;
    if (e->prefab != nullptr) n.prefab = std::make_unique<PrefabInstance>(*e->prefab);
    out = Document{};
    out.set_name(doc.name());
    if (const LocalId next = doc.next_id(); next.value > 1) out.reserve_id(LocalId{next.value - 1});  // a prefab entity's fresh id is none of the document's
    std::vector<std::string> stack;
    return expand_into(one, load, out, {}, id, issues, 0, reasons, stack);
}

std::uint64_t instance_stable_id(std::uint64_t instance_stable_val, std::uint64_t prefab_entity_stable) noexcept {
    return instance_stable(instance_stable_val, prefab_entity_stable);
}

bool unpack_prefab_instance(const Document& doc, LocalId instance, const PrefabLoader& load, bool complete,
                            Document& out, std::vector<Issue>& issues, const PrefabCache* reasons,
                            std::map<std::uint64_t, std::uint64_t>* stable_remap) {
    JAGE_PROFILE_ZONE("scene.unpack", "scene");
    if (stable_remap != nullptr) stable_remap->clear();
    const Entity* e = doc.find(instance);
    if (e == nullptr || e->prefab == nullptr) return false;
    const Document* prefab = load ? load(e->prefab->path) : nullptr;
    if (prefab == nullptr) {
        const std::string why = reasons != nullptr ? reasons->issue(e->prefab->path) : std::string();
        const platform::PathRefusal cls = reasons != nullptr ? reasons->refusal(e->prefab->path) : platform::PathRefusal::None;
        const char* what = cls == platform::PathRefusal::None || cls == platform::PathRefusal::WindowsName ? "prefab not found" : "prefab refused";
        issues.push_back(object_issue(e->stable, Issue{std::string(doc.directory()), e->name, "", "prefab", e->prefab->path, why.empty() ? std::string(what) : std::string(what) + ": " + why}));
        return false;
    }
    const std::size_t issues_before = issues.size();
    // an unknown field goes along with its value, so it stops nothing
    const auto faults = [&] { return std::any_of(issues.begin() + static_cast<std::ptrdiff_t>(issues_before), issues.end(), [](const Issue& i) { return !i.unknown_field; }); };
    out = Document{};
    out.set_name(doc.name());
    for (const LocalId id : doc.all()) out.reserve_id(id);
    if (complete) {
        std::vector<std::string> stack;
        const bool ok = expand_into(doc, load, out, {}, instance, issues, 0, reasons, stack);
        return ok && !faults();
    }
    Entity& n = out.create(e->name, {}, e->id, e->stable);
    n.components = e->components;
    n.component_order = e->component_order;
    std::map<LocalId, LocalId> map;
    std::vector<LocalId> created;
    const std::vector<LocalId> proots = prefab->roots();
    for (std::size_t i = 0; i < proots.size(); ++i) {
        const Entity* pr = prefab->find(proots[i]);
        if (i == 0) {
            map[pr->id] = n.id;
            if (pr->prefab != nullptr) n.prefab = std::make_unique<PrefabInstance>(*pr->prefab);
            for (const auto& [type, value] : pr->components) if (!n.components.contains(type)) n.components[type] = value;
            for (const LocalId c : pr->children) copy_subtree(*prefab, c, out, n.id, map, created, n.stable);
        } else {
            copy_subtree(*prefab, proots[i], out, n.id, map, created, n.stable);
        }
    }
    const auto remap_entity = [&](Entity& target) {
        const schema::ReadScope read("scene");
        for (auto& [type, value] : target.components)
            if (const schema::Type* st = schema::find_type(type)) remap_references(*st, value, map);
        if (target.prefab != nullptr) {
            for (Override& ov : target.prefab->overrides) {
                const std::size_t last = ov.path.rfind('/');
                if (last == std::string::npos) continue;
                const std::size_t prev = last > 0 ? ov.path.rfind('/', last - 1) : std::string::npos;
                const std::string comp = prev == std::string::npos ? ov.path.substr(0, last) : ov.path.substr(prev + 1, last - prev - 1);
                if (const schema::Type* st = schema::find_type(comp)) remap_override_value(*st, ov.path.substr(last + 1), ov.value, map);
            }
        }
    };
    remap_entity(n);
    for (const LocalId id : created) remap_entity(*out.find(id));
    for (const Override& ov : e->prefab->overrides) {
        const std::size_t s1 = ov.path.find('/');
        const std::size_t s2 = s1 != std::string::npos ? ov.path.find('/', s1 + 1) : std::string::npos;
        if (s1 != std::string::npos && s2 == std::string::npos && n.prefab != nullptr && !n.components.contains(ov.path.substr(0, s1))) {
            if (!overlay(out, n.id, ov.path, ov.value, issues)) return false;
        } else if (s1 != std::string::npos && s2 != std::string::npos) {
            const auto it = map.find(LocalId::parse(ov.path.substr(0, s1)));
            Entity* target = it != map.end() ? out.find(it->second) : nullptr;
            const std::string rest = ov.path.substr(s1 + 1);
            const std::string comp = rest.substr(0, rest.find('/'));
            if (target != nullptr && target->prefab != nullptr && !target->components.contains(comp)) {
                if (!overlay(out, target->id, rest, ov.value, issues)) return false;
            } else {
                put_override(doc, *e, out, n.id, map, ov, issues);
            }
        } else {
            put_override(doc, *e, out, n.id, map, ov, issues);
        }
    }
    for (const LocalId c : e->children) copy_subtree_verbatim(doc, c, out, n.id);
    if (faults()) return false;
    if (stable_remap != nullptr) {
        Document before_exp, after_exp;
        for (const LocalId id : doc.all()) before_exp.reserve_id(id);
        std::vector<Issue> tmp_iss;
        std::vector<std::string> stack;
        (void)expand_into(doc, load, before_exp, {}, instance, tmp_iss, 0, reasons, stack);
        (void)expand_prefabs(out, load, after_exp, tmp_iss);
        collect_stable_pairs(before_exp, instance, after_exp, instance, *stable_remap);
    }
    return true;
}

struct PrefabSources::Raw {
    Document flat;
    std::vector<std::unique_ptr<core::json::Value>> files;
    std::map<LocalId, std::vector<const core::json::Value*>> entities;  // the entities of its own files, each with its ancestors

    void add(const core::json::Value& entity, std::vector<const core::json::Value*>& above) {
        if (entity.type() != core::json::Type::Object) return;
        above.push_back(&entity);
        if (const auto* id = entity.find("id"); id != nullptr && id->type() == core::json::Type::String) entities[LocalId::parse(id->as_string())] = above;
        if (const auto* children = entity.find("children"); children != nullptr && children->type() == core::json::Type::Array)
            for (const core::json::Value& child : children->as_array()) add(child, above);
        above.pop_back();
    }
};

PrefabSources::PrefabSources(const Project& project) : project_(project) {}
PrefabSources::~PrefabSources() = default;

PrefabSources::Raw* PrefabSources::read(const std::string& prefab) {
    if (const auto it = raw_.find(prefab); it != raw_.end()) return it->second.get();
    std::unique_ptr<Raw>& slot = raw_[prefab];
    const Document* doc = cache_.get(project_, prefab);
    if (doc == nullptr) return nullptr;
    auto raw = std::make_unique<Raw>();
    std::vector<Issue> ignored;
    std::vector<std::string> stack{prefab};
    (void)flatten_prefab(*doc, project_prefab_loader(project_, cache_), raw->flat, ignored, 1, nullptr, stack);
    for (const LocalId id : doc->roots()) {
        std::string full, text, error;
        auto file = std::make_unique<core::json::Value>();
        core::json::ParseError parse;
        if (!project_.resolved_root()->inside(prefab + "/objects/" + id.str() + ".json", full, error) || !platform::read_text(full, text) ||
            !core::json::parse(platform::without_utf8_bom(text), *file, parse)) return nullptr;
        std::vector<const core::json::Value*> above;
        raw->add(*file, above);
        raw->files.push_back(std::move(file));
    }
    slot = std::move(raw);
    return slot.get();
}

bool PrefabSources::visit(std::string_view prefab, LocalId target, const std::function<bool(const PrefabSource&)>& fn) { return visit(std::string(prefab), target, fn, 0); }

bool PrefabSources::visit(const std::string& prefab, LocalId target, const std::function<bool(const PrefabSource&)>& fn, int depth) {
    const Raw* const raw = depth > 16 ? nullptr : read(prefab);
    if (raw == nullptr) return false;
    if (!target.valid()) {
        const std::vector<LocalId> roots = raw->flat.roots();
        if (roots.empty()) return false;
        target = roots.front();
    }
    // the children on the way from the nearest entity of the prefab's own files, an instance when there are any, down to the target
    std::vector<std::size_t> way;
    LocalId own = target;
    while (!raw->entities.contains(own)) {
        const Entity* const e = raw->flat.find(own);
        const Entity* const above = e != nullptr ? raw->flat.find(e->parent) : nullptr;
        if (above == nullptr) return false;
        way.push_back(static_cast<std::size_t>(std::find(above->children.begin(), above->children.end(), own) - above->children.begin()));
        own = above->id;
    }
    const std::vector<const core::json::Value*>& chain = raw->entities.at(own);
    const core::json::Value* const instance = chain.back()->find("prefab");
    const core::json::Value* const path = instance != nullptr && instance->type() == core::json::Type::Object ? instance->find("path") : nullptr;
    const std::string inner = path != nullptr && path->type() == core::json::Type::String ? path->as_string() : std::string();
    PrefabSource source;
    if (const auto* ov = inner.empty() ? nullptr : instance->find("overrides"); ov != nullptr && ov->type() == core::json::Type::Object) source.overrides = ov;
    if (way.empty()) {
        source.entities = chain;
        return fn(source) || inner.empty() || visit(inner, {}, fn, depth + 1);
    }
    // an instance holds the children of its prefab's first root, then the other roots
    const Raw* const nested = inner.empty() ? nullptr : read(inner);
    if (nested == nullptr) return false;
    const std::vector<LocalId> roots = nested->flat.roots();
    if (roots.empty()) return false;
    LocalId at;
    for (auto step = way.rbegin(); step != way.rend(); ++step) {
        const bool first = step == way.rbegin();
        const std::vector<LocalId>& children = nested->flat.find(first ? roots.front() : at)->children;
        if (*step < children.size()) at = children[*step];
        else if (first && *step - children.size() + 1 < roots.size()) at = roots[*step - children.size() + 1];
        else return false;
    }
    source.prefix = at.str() + "/";
    return fn(source) || visit(inner, at, fn, depth + 1);
}

}  // namespace jage::scene
