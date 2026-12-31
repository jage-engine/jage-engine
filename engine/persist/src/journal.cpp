// The override journal per chunk, its edits on stable ids, and the chunk swap of a content patch (manual 33).
#include "jage/persist/journal.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/net/crypto.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/migrate.hpp"
#include "jage/schema/schema.hpp"

namespace jage::persist {
namespace {

using core::json::Value;

void put_varint(std::string& s, std::uint64_t v) {
    while (v >= 0x80) { s.push_back(static_cast<char>((v & 0x7F) | 0x80)); v >>= 7; }
    s.push_back(static_cast<char>(v));
}
bool get_varint(std::string_view b, std::size_t& at, std::uint64_t& v) {
    v = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        if (at >= b.size()) return false;
        const auto c = static_cast<std::uint8_t>(b[at++]);
        v |= static_cast<std::uint64_t>(c & 0x7F) << shift;
        if ((c & 0x80) == 0) return true;
    }
    return false;
}
void put_text(std::string& s, std::string_view t) { put_varint(s, t.size()); s += t; }
bool get_text(std::string_view b, std::size_t& at, std::string& out) {
    std::uint64_t n = 0;
    if (!get_varint(b, at, n) || n > b.size() - at) return false;
    out.assign(b.substr(at, static_cast<std::size_t>(n)));
    at += static_cast<std::size_t>(n);
    return true;
}

// A streamed chunk's name is <world>/<key>: its slash is ':' in the store, so no chunk's prefix holds another's keys.
std::string journal_prefix(std::string_view chunk) {
    std::string p = "journal/";
    for (const char c : chunk) p += c == '/' ? ':' : c;
    return p + "/";
}

std::string seq_key(std::string_view chunk, std::uint64_t seq) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(seq));
    return journal_prefix(chunk) + buf;
}

// "a.b[2].c" into ("a", -1), ("b", 2), ("c", -1)
bool split_path(std::string_view path, std::vector<std::pair<std::string, int>>& out) {
    while (!path.empty()) {
        const std::size_t dot = path.find('.');
        std::string_view part = path.substr(0, dot);
        int index = -1;
        if (const std::size_t br = part.find('['); br != std::string_view::npos) {
            if (part.back() != ']') return false;
            index = std::atoi(std::string(part.substr(br + 1, part.size() - br - 2)).c_str());
            if (index < 0) return false;
            part = part.substr(0, br);
        }
        if (part.empty()) return false;
        out.emplace_back(std::string(part), index);
        path = dot == std::string_view::npos ? std::string_view() : path.substr(dot + 1);
    }
    return true;
}

Value* walk(Value& root, const std::vector<std::pair<std::string, int>>& path) {
    Value* v = &root;
    for (const auto& [name, index] : path) {
        v = v->find(name);
        if (v == nullptr) return nullptr;
        if (index >= 0) {
            if (v->type() != core::json::Type::Array || static_cast<std::size_t>(index) >= v->as_array().size()) return nullptr;
            v = &v->as_array()[static_cast<std::size_t>(index)];
        }
    }
    return v;
}

bool json_equal(const Value& a, const Value& b) {
    return core::json::write_line(a) == core::json::write_line(b);
}

bool has_version_key(const Value& v, int depth = 0) {
    if (depth > 16) return false;
    if (v.type() == core::json::Type::Object) {
        for (const auto& [k, x] : v.as_object()) {
            if (k == "$v" || has_version_key(x, depth + 1)) return true;
        }
    } else if (v.type() == core::json::Type::Array) {
        for (const Value& x : v.as_array()) {
            if (has_version_key(x, depth + 1)) return true;
        }
    }
    return false;
}

Value build_path_object(const std::vector<std::pair<std::string, int>>& path, const Value& leaf, std::size_t idx = 0) {
    const auto& [name, arr_index] = path[idx];
    Value child = idx + 1 < path.size() ? build_path_object(path, leaf, idx + 1) : leaf;
    if (arr_index >= 0) {
        core::json::Array a(static_cast<std::size_t>(arr_index) + 1u, child);
        child = Value(std::move(a));
    }
    return Value(core::json::Object{{name, std::move(child)}});
}

Value probe_value(const Value& leaf, int depth = 0) {
    using core::json::Type;
    if (depth > 16) return leaf;
    switch (leaf.type()) {
        case Type::Null: return Value(true);
        case Type::Bool: return Value(!leaf.as_bool());
        case Type::Int: return Value(leaf.as_int() == 0 ? std::int64_t{1} : std::int64_t{0});
        case Type::Double: return Value(leaf.as_double() == 0.0 ? 1.0 : 0.0);
        case Type::String: return Value(leaf.as_string().empty() ? std::string("__probe__") : (leaf.as_string() + "_"));
        case Type::Array: {
            core::json::Array a;
            if (leaf.as_array().empty()) {
                a.emplace_back(std::int64_t{1});
            } else {
                a.reserve(leaf.as_array().size());
                for (const Value& x : leaf.as_array()) a.push_back(probe_value(x, depth + 1));
            }
            return Value(std::move(a));
        }
        case Type::Object: {
            core::json::Object o;
            if (leaf.as_object().empty()) {
                o.emplace_back("__probe__", Value(std::int64_t{1}));
            } else {
                o.reserve(leaf.as_object().size());
                for (const auto& [k, x] : leaf.as_object()) o.emplace_back(k, k == "$v" ? x : probe_value(x, depth + 1));
            }
            return Value(std::move(o));
        }
    }
    return leaf;
}

bool apply_migrated_diff(Value& dst, const Value& migrated, const Value& base, const Value& probe, bool nested_merge) {
    if (dst.type() != core::json::Type::Object || migrated.type() != core::json::Type::Object) return false;
    bool wrote = false;
    for (const auto& [k, mv] : migrated.as_object()) {
        if (k == "$v") continue;
        Value* cur = dst.find(k);
        if (cur == nullptr) continue;  // dropped or unknown field: not in the target schema
        const Value* b = base.type() == core::json::Type::Object ? base.find(k) : nullptr;
        const Value* pr = probe.type() == core::json::Type::Object ? probe.find(k) : nullptr;
        const bool changed = b == nullptr || !json_equal(mv, *b) || (pr != nullptr && !json_equal(*pr, *b));
        if (!changed) continue;
        if (nested_merge && cur->type() == core::json::Type::Object && mv.type() == core::json::Type::Object) {
            const Value empty_obj = core::json::Object{};
            if (apply_migrated_diff(*cur, mv, b != nullptr ? *b : empty_obj, pr != nullptr ? *pr : empty_obj, true)) wrote = true;
        } else if (cur->type() == core::json::Type::Array && mv.type() == core::json::Type::Array &&
                   b != nullptr && b->type() == core::json::Type::Array &&
                   cur->as_array().size() == mv.as_array().size() && b->as_array().size() == mv.as_array().size()) {
            const auto& ma = mv.as_array();
            const auto& ba = b->as_array();
            const auto* pa = (pr != nullptr && pr->type() == core::json::Type::Array && pr->as_array().size() == ma.size())
                                 ? &pr->as_array()
                                 : nullptr;
            for (std::size_t i = 0; i < ma.size(); ++i) {
                if (!json_equal(ma[i], ba[i]) || (pa != nullptr && !json_equal((*pa)[i], ba[i]))) {
                    cur->as_array()[i] = ma[i];
                    wrote = true;
                }
            }
        } else {
            *cur = mv;
            wrote = true;
        }
    }
    return wrote;
}

const schema::Type* resolve_owner_type(const schema::Type& root, const std::vector<std::pair<std::string, int>>& path, std::size_t prefix_len) {
    const schema::Type* cur = &root;
    for (std::size_t i = 0; i < prefix_len; ++i) {
        const auto f = std::find_if(cur->fields.begin(), cur->fields.end(), [&](const schema::Field& x) { return x.name == path[i].first; });
        if (f == cur->fields.end()) return nullptr;
        const schema::Kind elem_kind = f->kind == schema::Kind::Buffer ? f->element : f->kind;
        if (elem_kind != schema::Kind::Struct) return nullptr;
        cur = schema::find_type(f->type);
        if (cur == nullptr) return nullptr;
    }
    return cur;
}

bool migrate_struct_field(const schema::Type& type, Value& dst, const std::vector<std::pair<std::string, int>>& rel_path,
                          const Value& leaf_value, std::uint32_t from_version, std::string_view full_field,
                          std::string_view comp_name, std::string& error) {
    if (from_version > type.version) {
        error = std::string(type.name) + ": written by a newer version (" + std::to_string(from_version) + " > " + std::to_string(type.version) + ")";
        return false;
    }
    if (from_version == 0 || from_version == type.version) {
        Value* slot = walk(dst, rel_path);
        if (slot == nullptr) { error = std::string(comp_name) + " has no field " + std::string(full_field); return false; }
        *slot = leaf_value;
        return true;
    }
    Value patch = build_path_object(rel_path, leaf_value);
    std::string why;
    if (!schema::migrate_fields(type, patch, from_version, why)) {
        error = std::string(type.name) + ": " + why;
        return false;
    }
    const bool has_index = std::any_of(rel_path.begin(), rel_path.end(), [](const auto& p) { return p.second >= 0; });
    if (has_index) {
        Value* migrated_cell = walk(patch, rel_path);
        Value* current_cell = walk(dst, rel_path);
        if (migrated_cell == nullptr || current_cell == nullptr) {
            error = std::string(comp_name) + " has no field " + std::string(full_field);
            return false;
        }
        *current_cell = *migrated_cell;
        return true;
    }
    Value empty_base = core::json::Object{};
    Value probe = build_path_object(rel_path, probe_value(leaf_value));
    std::string ignore;
    (void)schema::migrate_fields(type, empty_base, from_version, ignore);
    (void)schema::migrate_fields(type, probe, from_version, ignore);
    if (!apply_migrated_diff(dst, patch, empty_base, probe, rel_path.size() > 1)) {
        error = std::string(comp_name) + " has no field " + std::string(full_field);
        return false;
    }
    return true;
}

std::string dotted_path(const std::vector<std::pair<std::string, int>>& path) {
    std::string out;
    for (const auto& [name, idx] : path) {
        if (!out.empty()) out += '.';
        out += name;
        if (idx >= 0) {
            out += '.';
            out += std::to_string(idx);
        }
    }
    return out;
}

bool write_component(ecs::World& w, ecs::Entity e, const schema::Type& t, const Value& json, std::string& error) {
    if (!w.has(e, t.hash) && !w.add(e, t.hash)) { error = std::string(t.name) + ": the object cannot take it"; return false; }
    std::vector<schema::Issue> issues;
    // a stored edit without "$v" stays readable as this build's version
    Value stamped = json;
    (void)schema::stamp_version(t, stamped, schema::Unstamped::Current);
    if (!schema::from_json(t, stamped, w.get(e, t.hash), issues)) { error = std::string(t.name) + ": " + (issues.empty() ? std::string("does not read") : issues.front().field + " " + issues.front().message); return false; }
    return true;
}

// A stored component that names no version is of the one it had in the builds that named none.
void name_older(std::string_view name, Value& v) {
    const schema::Type* t = schema::find_type(name);
    if (t == nullptr || v.type() != core::json::Type::Object || v.find("$v") != nullptr) return;
    if (const std::uint32_t then = scene::unnamed_version(*t); then < t->version) v.set("$v", Value(static_cast<std::int64_t>(then)));
}
void name_older(Edit& e) {
    if (e.kind == EditKind::Set && e.field.empty()) return name_older(e.component, e.value);
    Value* const all = e.kind == EditKind::Spawn ? e.value.find("components") : nullptr;
    if (all != nullptr && all->type() == core::json::Type::Object) for (auto& [name, v] : all->as_object()) name_older(name, v);
}

}  // namespace

std::string_view edit_kind_name(EditKind k) noexcept {
    switch (k) {
        case EditKind::Set: return "set";
        case EditKind::Remove: return "remove";
        case EditKind::Destroy: return "destroy";
        case EditKind::Spawn: return "spawn";
        case EditKind::Enable: return "enable";
    }
    return "set";
}

void stamp_edit(Edit& e) {
    if (e.kind == EditKind::Set) {
        const schema::Type* t = schema::find_type(e.component);
        if (t == nullptr || !t->is_component) return;
        if (e.field.empty()) {
            (void)schema::stamp_version(*t, e.value, schema::Unstamped::Stored);
        } else {
            if (e.component_version == 0) e.component_version = t->version;
            std::vector<std::pair<std::string, int>> path;
            if (split_path(e.field, path) && !path.empty()) {
                if (path.size() > 1 && e.field_version == 0) {
                    if (const schema::Type* owner = resolve_owner_type(*t, path, path.size() - 1)) e.field_version = owner->version;
                }
                (void)schema::stamp_field_version(*t, dotted_path(path), e.value, schema::Unstamped::Stored);
            }
        }
    } else if (e.kind == EditKind::Spawn) {
        Value* cs = e.value.find("components");
        if (cs == nullptr || cs->type() != core::json::Type::Object) return;
        for (auto& [name, val] : cs->as_object()) {
            const schema::Type* t = schema::find_type(name);
            if (t != nullptr && t->is_component) (void)schema::stamp_version(*t, val, schema::Unstamped::Stored);
        }
    }
}

bool parse_edit_kind(std::string_view text, EditKind& out) noexcept {
    for (const EditKind k : {EditKind::Set, EditKind::Remove, EditKind::Destroy, EditKind::Spawn, EditKind::Enable})
        if (edit_kind_name(k) == text) { out = k; return true; }
    return false;
}

std::string encode_edit(const Edit& e) {
    std::string s;
    const bool versioned = e.component_version != 0 || e.field_version != 0;
    s.push_back(versioned ? 2 : 1);
    s.push_back(static_cast<char>(e.kind));
    put_varint(s, e.sequence);
    for (int i = 0; i < 8; ++i) s.push_back(static_cast<char>(e.stable >> (8 * i)));
    put_varint(s, static_cast<std::uint64_t>(e.utc));
    put_text(s, e.component);
    put_text(s, e.field);
    put_text(s, e.author);
    put_text(s, e.value.is_null() ? std::string() : core::json::write(e.value));
    if (versioned) {
        put_varint(s, e.component_version);
        put_varint(s, e.field_version);
    }
    return s;
}

bool decode_edit(std::string_view b, Edit& out, std::string& error) {
    out = Edit{};
    error = "the edit does not decode";
    if (b.size() < 11 || (b[0] != 1 && b[0] != 2)) return false;
    const int fmt = static_cast<int>(static_cast<std::uint8_t>(b[0]));
    out.kind = static_cast<EditKind>(static_cast<std::uint8_t>(b[1]));
    if (out.kind < EditKind::Set || out.kind > EditKind::Enable) return false;
    std::size_t at = 2;
    std::uint64_t utc = 0;
    if (!get_varint(b, at, out.sequence) || at + 8 > b.size()) return false;
    for (int i = 7; i >= 0; --i) out.stable = (out.stable << 8) | static_cast<std::uint8_t>(b[at + static_cast<std::size_t>(i)]);
    at += 8;
    std::string value;
    if (!get_varint(b, at, utc) || !get_text(b, at, out.component) || !get_text(b, at, out.field) || !get_text(b, at, out.author) || !get_text(b, at, value)) return false;
    if (fmt == 2) {
        std::uint64_t cv = 0, fv = 0;
        if (!get_varint(b, at, cv) || cv > std::numeric_limits<std::uint32_t>::max()) return false;
        out.component_version = static_cast<std::uint32_t>(cv);
        if (at < b.size()) {
            if (!get_varint(b, at, fv) || fv > std::numeric_limits<std::uint32_t>::max()) return false;
            out.field_version = static_cast<std::uint32_t>(fv);
        }
    }
    if (at != b.size()) return false;
    out.utc = static_cast<std::int64_t>(utc);
    if (!value.empty()) {
        core::json::ParseError pe;
        if (!core::json::parse(value, out.value, pe)) return false;
    }
    error.clear();
    return true;
}

Value edit_json(const Edit& e) {
    core::json::Object o;
    o.emplace_back("chunk", Value(e.chunk));
    o.emplace_back("sequence", Value(static_cast<std::int64_t>(e.sequence)));
    o.emplace_back("stable", Value(std::to_string(e.stable)));
    o.emplace_back("kind", Value(edit_kind_name(e.kind)));
    if (!e.component.empty()) o.emplace_back("component", Value(e.component));
    if (!e.field.empty()) o.emplace_back("field", Value(e.field));
    if (e.component_version != 0) o.emplace_back("component_version", Value(static_cast<std::int64_t>(e.component_version)));
    if (e.field_version != 0) o.emplace_back("field_version", Value(static_cast<std::int64_t>(e.field_version)));
    if (!e.value.is_null()) o.emplace_back("value", e.value);
    if (!e.author.empty()) o.emplace_back("author", Value(e.author));
    o.emplace_back("utc", Value(e.utc));
    return Value(std::move(o));
}

bool parse_edit(const Value& v, Edit& out, std::string& error) {
    out = Edit{};
    if (v.type() != core::json::Type::Object) { error = "an edit is a JSON object"; return false; }
    const Value* chunk = v.find("chunk");
    const Value* kind = v.find("kind");
    // a scene document, or a streamed world's chunk <world>/<key>
    const std::string_view cn = chunk != nullptr ? std::string_view(chunk->as_string()) : std::string_view();
    if (cn.empty() || cn.front() == '/' || cn.back() == '/' || std::count(cn.begin(), cn.end(), '/') > 1) { error = "an edit names its chunk: a scene, or <world>/<key>"; return false; }
    out.chunk = chunk->as_string();
    if (kind == nullptr || !parse_edit_kind(kind->as_string(), out.kind)) { error = "an edit's kind is set, remove, destroy, spawn or enable"; return false; }
    if (const Value* s = v.find("stable")) {
        const std::string t = s->type() == core::json::Type::String ? s->as_string() : std::to_string(s->as_int());
        char* end = nullptr;
        out.stable = std::strtoull(t.c_str(), &end, 10);
        if (end == nullptr || *end != 0) { error = "the stable id is a decimal number"; return false; }
    }
    if (const Value* c = v.find("component")) out.component = c->as_string();
    if (const Value* f = v.find("field")) out.field = f->as_string();
    if (const Value* cv = v.find("component_version")) {
        if (!cv->is_number() || cv->as_int() < 0 || cv->as_int() > std::numeric_limits<std::uint32_t>::max()) {
            error = "the component version is a non-negative integer";
            return false;
        }
        out.component_version = static_cast<std::uint32_t>(cv->as_int());
    }
    if (const Value* fv = v.find("field_version")) {
        if (!fv->is_number() || fv->as_int() < 0 || fv->as_int() > std::numeric_limits<std::uint32_t>::max()) {
            error = "the field version is a non-negative integer";
            return false;
        }
        out.field_version = static_cast<std::uint32_t>(fv->as_int());
    }
    if (const Value* x = v.find("value")) out.value = *x;
    if (const Value* a = v.find("author")) out.author = a->as_string();
    if ((out.kind == EditKind::Set || out.kind == EditKind::Remove) && schema::find_type(out.component) == nullptr) { error = "no component " + out.component; return false; }
    if (out.kind != EditKind::Spawn && out.stable == 0) { error = "the edit names the object's stable id"; return false; }
    if (out.kind == EditKind::Set && out.value.is_null()) { error = "a set needs a value"; return false; }
    if (out.kind == EditKind::Enable && out.value.type() != core::json::Type::Bool) { error = "enable takes true or false"; return false; }
    if (out.kind == EditKind::Spawn && (out.value.find("components") == nullptr || out.value.find("components")->type() != core::json::Type::Object)) { error = "a spawn's value holds its components"; return false; }
    return true;
}

namespace {
bool same_pose(const scene::Transform& a, const scene::Transform& b) noexcept {
    return std::memcmp(&a.position, &b.position, sizeof a.position) == 0 && std::memcmp(&a.rotation, &b.rotation, sizeof a.rotation) == 0;
}

// The frame a world is authored in, wherever its origin is now.
scene::SceneOrigin authored_origin(const scene::SceneOrigin& origin) noexcept {
    scene::SceneOrigin authored = origin;
    if (origin.space == scene::WorldSpace::Flat) authored.ecef = {};
    else if (scene::authored_frame(origin.space, origin.frame_ecef)) authored.ecef = origin.frame_ecef;
    return authored;
}

// A root's Transform as its author sees it; false where it reads as it stands.
bool as_authored(const ecs::World& w, ecs::Entity e, scene::Transform& shown) noexcept {
    const scene::SceneOrigin* origin = scene::find_scene_origin(w);
    scene::WorldPosition at;
    if (origin == nullptr || w.has<ecs::Parent>(e) || !w.has<scene::Transform>(e) || !scene::root_place(w, e, at)) return false;
    const scene::SceneOrigin authored = authored_origin(*origin);
    shown = *w.get_read<scene::Transform>(e);
    shown.position = scene::to_local(authored, at.ecef);
    shown.rotation = scene::to_local_rotation(authored, at);
    return true;
}

// A component as an edit leaves it. A root's Transform is edited in the frame the world is authored in, wherever its origin is now, and
// moves the WorldPosition, whose doubles win over it.
bool write_edited(ecs::World& w, ecs::Entity e, const schema::Type& t, const Value& json, std::string& error) {
    if (t.hash != ecs::type_id<scene::Transform>() || w.has<ecs::Parent>(e)) return write_component(w, e, t, json, error);
    const scene::SceneOrigin* origin = scene::find_scene_origin(w);
    scene::WorldPosition at;
    if (origin == nullptr && !w.has<scene::WorldPosition>(e)) return write_component(w, e, t, json, error);
    const scene::Transform before = w.has<scene::Transform>(e) ? *w.get_read<scene::Transform>(e) : scene::Transform{};
    if (origin == nullptr || !w.has<scene::Transform>(e) || !scene::root_place(w, e, at)) {
        if (!write_component(w, e, t, json, error)) return false;
        if (origin != nullptr) { scene::place_authored(w, e); return true; }
        const scene::Transform after = *w.get_read<scene::Transform>(e);
        if (same_pose(before, after) || scene::follow_transform(w, e)) return true;
    } else {
        const scene::SceneOrigin authored = authored_origin(*origin);
        scene::Transform shown;
        (void)as_authored(w, e, shown);
        *w.get<scene::Transform>(e) = shown;
        if (!write_component(w, e, t, json, error)) { *w.get<scene::Transform>(e) = before; return false; }
        scene::Transform& after = *w.get<scene::Transform>(e);
        const bool moved = std::memcmp(&shown.position, &after.position, sizeof after.position) != 0;
        if (!moved && same_pose(shown, after)) {
            after.position = before.position;
            after.rotation = before.rotation;
            return true;
        }
        const schema::Quat faces = after.rotation;
        if (moved) at.ecef = scene::to_world(authored, after.position);
        at.rotation = scene::to_world_rotation(authored, at.ecef, faces);
        (void)scene::place_root(w, e, at);
        return true;
    }
    *w.get<scene::Transform>(e) = before;
    error = "the object stands by its WorldPosition in a Geodetic world: a Transform names no place there, edit WorldPosition";
    return false;
}
}  // namespace

bool apply_edit(ecs::World& w, const Edit& e, std::string& error) {
    JAGE_PROFILE_ZONE("persist.edit.apply", "persist");
    if (e.kind == EditKind::Spawn) {
        if (ecs::find_stable(w, e.stable).valid()) return true;  // replayed onto a chunk that already holds it
        const ecs::Entity n = w.create<ecs::StableId>();
        w.get<ecs::StableId>(n)->value = e.stable;
        for (const auto& [name, json] : e.value.find("components")->as_object()) {
            const schema::Type* t = schema::find_type(name);
            if (t == nullptr || !t->is_component) { w.destroy(n); error = "no component " + name; return false; }
            if (!write_component(w, n, *t, json, error)) { w.destroy(n); return false; }
        }
        scene::place_authored(w, n);
        return true;
    }
    const ecs::Entity target = ecs::find_stable(w, e.stable);
    if (!w.alive(target)) { error = "no object with stable id " + std::to_string(e.stable) + " in chunk " + e.chunk; return false; }
    switch (e.kind) {
        case EditKind::Destroy: w.destroy(target); return true;
        case EditKind::Enable: w.set_enabled(target, e.value.as_bool()); return true;
        case EditKind::Remove: {
            const schema::Type* t = schema::find_type(e.component);
            if (t == nullptr) { error = "no component " + e.component; return false; }
            w.remove(target, t->hash);
            return true;
        }
        default: break;
    }
    const schema::Type* t = schema::find_type(e.component);
    if (t == nullptr || !t->is_component) { error = "no component " + e.component; return false; }
    if (e.field.empty()) return write_edited(w, target, *t, e.value, error);
    if (!w.has(target, t->hash)) { error = "the object has no " + e.component; return false; }
    scene::Transform shown;
    const bool in_frame = t->hash == ecs::type_id<scene::Transform>() && as_authored(w, target, shown);
    Value now = schema::to_json(*t, in_frame ? static_cast<const void*>(&shown) : w.get_read(target, t->hash));
    std::vector<std::pair<std::string, int>> path;
    if (!split_path(e.field, path) || path.empty()) { error = e.component + " has no field " + e.field; return false; }
    if (e.component_version > t->version) {
        error = std::string(t->name) + ": written by a newer version (" + std::to_string(e.component_version) + " > " + std::to_string(t->version) + ")";
        return false;
    }
    if (path.size() > 1) {
        const std::vector<std::pair<std::string, int>> prefix(path.begin(), path.end() - 1);
        const schema::Type* owner_type = resolve_owner_type(*t, path, path.size() - 1);
        Value* owner_slot = owner_type != nullptr ? walk(now, prefix) : nullptr;
        if (owner_type != nullptr && e.field_version > owner_type->version) {
            error = std::string(owner_type->name) + ": written by a newer version (" + std::to_string(e.field_version) + " > " + std::to_string(owner_type->version) + ")";
            return false;
        }
        if (owner_type != nullptr && owner_slot != nullptr && e.field_version > 0 && e.field_version < owner_type->version) {
            Value sub = *owner_slot;
            const std::vector<std::pair<std::string, int>> leaf_path{path.back()};
            if (!migrate_struct_field(*owner_type, sub, leaf_path, e.value, e.field_version, e.field, e.component, error)) return false;
            if (e.component_version > 0 && e.component_version < t->version) {
                Value comp_patch = build_path_object(prefix, sub);
                std::string why;
                if (!schema::migrate_fields(*t, comp_patch, e.component_version, why)) {
                    error = std::string(t->name) + ": " + why;
                    return false;
                }
                if (Value* migrated_owner = walk(comp_patch, prefix); migrated_owner != nullptr) {
                    *owner_slot = *migrated_owner;
                    return write_edited(w, target, *t, now, error);
                }
                Value empty_base = core::json::Object{};
                Value probe = build_path_object(prefix, probe_value(sub));
                std::string ignore;
                (void)schema::migrate_fields(*t, empty_base, e.component_version, ignore);
                (void)schema::migrate_fields(*t, probe, e.component_version, ignore);
                if (!apply_migrated_diff(now, comp_patch, empty_base, probe, false)) {
                    error = e.component + " has no field " + e.field;
                    return false;
                }
                return write_edited(w, target, *t, now, error);
            }
            *owner_slot = std::move(sub);
            return write_edited(w, target, *t, now, error);
        }
    }
    if (!migrate_struct_field(*t, now, path, e.value, e.component_version, e.field, e.component, error)) return false;
    return write_edited(w, target, *t, now, error);
}

std::uint64_t Journal::sequence(std::string_view chunk) const {
    if (const auto it = heads_.find(chunk); it != heads_.end()) return it->second;
    const std::vector<std::string> keys = store_.keys(journal_prefix(chunk));
    const std::uint64_t head = keys.empty() ? 0 : std::strtoull(keys.back().substr(keys.back().rfind('/') + 1).c_str(), nullptr, 16);
    heads_.emplace(std::string(chunk), head);
    return head;
}

bool Journal::deferred() const noexcept { return store_.has_writer(); }

bool Journal::append(Edit& e, std::string& error, Appended done) {
    JAGE_PROFILE_ZONE("persist.edit.append", "persist");
    e.sequence = sequence(e.chunk) + 1;
    if (e.utc == 0) e.utc = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    if (!store_.has_writer()) {
        if (!store_.put(seq_key(e.chunk, e.sequence), encode_edit(e), error)) return false;
    } else if (!store_.is_open()) {
        error = "the store is not open";
        return false;
    } else {
        KvBatch b;
        b.put(seq_key(e.chunk, e.sequence), encode_edit(e));
        KvDone written;
        if (done) written = [done = std::move(done), copy = e](bool ok, const std::string& why) { done(ok, copy, why); };
        (void)store_.submit(b, std::move(written));
    }
    heads_.insert_or_assign(e.chunk, e.sequence);
    return true;
}

bool Journal::retract(const Edit& e, std::string& error) {
    if (!store_.has_writer()) {
        if (!store_.erase(seq_key(e.chunk, e.sequence), error)) return false;
    } else {
        KvBatch b;
        b.erase(seq_key(e.chunk, e.sequence));
        (void)store_.submit(b, {});
    }
    heads_.erase(e.chunk);
    return true;
}

std::vector<Edit> Journal::edits(std::string_view chunk, std::uint64_t after) const {
    std::vector<Edit> out;
    store_.scan(journal_prefix(chunk), [&](const std::string&, const std::string& value) {
        Edit e;
        std::string error;
        if (decode_edit(value, e, error) && e.sequence > after) {
            e.chunk = std::string(chunk);
            name_older(e);
            out.push_back(std::move(e));
        }
    });
    return out;
}

std::vector<std::string> Journal::chunks() const {
    std::vector<std::string> out;
    for (const std::string& k : store_.keys("journal/")) {
        std::string c = k.substr(8, k.rfind('/') - 8);
        std::replace(c.begin(), c.end(), ':', '/');
        if (out.empty() || out.back() != c) out.push_back(c);
    }
    return out;
}

std::uint64_t Journal::bytes(std::string_view chunk) const {
    std::uint64_t n = 0;
    store_.scan(journal_prefix(chunk), [&](const std::string&, const std::string& v) { n += v.size(); });
    return n;
}

std::string document_hash(std::string_view directory, const platform::ResolvedRoot* root) { return scene::directory_digest(directory, root).hex(); }

LiveWorld::LiveWorld(ecs::World& world, scene::Project project, KvStore* store)
    : world_(world), project_(std::move(project)), scenes_(std::make_unique<scene::SceneManager>(world_, project_)) {
    if (store != nullptr) journal_ = std::make_unique<Journal>(*store);
}

LiveWorld::~LiveWorld() = default;

const ChunkState* LiveWorld::chunk(std::string_view name) const noexcept JAGE_LIFETIMEBOUND {
    for (const ChunkState& c : chunks_) if (c.name == name) return &c;
    return nullptr;
}

std::string_view LiveWorld::document_of(ecs::Entity e) const noexcept {
    if (!world_.alive(e)) return {};
    const scene::SceneOwner* owner = world_.get_read<scene::SceneOwner>(e);
    const ecs::StableId* stable = world_.get_read<ecs::StableId>(e);
    if (owner == nullptr || stable == nullptr || stable->value == 0 || (owner->scene & scene::kChunkOwnerBase) != 0) return {};
    for (const ChunkState& c : chunks_)
        if (c.handle.valid() && c.handle.id == owner->scene && std::binary_search(c.loaded_stables.begin(), c.loaded_stables.end(), stable->value)) return c.name;
    return {};
}

bool LiveWorld::apply(const Edit& e, std::string& error) {
    if (e.kind != EditKind::Spawn && promote && !ecs::find_stable(world_, e.stable).valid()) {
        std::string why;
        (void)promote(e, why);
    }
    if (!apply_edit(world_, e, error)) return false;
    if (e.kind == EditKind::Spawn && spawned) spawned(e, ecs::find_stable(world_, e.stable));
    return true;
}

bool LiveWorld::apply_journal(ChunkState& c, std::string& error, std::uint64_t after) {
    if (!journal_) return true;
    for (const Edit& e : journal_->edits(c.name, after)) {
        std::string why;
        // an edit whose object a patch removed stays in the journal and is reported, the rest still apply
        if (!apply(e, why)) error += (error.empty() ? "" : "; ") + std::string("edit ") + std::to_string(e.sequence) + ": " + why;
        c.sequence = e.sequence;
    }
    return true;
}

bool LiveWorld::activated(std::string_view name, std::uint64_t after, std::string& issues) {
    JAGE_PROFILE_ZONE("persist.chunk.activate", "persist");
    ChunkState* c = nullptr;
    for (ChunkState& s : chunks_) if (s.name == name) c = &s;
    if (c == nullptr) {
        chunks_.push_back(ChunkState{});
        c = &chunks_.back();
        c->name = std::string(name);
    }
    c->sequence = after;
    return apply_journal(*c, issues, after);
}

bool LiveWorld::unload(std::string_view name, std::string& error) {
    JAGE_PROFILE_ZONE("persist.chunk.unload", "persist");
    const auto it = std::find_if(chunks_.begin(), chunks_.end(), [&](const ChunkState& s) { return s.name == name; });
    if (it == chunks_.end()) { error = "chunk " + std::string(name) + " is not loaded"; return false; }
    if (it->handle.valid()) {
        scenes_->wait_all();
        (void)scenes_->unload(it->handle);
    }
    chunks_.erase(it);
    return true;
}

bool LiveWorld::load(std::string_view name, std::string& error) {
    JAGE_PROFILE_ZONE("persist.chunk.load", "persist");
    if (chunk(name) != nullptr) return true;
    const scene::DocumentEntry* entry = nullptr;
    for (const scene::DocumentEntry& d : project_.documents()) if (d.name == name && (d.kind == "scene" || d.kind == "world")) entry = &d;
    if (entry == nullptr) { error = "the project has no scene document " + std::string(name); return false; }
    std::vector<scene::Issue> issues;
    const scene::SceneHandle h = scenes_->load(name, scene::LoadMode::Additive, issues);
    if (!h.valid()) { error = "chunk " + std::string(name) + " did not load" + (issues.empty() ? std::string() : ": " + issues.front().message); return false; }
    ChunkState c;
    c.name = std::string(name);
    c.handle = h;
    std::string dir, why;
    c.content = project_.document_path(*entry, "", dir, why) ? document_hash(dir, project_.resolved_root().get()) : std::string();
    if (const scene::LoadedScene* s = scenes_->scene(h)) {
        for (const ecs::Entity e : s->entities)
            if (const ecs::StableId* st = world_.get_read<ecs::StableId>(e); st != nullptr && st->value != 0) c.loaded_stables.push_back(st->value);
        std::sort(c.loaded_stables.begin(), c.loaded_stables.end());
        c.loaded_stables.erase(std::unique(c.loaded_stables.begin(), c.loaded_stables.end()), c.loaded_stables.end());
    }
    std::string journal_issues;
    (void)apply_journal(c, journal_issues);
    if (!journal_issues.empty()) core::emit(core::Severity::Warning, "persist", "chunk " + c.name + ": " + journal_issues);
    if (const scene::LoadedScene* s = scenes_->scene(h)) c.entities = static_cast<std::uint32_t>(s->entities.size());
    chunks_.push_back(std::move(c));
    return true;
}

bool LiveWorld::edit(Edit& e, std::string& error, Settled settled) {
    if (!journal_) { error = "a client world sends its edits to the server"; return false; }
    const ChunkState* c = chunk(e.chunk);
    const bool resting = c == nullptr && streamed && streamed(e.chunk);
    if (c == nullptr && !resting) { error = "chunk " + e.chunk + " is not loaded"; return false; }
    if (e.kind == EditKind::Spawn && e.stable == 0) {
        do e.stable = net::random_u64(); while (e.stable == 0 || ecs::find_stable(world_, e.stable).valid());
    }
    stamp_edit(e);
    // a writer store: journalled now, applied and announced in sequence order when its frame synced
    if (journal_->deferred() && post) {
        return journal_->append(e, error, [to_world = post, settled](bool ok, const Edit& done, const std::string& why) {
            to_world([ok, done, why, settled](LiveWorld& w) { w.settle(done, ok, why, settled); });
        });
    }
    // a streamed chunk that is not activated takes the edit into its journal and applies it at its next activation
    if (resting) {
        if (!journal_->append(e, error)) return false;
        if (on_edit) on_edit(e);
        return true;
    }
    // durable before it shows: an edit that does not apply leaves the journal again
    if (!journal_->append(e, error)) return false;
    if (!apply(e, error)) {
        std::string why;
        if (!journal_->retract(e, why)) error += "; the journal kept it: " + why;
        return false;
    }
    for (ChunkState& s : chunks_) if (s.name == e.chunk) s.sequence = e.sequence;
    if (on_edit) on_edit(e);
    return true;
}

void LiveWorld::settle(const Edit& e, bool ok, const std::string& written, const Settled& settled) {
    if (!ok) {
        if (settled) settled(false, e, "the store closed before the edit was written: " + written);
        return;
    }
    ChunkState* c = nullptr;
    for (ChunkState& s : chunks_) if (s.name == e.chunk) c = &s;
    // a resting chunk applies it at its activation; one activated since applied it from the journal already
    if (c != nullptr && c->sequence < e.sequence) {
        std::string error;
        if (!apply(e, error)) {
            // only the chunk's newest edit leaves the journal again: a later one was sequenced after it
            if (journal_->sequence(e.chunk) == e.sequence) {
                std::string why;
                if (!journal_->retract(e, why)) error += "; the journal kept it: " + why;
                if (settled) settled(false, e, error);
                return;
            }
            core::emit(core::Severity::Warning, "persist", "edit " + std::to_string(e.sequence) + " of chunk " + e.chunk + " did not apply and stays in the journal behind later edits: " + error);
            c->sequence = e.sequence;
            if (on_edit) on_edit(e);
            if (settled) settled(false, e, error);
            return;
        }
        c->sequence = e.sequence;
    }
    if (on_edit) on_edit(e);
    if (settled) settled(true, e, {});
}

bool LiveWorld::receive(const Edit& e, std::string& error) {
    waiting_.push_back(e);
    bool progress = true;
    while (progress) {
        progress = false;
        for (auto it = waiting_.begin(); it != waiting_.end(); ++it) {
            ChunkState* c = nullptr;
            for (ChunkState& s : chunks_) if (s.name == it->chunk) c = &s;
            if (c == nullptr || it->sequence != c->sequence + 1) {
                if (c != nullptr && it->sequence <= c->sequence) { waiting_.erase(it); progress = true; break; }
                continue;
            }
            const Edit next = *it;
            waiting_.erase(it);
            if (!apply_edit(world_, next, error)) core::emit(core::Severity::Warning, "persist", "edit " + std::to_string(next.sequence) + " of chunk " + next.chunk + ": " + error);
            c->sequence = next.sequence;
            applied_.push_back(next);
            progress = true;
            break;
        }
    }
    error.clear();
    return true;
}

bool LiveWorld::swap(std::string_view name, std::string& error) {
    JAGE_PROFILE_ZONE("persist.chunk.swap", "persist");
    ChunkState* c = nullptr;
    for (ChunkState& s : chunks_) if (s.name == name) c = &s;
    if (c == nullptr) { error = "chunk " + std::string(name) + " is not loaded"; return false; }
    scenes_->wait_all();
    scenes_->forget_prefabs();
    (void)scenes_->unload(c->handle);
    std::vector<scene::Issue> issues;
    const scene::SceneHandle h = scenes_->load(name, scene::LoadMode::Additive, issues);
    if (!h.valid()) { error = "chunk " + std::string(name) + " did not load again" + (issues.empty() ? std::string() : ": " + issues.front().message); return false; }
    c->handle = h;
    c->loaded_stables.clear();
    if (const scene::LoadedScene* s = scenes_->scene(h)) {
        for (const ecs::Entity e : s->entities)
            if (const ecs::StableId* st = world_.get_read<ecs::StableId>(e); st != nullptr && st->value != 0) c->loaded_stables.push_back(st->value);
        std::sort(c->loaded_stables.begin(), c->loaded_stables.end());
        c->loaded_stables.erase(std::unique(c->loaded_stables.begin(), c->loaded_stables.end()), c->loaded_stables.end());
    }
    for (const scene::DocumentEntry& d : project_.documents())
        if (std::string dir, why; d.name == name) c->content = (project_.document_path(d, "", dir, why) ? document_hash(dir, project_.resolved_root().get()) : std::string());
    c->sequence = 0;
    ++c->swaps;
    std::string journal_issues;
    if (journal_) (void)apply_journal(*c, journal_issues);
    else
        for (const Edit& e : applied_)
            if (e.chunk == c->name) {
                std::string why;
                if (!apply_edit(world_, e, why)) journal_issues += (journal_issues.empty() ? "" : "; ") + why;
                c->sequence = e.sequence;
            }
    if (!journal_issues.empty()) core::emit(core::Severity::Warning, "persist", "chunk " + c->name + " after its swap: " + journal_issues);
    if (const scene::LoadedScene* s = scenes_->scene(h)) c->entities = static_cast<std::uint32_t>(s->entities.size());
    return true;
}

bool LiveWorld::swap_changed(std::vector<std::string>& swapped, std::string& error) {
    for (const scene::DocumentEntry& d : project_.documents()) {
        const ChunkState* c = chunk(d.name);
        std::string dir, why;
        if (c == nullptr || c->content == (project_.document_path(d, "", dir, why) ? document_hash(dir, project_.resolved_root().get()) : std::string())) continue;
        if (!swap(d.name, error)) return false;
        swapped.push_back(d.name);
    }
    return true;
}

namespace {

// Every number finite, every text and nesting bounded: what JSON from a peer may hold before the schema reads it.
bool bounded(const core::json::Value& v, std::string& error, int depth = 0) {
    using core::json::Type;
    if (depth > 16) { error = "the value nests deeper than 16"; return false; }
    switch (v.type()) {
    case Type::Int: return true;
    case Type::Double:
        if (!std::isfinite(v.as_double())) { error = "a number is not finite"; return false; }
        return true;
    case Type::String:
        if (v.as_string().size() > 1024) { error = "a text is longer than 1024 bytes"; return false; }
        return true;
    case Type::Array:
        if (v.as_array().size() > 1024) { error = "an array holds more than 1024 values"; return false; }
        for (const core::json::Value& x : v.as_array()) if (!bounded(x, error, depth + 1)) return false;
        return true;
    case Type::Object:
        if (v.as_object().size() > 256) { error = "an object holds more than 256 keys"; return false; }
        for (const auto& [k, x] : v.as_object()) if (k.size() > 128 || !bounded(x, error, depth + 1)) { if (error.empty()) error = "a key is longer than 128 bytes"; return false; }
        return true;
    default: return true;
    }
}

const schema::Type* editable(std::string_view name, std::string& error) {
    const schema::Type* t = schema::find_type(name);
    if (t == nullptr || !t->is_component) { error = "no component " + std::string(name); return nullptr; }
    // replication's own state (NetOwner, NetAccount, ...), what the engine sets and test fixtures are never a client's to write
    if (t->internal || t->engine_owned || name.starts_with("Net")) { error = "component " + std::string(name) + " is not editable by a client"; return nullptr; }
    return t;
}

template <typename I> bool fits(double d) {
    return d == std::floor(d) && d >= static_cast<double>(std::numeric_limits<I>::lowest()) && d <= static_cast<double>(std::numeric_limits<I>::max());
}

// One value of a field as the schema will store it: integers in their type, floats finite as floats, enum numbers an entry.
bool client_scalar(const schema::Type& t, const schema::Field& f, const core::json::Value& v, std::string& error, int depth);

bool client_fields(const schema::Type& t, const core::json::Value& object, std::string& error, int depth) {
    if (object.type() != core::json::Type::Object) { error = std::string(t.name) + ": the value is no object"; return false; }
    for (const auto& [key, v] : object.as_object()) {
        const auto f = std::find_if(t.fields.begin(), t.fields.end(), [&](const schema::Field& x) { return x.name == key; });
        if (f == t.fields.end()) { error = std::string(t.name) + " has no field " + key; return false; }
        if (f->read_only) { error = std::string(t.name) + "." + key + " is set by the engine"; return false; }
        if (f->count > 1 && v.type() == core::json::Type::Array) {
            for (const core::json::Value& x : v.as_array())
                if (!client_scalar(t, *f, x, error, depth)) return false;
        } else if (!client_scalar(t, *f, v, error, depth)) {
            return false;
        }
    }
    return true;
}

bool client_scalar(const schema::Type& t, const schema::Field& f, const core::json::Value& v, std::string& error, int depth) {
    using schema::Kind;
    const auto number = [&](bool as_float) {
        if (!v.is_number()) return true;
        const double d = v.as_double();
        if (as_float && !(std::fabs(d) <= static_cast<double>(std::numeric_limits<float>::max()))) { error = std::string(t.name) + "." + std::string(f.name) + ": a number is not finite as a float"; return false; }
        return true;
    };
    const auto floats = [&] {
        if (v.type() != core::json::Type::Array) return true;
        for (const core::json::Value& x : v.as_array())
            if (x.is_number() && !(std::fabs(x.as_double()) <= static_cast<double>(std::numeric_limits<float>::max()))) { error = std::string(t.name) + "." + std::string(f.name) + ": a number is not finite as a float"; return false; }
        return true;
    };
    const auto integer = [&](bool ok) {
        if (v.is_number() && !ok) { error = std::string(t.name) + "." + std::string(f.name) + ": the number does not fit the field's type"; return false; }
        return true;
    };
    const double d = v.is_number() ? v.as_double() : 0.0;
    switch (f.kind) {
    case Kind::I8: return integer(fits<std::int8_t>(d));
    case Kind::I16: return integer(fits<std::int16_t>(d));
    case Kind::I32: return integer(fits<std::int32_t>(d));
    case Kind::I64: return integer(fits<std::int64_t>(d));
    case Kind::U8: return integer(fits<std::uint8_t>(d));
    case Kind::U16: return integer(fits<std::uint16_t>(d));
    case Kind::U32: return integer(fits<std::uint32_t>(d));
    case Kind::U64: return integer(fits<std::uint64_t>(d));
    case Kind::F32: return number(true);
    case Kind::Vec2: case Kind::Vec3: case Kind::Vec4: case Kind::Quat: case Kind::Color: return floats();
    case Kind::Enum: {
        if (!v.is_number()) return true;
        const schema::Type* e = schema::find_type(f.type);
        const bool known = e != nullptr && std::any_of(e->enum_entries.begin(), e->enum_entries.end(), [&](const schema::EnumEntry& x) { return static_cast<double>(x.value) == d; });
        if (!known) { error = std::string(t.name) + "." + std::string(f.name) + ": the number is no entry of its enum"; return false; }
        return true;
    }
    case Kind::Struct: {
        const schema::Type* s = schema::find_type(f.type);
        if (s == nullptr || depth > 16) { error = std::string(t.name) + "." + std::string(f.name) + ": no struct to read"; return false; }
        return client_fields(*s, v, error, depth + 1);
    }
    default: return true;
    }
}

// The component's JSON read into a scratch instance: every key a field, every value its kind and range; a warning refuses as well.
bool component_value(const schema::Type& t, const core::json::Value& object, std::string& error) {
    if (!client_fields(t, object, error, 0)) return false;
    const std::size_t align = std::max<std::size_t>(t.align, alignof(std::max_align_t));
    std::unique_ptr<std::byte[]> raw(new std::byte[t.size + align]);
    void* p = raw.get();
    std::size_t space = t.size + align;
    p = std::align(align, t.size, p, space);
    if (t.copy != nullptr) t.copy(p, t.defaults);
    else std::memcpy(p, t.defaults, t.size);
    std::vector<schema::Issue> issues;
    core::json::Value stamped = object;  // as write_component reads it
    (void)schema::stamp_version(t, stamped, schema::Unstamped::Current);
    const bool ok = schema::from_json(t, stamped, p, issues);
    if (t.destroy != nullptr) t.destroy(p);
    if (ok && issues.empty()) return true;
    error = std::string(t.name) + (issues.empty() ? std::string(": does not read") : "." + issues.front().field + ": " + issues.front().message);
    return false;
}

}  // namespace

bool validate_client_edit(const Edit& e, std::string& error) {
    if (e.chunk.empty() || e.chunk.size() > 128 || !std::all_of(e.chunk.begin(), e.chunk.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '/' || c == '.'; })) {
        error = "the chunk name is not one";
        return false;
    }
    const auto name_char = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.'; };
    if (e.component.size() > 128 || e.field.size() > 256 || !std::all_of(e.component.begin(), e.component.end(), name_char) || !std::all_of(e.field.begin(), e.field.end(), name_char)) {
        error = "the component or field name is not one";
        return false;
    }
    if (e.component_version != 0 || e.field_version != 0 || has_version_key(e.value)) {
        error = "a client edit carries no version";
        return false;
    }
    if (!bounded(e.value, error)) return false;
    if (e.kind != EditKind::Spawn && e.stable == 0) { error = "the edit names no object"; return false; }
    switch (e.kind) {
    case EditKind::Set: {
        const schema::Type* t = editable(e.component, error);
        if (t == nullptr) return false;
        if (e.field.empty()) return component_value(*t, e.value, error);
        // the field's value inside the objects of its dotted path, each step a field of its struct
        std::vector<std::string> parts;
        for (std::size_t at = 0; at <= e.field.size();) {
            const std::size_t dot = std::min(e.field.find('.', at), e.field.size());
            parts.push_back(e.field.substr(at, dot - at));
            at = dot + 1;
        }
        const schema::Type* in = t;
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const auto f = std::find_if(in->fields.begin(), in->fields.end(), [&](const schema::Field& x) { return x.name == parts[i]; });
            if (f == in->fields.end() || f->read_only) { error = std::string(t->name) + " has no writable field " + e.field; return false; }
            if (i + 1 < parts.size()) {
                in = f->kind == schema::Kind::Struct ? schema::find_type(f->type) : nullptr;
                if (in == nullptr) { error = std::string(t->name) + " has no field " + e.field; return false; }
            }
        }
        core::json::Value nested = e.value;
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) nested = core::json::Value(core::json::Object{{*it, std::move(nested)}});
        return component_value(*t, nested, error);
    }
    case EditKind::Remove: return editable(e.component, error) != nullptr;
    case EditKind::Destroy: return true;
    case EditKind::Enable:
        if (e.value.type() != core::json::Type::Bool) { error = "an enable edit carries true or false"; return false; }
        return true;
    case EditKind::Spawn: {
        const core::json::Value* cs = e.value.find("components");
        if (cs == nullptr || cs->type() != core::json::Type::Object || cs->as_object().empty() || cs->as_object().size() > 64) { error = "a spawn names 1 to 64 components"; return false; }
        for (const auto& [name, value] : cs->as_object()) {
            const schema::Type* t = editable(name, error);
            if (t == nullptr || !component_value(*t, value, error)) return false;
        }
        return true;
    }
    }
    error = "the edit's kind is not one";
    return false;
}

}  // namespace jage::persist
