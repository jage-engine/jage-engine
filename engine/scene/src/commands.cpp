#include "jage/scene/commands.hpp"

#include <ranges>
#include <tuple>
#include <set>
#include <atomic>
#include <memory>
#include <algorithm>
#include <cmath>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <system_error>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/schema/migrate.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scene/prefab.hpp"
#include "filed_text.hpp"

namespace jage::scene {
namespace {
constexpr const char* kNames[] = {"create-entity", "destroy-entity", "reparent", "rename", "set-component", "remove-component", "set-property", "set-singleton", "remove-singleton", "instantiate-prefab", "set-override", "clear-override", "reorder-components", "set-bounds", "batch"};

// dotted path into a JSON object; a number steps into an array (the inspector's "materials.1", "faces.2.material")
core::json::Value* walk(core::json::Value& v, std::string_view path, bool create) {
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
        core::json::Value* next = cur->find(key);
        if (next == nullptr) { if (!create) return nullptr; next = &cur->set(key, core::json::Value()); }
        cur = next;
        if (dot == std::string_view::npos) break;
        i = dot + 1;
    }
    return cur;
}

core::json::Value id_json(LocalId id) { return core::json::Value(id.valid() ? id.str() : std::string()); }
// What a type says of a component's value.
std::vector<schema::Issue> issues_of(const schema::Type* st, const core::json::Value& value) {
    if (st == nullptr) return {};
    std::vector<std::uint8_t> storage(st->size);
    if (st->copy != nullptr) st->copy(storage.data(), st->defaults); else std::memcpy(storage.data(), st->defaults, st->size);
    std::vector<schema::Issue> si;
    (void)schema::from_json(*st, value, storage.data(), si, scene_ref_codec());
    if (st->destroy != nullptr) st->destroy(storage.data());
    return si;
}
// An unknown field inside the struct or the list that holds `field`.
bool unknown_beside(const std::vector<schema::Issue>& issues, std::string_view field) {
    const std::string_view whole = field.substr(0, field.find('.'));
    return std::ranges::any_of(issues, [&](const schema::Issue& s) { return s.unknown_field && s.field.size() > whole.size() && s.field.starts_with(whole) && (s.field[whole.size()] == '.' || s.field[whole.size()] == '['); });
}
// What went with an element of a list, named.
void warn_lost(const std::vector<std::string>& lost, const std::string& where) {
    if (lost.empty()) return;
    std::string names;
    for (std::size_t i = 0; i < std::min<std::size_t>(lost.size(), 8); ++i) names += (i == 0 ? "" : ", ") + lost[i];
    if (lost.size() > 8) names += " and " + std::to_string(lost.size() - 8) + " more";
    core::emit(core::Severity::Warning, "scene", where + ": the value of an unknown field goes with its element of the list: " + names);
}
// A new value keeps the fields of the one before it that the type does not declare.
void keep_unknown(const schema::Type& st, const core::json::Value& before, core::json::Value& value, const std::string& where) { warn_lost(schema::carry_unknown(st, before, value), where); }
// One of the two is the other or a part of it.
bool same_field(std::string_view a, std::string_view b) {
    const std::string_view whole = a.size() < b.size() ? a : b, part = a.size() < b.size() ? b : a;
    return part.starts_with(whole) && (whole.empty() || part.size() == whole.size() || part[whole.size()] == '.' || part[whole.size()] == '[');
}
// The way back: the value goes in as the document holds it, whatever its type reads by then.
Command as_it_stands(Command c) { c.as_is = true; return c; }
Command put_back(LocalId id, const std::string& type, const core::json::Value& value) { return as_it_stands(cmd_set_component(id, type, value)); }
Command put_back(const std::string& type, const core::json::Value& value) { return as_it_stands(cmd_set_singleton(type, value)); }
// The version a document's text of a component is of.
std::uint32_t version_of(const core::json::Value& component) {
    const core::json::Value* named = component.type() == core::json::Type::Object ? component.find("$v") : nullptr;
    return named != nullptr && named->is_number() ? static_cast<std::uint32_t>(named->as_int()) : 1u;
}
// The component type and the field a path ends with ("[<prefab id>/]<component>/<field>"); null for an unknown one.
const schema::Type* field_type(std::string_view path, std::string_view& field) {
    const std::size_t end = path.rfind('/');
    if (end == std::string_view::npos || end == 0) return nullptr;
    field = path.substr(end + 1);
    const std::size_t begin = path.rfind('/', end - 1);
    return schema::find_type(begin == std::string_view::npos ? path.substr(0, end) : path.substr(begin + 1, end - begin - 1));
}
schema::Unstamped unstamped(const Command& c) { return c.version != 0 ? schema::Unstamped::First : schema::Unstamped::Current; }
// The command with its value as it was read: applied again it means the same, whatever version the type has by then.
Command recorded(const Command& c, core::json::Value value, std::uint32_t version = 1) {
    Command out = c;
    out.payload = std::move(value);
    out.version = version;
    return out;
}
bool reads_alike(const schema::Type& st, const core::json::Value& a, const core::json::Value& b) {
    std::vector<schema::Issue> issues, others;
    return core::json::write_line(detail::held_form(st, a, issues)) == core::json::write_line(detail::held_form(st, b, others));
}
// Past the history, as when a journal is read by a newer type: the field's value goes up from `from` in a copy of today's component.
bool climb_alone(const schema::Type* st, const core::json::Value& component, const std::string& field, std::uint32_t from, core::json::Value& value) {
    core::json::Value probe = component;
    std::string error;
    if (st == nullptr || from > st->version || !schema::migrate_fields(*st, probe, from, error)) return false;
    core::json::Value* at = walk(probe, field, false);
    if (at == nullptr) return false;
    value = std::move(*at);
    return true;
}
// A journal from before commands named their version: a value without one was written when its type had only the first.
void as_recorded(Command& c) {
    for (Command& part : c.batch) as_recorded(part);
    if (c.version == 0 && (c.type == CommandType::SetComponent || c.type == CommandType::SetSingleton || c.type == CommandType::SetOverride)) c.version = 1;
}
LocalId id_from(const core::json::Value* v) { return v == nullptr || v->as_string().empty() ? LocalId{} : LocalId::parse(v->as_string()); }
}  // namespace

std::string_view command_name(CommandType t) noexcept { return kNames[static_cast<int>(t)]; }
bool parse_command_name(std::string_view s, CommandType& out) noexcept { for (int i = 0; i <= static_cast<int>(CommandType::Batch); ++i) if (s == kNames[i]) { out = static_cast<CommandType>(i); return true; } return false; }

core::json::Value Command::to_json() const {
    core::json::Object o;
    o.emplace_back("type", core::json::Value(std::string(command_name(type))));
    if (target.valid()) o.emplace_back("target", id_json(target));
    if (!name.empty()) o.emplace_back("name", core::json::Value(name));
    if (!payload.is_null()) o.emplace_back("payload", payload);
    if (parent.valid()) o.emplace_back("parent", id_json(parent));
    if (index != 0) o.emplace_back("index", core::json::Value(static_cast<std::int64_t>(index)));
    if (stable != 0) { char buf[17]; std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(stable)); o.emplace_back("stable", core::json::Value(std::string(buf))); }
    if (as_is) o.emplace_back("as_is", core::json::Value(true));
    if (version != 0) o.emplace_back("version", core::json::Value(static_cast<std::int64_t>(version)));
    if (!batch.empty()) { core::json::Array arr; for (const Command& c : batch) arr.emplace_back(c.to_json()); o.emplace_back("batch", core::json::Value(std::move(arr))); }
    return core::json::Value(std::move(o));
}

bool Command::from_json(const core::json::Value& v, Command& out, std::string& error) {
    out = Command{};
    const core::json::Value* t = v.find("type");
    if (t == nullptr || !parse_command_name(t->as_string(), out.type)) { error = "command: unknown type"; return false; }
    out.target = id_from(v.find("target"));
    if (const auto* n = v.find("name")) out.name = n->as_string();
    if (const auto* p = v.find("payload")) out.payload = *p;
    out.parent = id_from(v.find("parent"));
    if (const auto* i = v.find("index")) out.index = static_cast<std::uint32_t>(i->as_int());
    if (const auto* s = v.find("stable")) out.stable = std::strtoull(s->as_string().c_str(), nullptr, 16);
    if (const auto* a = v.find("as_is")) out.as_is = a->as_bool();
    if (const auto* n = v.find("version")) out.version = static_cast<std::uint32_t>(n->as_int());
    if (const auto* b = v.find("batch")) for (const core::json::Value& c : b->as_array()) { Command m; if (!from_json(c, m, error)) return false; out.batch.push_back(std::move(m)); }
    return true;
}

Command cmd_create(std::string_view name, LocalId parent, std::uint32_t index, LocalId id) { Command c; c.type = CommandType::CreateEntity; c.name = std::string(name); c.parent = parent; c.index = index; c.target = id; return c; }
Command cmd_destroy(LocalId id) { Command c; c.type = CommandType::DestroyEntity; c.target = id; return c; }
Command cmd_reparent(LocalId id, LocalId parent, std::uint32_t index) { Command c; c.type = CommandType::Reparent; c.target = id; c.parent = parent; c.index = index; return c; }
Command cmd_rename(LocalId id, std::string_view name) { Command c; c.type = CommandType::Rename; c.target = id; c.name = std::string(name); return c; }
Command cmd_set_component(LocalId id, std::string_view type, core::json::Value value) { Command c; c.type = CommandType::SetComponent; c.target = id; c.name = std::string(type); c.payload = std::move(value); return c; }
Command cmd_remove_component(LocalId id, std::string_view type) { Command c; c.type = CommandType::RemoveComponent; c.target = id; c.name = std::string(type); return c; }
Command cmd_set_property(LocalId id, std::string_view type, std::string_view field, core::json::Value value) { Command c; c.type = CommandType::SetProperty; c.target = id; c.name = std::string(type) + "/" + std::string(field); c.payload = std::move(value); return c; }
Command cmd_set_singleton(std::string_view type, core::json::Value value) { Command c; c.type = CommandType::SetSingleton; c.name = std::string(type); c.payload = std::move(value); return c; }
Command cmd_remove_singleton(std::string_view type) { Command c; c.type = CommandType::RemoveSingleton; c.name = std::string(type); return c; }
Command cmd_instantiate_prefab(std::string_view name, std::string_view prefab_path, LocalId parent, std::uint32_t index) { Command c; c.type = CommandType::InstantiatePrefab; c.name = std::string(name); c.payload = core::json::Value(std::string(prefab_path)); c.parent = parent; c.index = index; return c; }
Command cmd_set_override(LocalId instance, std::string_view path, core::json::Value value) { Command c; c.type = CommandType::SetOverride; c.target = instance; c.name = std::string(path); c.payload = std::move(value); return c; }
Command cmd_clear_override(LocalId instance, std::string_view path) { Command c; c.type = CommandType::ClearOverride; c.target = instance; c.name = std::string(path); return c; }
Command cmd_set_bounds(const ChunkBounds& bounds) {
    Command c;
    c.type = CommandType::SetBounds;
    const auto triple = [](const double* v) { return core::json::Value(core::json::Array{core::json::Value(v[0]), core::json::Value(v[1]), core::json::Value(v[2])}); };
    if (bounds.set) c.payload = core::json::Value(core::json::Object{{"min", triple(bounds.min)}, {"max", triple(bounds.max)}});
    return c;
}
Command cmd_put_component(LocalId id, std::string_view type, core::json::Value value) {
    return recorded(cmd_set_component(id, type, {}), std::move(value));
}
Command cmd_put_override(LocalId instance, std::string_view path, core::json::Value value) { return as_it_stands(cmd_set_override(instance, path, std::move(value))); }
Command cmd_reorder_components(LocalId id, std::vector<std::string> order) {
    Command c;
    c.type = CommandType::ReorderComponents;
    c.target = id;
    core::json::Array arr;
    for (std::string& t : order) arr.emplace_back(std::move(t));
    c.payload = core::json::Value(std::move(arr));
    return c;
}
Command cmd_batch(std::vector<Command> commands) { Command c; c.type = CommandType::Batch; c.batch = std::move(commands); return c; }

namespace {
Result refuse(std::string reason) { Result r; r.reason = std::move(reason); return r; }

// subtree as a command payload: the entity JSON (recreated with the same ids and stable ids)
Command recreate_from(const Document& doc, LocalId id, LocalId parent, std::uint32_t index) {
    Command c;
    c.type = CommandType::CreateEntity;
    c.target = id;
    c.parent = parent;
    c.index = index;
    c.payload = doc.entity_json(id);
    return as_it_stands(std::move(c));
}
bool create_from_payload(Document& doc, const core::json::Value& payload, LocalId parent, std::uint32_t index, bool as_held, LocalId& created) {
    std::vector<Issue> issues;
    const core::json::Value* idv = payload.find("id");
    if (idv == nullptr) return false;
    if (!doc.entity_from_json(payload, parent, "command", issues, as_held)) return false;
    created = parent.valid() ? doc.find(parent)->children.back() : doc.roots().back();  // the subtree root was appended
    (void)doc.reparent(created, parent, index);  // a position past the end keeps the appended place
    return true;
}
std::uint32_t position_of(const Document& doc, LocalId id) {
    const Entity* e = doc.find(id);
    if (e == nullptr) return 0;
    const auto in = [&](const std::vector<LocalId>& siblings) {
        const auto it = std::find(siblings.begin(), siblings.end(), id);
        return it == siblings.end() ? 0 : static_cast<std::uint32_t>(it - siblings.begin());
    };
    return e->parent.valid() ? in(doc.find(e->parent)->children) : in(doc.roots());
}
}  // namespace

namespace {
Result apply_impl(Document& doc, const Command& cmd);
}  // namespace

Result apply(Document& doc, const Command& cmd) {
    JAGE_PROFILE_ZONE("scene.apply", "scene");
    Result r = apply_impl(doc, cmd);
    if (r.ok && r.resolved.type == CommandType::Batch && r.resolved.batch.empty() && cmd.type != CommandType::Batch) r.resolved = cmd;  // the plain commands resolve to themselves
    return r;
}

namespace {
Result apply_impl(Document& doc, const Command& cmd) {
    Result r;
    if (cmd.target.value > kLastLocalId) { r.reason = std::string(command_name(cmd.type)) + ": the id " + std::to_string(cmd.target.value) + " lies past the last one a file of " + std::string(doc.directory()) + " can name, " + std::to_string(kLastLocalId); return r; }
    switch (cmd.type) {
        case CommandType::CreateEntity: {
            if (cmd.parent.valid() && doc.find(cmd.parent) == nullptr) return refuse("create-entity: parent does not exist");
            LocalId id = cmd.target;
            if (id.valid() && doc.find(id) != nullptr) return refuse("create-entity: id already exists");
            const core::json::Value* own = cmd.payload.find("id");
            if (const LocalId given = own != nullptr ? LocalId::parse(own->as_string()) : id; doc.unread_object(given, !cmd.parent.valid()))
                return refuse("create-entity: objects/" + given.str() + ".json was not loaded and keeps its id: repair the file and load the scene again");
            if (!cmd.payload.is_null()) {
                if (!create_from_payload(doc, cmd.payload, cmd.parent, cmd.index, cmd.as_is, id)) return refuse("create-entity: bad subtree payload");
            } else {
                Entity& e = doc.create(cmd.name, cmd.parent, id, cmd.stable);
                id = e.id;
                (void)doc.reparent(id, cmd.parent, cmd.index);
            }
            r.ok = true;
            r.created = id;
            r.inverse = cmd_destroy(id);
            r.resolved = cmd;
            r.resolved.target = id;
            r.resolved.stable = doc.find(id)->stable;
            return r;
        }
        case CommandType::DestroyEntity: {
            const Entity* e = doc.find(cmd.target);
            if (e == nullptr) return refuse("destroy-entity: entity does not exist");
            r.inverse = recreate_from(doc, cmd.target, e->parent, position_of(doc, cmd.target));
            (void)doc.destroy(cmd.target);
            r.ok = true;
            return r;
        }
        case CommandType::Reparent: {
            const Entity* e = doc.find(cmd.target);
            if (e == nullptr) return refuse("reparent: entity does not exist");
            if (cmd.parent.valid() && doc.find(cmd.parent) == nullptr) return refuse("reparent: new parent does not exist");
            if (cmd.parent == cmd.target || doc.is_ancestor(cmd.target, cmd.parent)) return refuse("reparent: would create a cycle");
            if (!cmd.parent.valid() && e->parent.valid() && doc.unread_object(cmd.target, true))
                return refuse("reparent: " + e->name + " cannot go to the top of the scene: objects/" + cmd.target.str() + ".json is there and was not loaded. Save the scene, move that file away, reload the scene and try again; under another object it can go now");
            r.inverse = cmd_reparent(cmd.target, e->parent, position_of(doc, cmd.target));
            if (!doc.reparent(cmd.target, cmd.parent, cmd.index)) return refuse("reparent: refused by the document");
            r.ok = true;
            return r;
        }
        case CommandType::Rename: {
            Entity* e = doc.find(cmd.target);
            if (e == nullptr) return refuse("rename: entity does not exist");
            r.inverse = cmd_rename(cmd.target, e->name);
            e->name = cmd.name;
            r.ok = true;
            return r;
        }
        case CommandType::SetComponent: {
            Entity* e = doc.find(cmd.target);
            if (e == nullptr) return refuse("set-component: entity does not exist");
            if (cmd.as_is) {
                const auto was = e->components.find(cmd.name);
                r.inverse = was == e->components.end() ? cmd_remove_component(cmd.target, cmd.name) : put_back(cmd.target, cmd.name, was->second);
                e->components[cmd.name] = cmd.payload;
                r.ok = true;
                return r;
            }
            const schema::Type* st = schema::find_type(cmd.name);
            if (st == nullptr) return refuse("set-component: unknown component type " + cmd.name);
            std::vector<std::uint8_t> storage(st->size);
            if (st->copy != nullptr) st->copy(storage.data(), st->defaults); else std::memcpy(storage.data(), st->defaults, st->size);
            std::vector<schema::Issue> si;
            core::json::Value in = cmd.payload.is_null() ? core::json::Value(core::json::Object{}) : cmd.payload;
            (void)schema::stamp_version(*st, in, unstamped(cmd));
            (void)schema::from_json(*st, in, storage.data(), si, scene_ref_codec());
            for (const schema::Issue& s : si) if (s.error) { if (st->destroy != nullptr) st->destroy(storage.data()); return refuse("set-component: " + cmd.name + " field " + s.field + ": " + s.message); }
            core::json::Value normalised = schema::to_json(*st, storage.data(), scene_ref_codec());
            if (st->destroy != nullptr) st->destroy(storage.data());
            const auto it = e->components.find(cmd.name);
            if (std::ranges::any_of(si, &schema::Issue::unknown_field)) (void)schema::carry_unknown(*st, in, normalised);
            if (it != e->components.end()) keep_unknown(*st, it->second, normalised, "set-component: " + cmd.name + " of " + e->name);
            r.inverse = it == e->components.end() ? cmd_remove_component(cmd.target, cmd.name) : put_back(cmd.target, cmd.name, it->second);
            e->components[cmd.name] = std::move(normalised);
            r.ok = true;
            r.resolved = recorded(cmd, std::move(in));
            return r;
        }
        case CommandType::RemoveComponent: {
            Entity* e = doc.find(cmd.target);
            if (e == nullptr) return refuse("remove-component: entity does not exist");
            const auto it = e->components.find(cmd.name);
            if (it == e->components.end()) return refuse("remove-component: entity has no " + cmd.name);
            const auto oit = std::find(e->component_order.begin(), e->component_order.end(), cmd.name);
            if (oit != e->component_order.end()) {
                std::vector<Command> inv;
                inv.push_back(put_back(cmd.target, cmd.name, it->second));
                inv.push_back(cmd_reorder_components(cmd.target, e->component_order));
                r.inverse = cmd_batch(std::move(inv));
                e->component_order.erase(oit);
            } else {
                r.inverse = put_back(cmd.target, cmd.name, it->second);
            }
            e->components.erase(it);
            r.ok = true;
            return r;
        }
        case CommandType::SetProperty: {
            Entity* e = doc.find(cmd.target);
            if (e == nullptr) return refuse("set-property: entity does not exist");
            const std::size_t slash = cmd.name.find('/');
            if (slash == std::string::npos) return refuse("set-property: name must be <component>/<field>");
            const std::string type = cmd.name.substr(0, slash), field = cmd.name.substr(slash + 1);
            const auto it = e->components.find(type);
            if (it == e->components.end()) return refuse("set-property: entity has no " + type);
            const schema::Type* st = schema::find_type(type);
            // the fields that did not read before keep their values, all others must read
            const std::vector<schema::Issue> said = issues_of(st, it->second);
            std::vector<std::string> unread;
            for (const schema::Issue& s : said) if (s.error) unread.push_back(s.field);
            bool unknown = unknown_beside(said, field);
            core::json::Value candidate = it->second;
            // a recorded value goes into a component of its own version as that one is held, a given one into today's
            if (st != nullptr && cmd.version != version_of(candidate)) schema::migrate_in_place(*st, candidate);
            const std::uint32_t version = version_of(candidate);
            schema::KeyedPath entry;
            const bool keyed = st != nullptr && schema::keyed_path(*st, field, entry);
            core::json::Value input;
            core::json::Value* slot = keyed ? &input : walk(candidate, field, false);
            if (slot == nullptr && !unread.empty()) return refuse("set-property: " + type + " does not read, its field " + unread.front() + " has a wrong value: set that one first");
            if (slot == nullptr) return refuse("set-property: no field " + field + " in " + type);
            core::json::Value old = *slot;
            *slot = cmd.payload;
            if (cmd.version != 0 && cmd.version != version && !climb_alone(st, candidate, field, cmd.version, *slot))
                return refuse("set-property: the value for " + cmd.name + " is of version " + std::to_string(cmd.version) + " and does not migrate to version " + std::to_string(version) + " of the component");
            if (st != nullptr) (void)schema::stamp_field_version(*st, field, *slot, unstamped(cmd));
            if (keyed) {
                std::string error;
                if (!schema::set_keyed(candidate, entry, input, scene_ref_codec(), error)) return refuse("set-property: " + cmd.name + ": " + error);
            }
            r.resolved = recorded(cmd, *slot, version);
            // a first_is buffer's entry 0 is that field: the entry, or a list's first, set it too, and the undo restores both
            bool linked = false;
            if (st != nullptr) for (const schema::Field& b : st->fields) {
                if (b.first_is.empty()) continue;
                const std::string list(b.name);
                const core::json::Value* first = field == list + ".0" ? &cmd.payload : field == list && cmd.payload.type() == core::json::Type::Array && !cmd.payload.as_array().empty() ? &cmd.payload.as_array()[0] : nullptr;
                if (first == nullptr || first->is_null() || (first->type() == core::json::Type::String && first->as_string().empty())) continue;
                if (core::json::Value* to = walk(candidate, std::string(b.first_is), false)) { *to = *first; linked = true; }
            }
            if (st != nullptr) {
                std::vector<std::uint8_t> storage(st->size);
                if (st->copy != nullptr) st->copy(storage.data(), st->defaults); else std::memcpy(storage.data(), st->defaults, st->size);
                std::vector<schema::Issue> si;
                (void)schema::from_json(*st, candidate, storage.data(), si, scene_ref_codec());
                bool reads = true;
                for (const schema::Issue& s : si) if (s.error && !same_field(s.field, field) && std::ranges::find(unread, s.field) != unread.end()) reads = false; else if (s.error) { if (st->destroy != nullptr) st->destroy(storage.data()); return refuse("set-property: " + cmd.name + ": " + s.message); }
                // an older one keeps its text, so that the steps before it, of the same version, still fit
                if (reads && version == st->version) {
                    core::json::Value normalised = schema::to_json(*st, storage.data(), scene_ref_codec());
                    if (std::ranges::any_of(si, &schema::Issue::unknown_field)) (void)schema::carry_unknown(*st, candidate, normalised);
                    keep_unknown(*st, it->second, normalised, "set-property: " + type + " of " + e->name);
                    candidate = std::move(normalised);
                    unknown = unknown || unknown_beside(si, field);
                } else if (!reads && version == st->version) {
                    // a component that does not read keeps its text, and what a new struct or list would drop of it
                    keep_unknown(*st, it->second, candidate, "set-property: " + type + " of " + e->name);
                }
                if (st->destroy != nullptr) st->destroy(storage.data());
            }
            const bool climbed = version_of(it->second) != version_of(candidate);
            if (keyed || !unread.empty() || linked || climbed || unknown) r.inverse = put_back(cmd.target, type, it->second);
            else { r.inverse = cmd_set_property(cmd.target, type, field, std::move(old)); r.inverse.version = version; }
            it->second = candidate;
            r.ok = true;
            return r;
        }
        case CommandType::SetSingleton: {
            const auto it = doc.singletons().find(cmd.name);
            r.inverse = it == doc.singletons().end() ? cmd_remove_singleton(cmd.name) : put_back(cmd.name, it->second);
            core::json::Value in = cmd.payload;
            const schema::Type* const st = cmd.as_is ? nullptr : schema::find_type(cmd.name);
            if (st != nullptr) (void)schema::stamp_version(*st, in, unstamped(cmd));
            r.resolved = recorded(cmd, in);
            if (st != nullptr && it != doc.singletons().end() && std::ranges::any_of(issues_of(st, it->second), &schema::Issue::unknown_field)) {
                schema::migrate_in_place(*st, in);
                keep_unknown(*st, it->second, in, "set-singleton: " + cmd.name);
            }
            // one that reads as before keeps its text, which a document holds as its file has it
            if (st != nullptr && it != doc.singletons().end() && reads_alike(*st, it->second, in)) in = it->second;
            doc.singletons()[cmd.name] = std::move(in);
            r.ok = true;
            return r;
        }
        case CommandType::RemoveSingleton: {
            const auto it = doc.singletons().find(cmd.name);
            if (it == doc.singletons().end()) return refuse("remove-singleton: no " + cmd.name);
            r.inverse = put_back(cmd.name, it->second);
            doc.singletons().erase(it);
            r.ok = true;
            return r;
        }
        case CommandType::SetBounds: {
            if (doc.kind() != DocumentKind::Chunk) return refuse("set-bounds: only a chunk has bounds");
            ChunkBounds b;
            if (!cmd.payload.is_null()) {
                const auto triple = [&](const char* key, double* out) {
                    const core::json::Value* v = cmd.payload.find(key);
                    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != 3) return false;
                    for (std::size_t i = 0; i < 3; ++i) { if (!v->as_array()[i].is_number()) return false; out[i] = v->as_array()[i].as_double(); }
                    return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
                };
                b.set = triple("min", b.min) && triple("max", b.max) && b.min[0] < b.max[0] && b.min[1] < b.max[1] && b.min[2] < b.max[2];
                if (!b.set) return refuse("set-bounds: bounds are {min, max} of three numbers each, min below max");
            }
            r.inverse = cmd_set_bounds(doc.bounds());
            doc.set_bounds(b);
            r.ok = true;
            return r;
        }
        case CommandType::InstantiatePrefab: {
            if (cmd.parent.valid() && doc.find(cmd.parent) == nullptr) return refuse("instantiate-prefab: parent does not exist");
            if (cmd.payload.is_null() || cmd.payload.as_string().empty()) return refuse("instantiate-prefab: no prefab path");
            if (cmd.target.valid() && doc.find(cmd.target) != nullptr) return refuse("instantiate-prefab: id already exists");
            Entity& e = doc.create(cmd.name, cmd.parent, cmd.target, cmd.stable);
            (void)doc.reparent(e.id, cmd.parent, cmd.index);
            e.prefab = std::make_unique<PrefabInstance>();
            e.prefab->path = cmd.payload.as_string();
            r.ok = true;
            r.created = e.id;
            r.inverse = cmd_destroy(e.id);
            r.resolved = cmd;
            r.resolved.target = e.id;
            r.resolved.stable = e.stable;
            return r;
        }
        case CommandType::SetOverride: {
            Entity* e = doc.find(cmd.target);
            if (e == nullptr || e->prefab == nullptr) return refuse("set-override: not a prefab instance");
            auto& ov = e->prefab->overrides;
            const auto it = std::find_if(ov.begin(), ov.end(), [&](const Override& o) { return o.path == cmd.name; });
            r.inverse = it == ov.end() ? cmd_clear_override(cmd.target, cmd.name) : cmd_put_override(cmd.target, cmd.name, it->value);
            core::json::Value in = cmd.payload;
            std::string_view field;
            const schema::Type* const st = cmd.as_is ? nullptr : field_type(cmd.name, field);
            if (st != nullptr) {
                (void)schema::stamp_field_version(*st, field, in, unstamped(cmd));
                std::string why;
                if (!read_list_override(cmd.name, in, why)) return refuse("set-override: " + why);
                schema::KeyedPath entry;
                if (schema::keyed_path(*st, field, entry)) {
                    const auto whole = cmd.name.substr(0, cmd.name.find_first_of(".]", cmd.name.find('['))) + "]";
                    const auto prior = std::ranges::find(ov, whole, &Override::path);
                    core::json::Value probe(core::json::Object{});
                    (void)schema::stamp_version(*st, probe);
                    std::string error;
                    auto cell = entry;
                    cell.member = {};
                    if (!entry.member.empty() && prior != ov.end() && !schema::set_keyed(probe, cell, prior->value, scene_ref_codec(), error))
                        return refuse("set-override: " + error);
                    if (!schema::set_keyed(probe, entry, in, scene_ref_codec(), error)) return refuse("set-override: " + error);
                    for (const auto& issue : issues_of(st, probe)) if (issue.error) return refuse("set-override: " + issue.message);
                    if (!entry.member.empty() && prior != ov.end()) {
                        const auto* changed = schema::keyed_value(probe, cell);
                        if (changed == nullptr) return refuse("set-override: no entry " + whole);
                        return apply(doc, cmd_set_override(cmd.target, whole, *changed));
                    }
                    if (entry.member.empty()) {
                        const auto prefix = whole.substr(0, whole.size() - 1) + ".";
                        std::vector<Command> replace;
                        for (const auto& prev : ov) if (prev.path.starts_with(prefix)) replace.push_back(cmd_clear_override(cmd.target, prev.path));
                        if (!replace.empty()) {
                            replace.push_back(cmd);
                            return apply(doc, cmd_batch(std::move(replace)));
                        }
                    }
                }
            }
            r.resolved = recorded(cmd, in);
            if (st != nullptr && it != ov.end()) warn_lost(schema::carry_unknown_field(*st, field, it->value, in), "set-override: " + cmd.name + " of " + e->name);
            if (it == ov.end()) { ov.push_back(Override{cmd.name, std::move(in)}); std::sort(ov.begin(), ov.end(), [](const Override& a, const Override& b) { return a.path < b.path; }); }
            else it->value = std::move(in);
            r.ok = true;
            return r;
        }
        case CommandType::ClearOverride: {
            Entity* e = doc.find(cmd.target);
            if (e == nullptr || e->prefab == nullptr) return refuse("clear-override: not a prefab instance");
            auto& ov = e->prefab->overrides;
            const auto it = std::find_if(ov.begin(), ov.end(), [&](const Override& o) { return o.path == cmd.name; });
            if (it == ov.end()) return refuse("clear-override: no override " + cmd.name);
            r.inverse = cmd_put_override(cmd.target, cmd.name, it->value);
            ov.erase(it);
            r.ok = true;
            return r;
        }
        case CommandType::ReorderComponents: {
            Entity* e = doc.find(cmd.target);
            if (e == nullptr) return refuse("reorder-components: entity does not exist");
            if (cmd.payload.type() != core::json::Type::Array) return refuse("reorder-components: order must be an array");
            std::vector<std::string> next;
            for (const core::json::Value& v : cmd.payload.as_array()) {
                if (v.type() != core::json::Type::String || v.as_string().empty()) return refuse("reorder-components: invalid component name");
                if (std::find(next.begin(), next.end(), v.as_string()) == next.end()) next.push_back(v.as_string());
            }
            r.inverse = cmd_reorder_components(cmd.target, e->component_order);
            e->component_order = std::move(next);
            r.ok = true;
            return r;
        }
        case CommandType::Batch: {
            std::vector<Command> inverses, resolved;
            for (std::size_t i = 0; i < cmd.batch.size(); ++i) {
                Result m = apply(doc, cmd.batch[i]);
                if (!m.ok) {
                    r = refuse("batch member " + std::to_string(i) + " (" + std::string(command_name(cmd.batch[i].type)) + "): " + m.reason);
                    std::vector<Command> left;  // what does not go back, in the order it has to
                    if (m.partial) { left.push_back(std::move(m.inverse)); resolved.push_back(std::move(m.resolved)); }
                    for (auto it = inverses.rbegin(); it != inverses.rend(); ++it) {
                        if (left.empty()) {
                            const Result back = apply(doc, *it);
                            if (back.ok) { resolved.push_back(std::move(*it)); continue; }
                            r.reason += "; what it had changed did not go back: " + back.reason;
                            if (back.partial) { left.push_back(back.inverse); resolved.push_back(back.resolved); }
                        }
                        left.push_back(std::move(*it));
                    }
                    r.partial = !left.empty();
                    if (r.partial) { r.inverse = cmd_batch(std::move(left)); r.resolved = cmd_batch(std::move(resolved)); }
                    return r;
                }
                inverses.push_back(std::move(m.inverse));
                resolved.push_back(std::move(m.resolved));
                if (i == 0) r.created = m.created;
            }
            std::reverse(inverses.begin(), inverses.end());
            r.inverse = cmd_batch(std::move(inverses));
            r.resolved = cmd_batch(std::move(resolved));
            r.ok = true;
            return r;
        }
    }
    return refuse("unknown command");
}
}  // namespace

namespace {
// Two edits of the same fields: SetProperty or SetOverride on one target and path, or batches of such edits and of whole components in the same order.
bool same_fields(const Command& a, const Command& b) {
    if (a.type == CommandType::SetSingleton && b.type == a.type) return a.name == b.name;
    if ((a.type == CommandType::SetProperty || a.type == CommandType::SetOverride) && a.type == b.type) return a.target == b.target && a.name == b.name;
    if (a.type != CommandType::Batch || b.type != CommandType::Batch || a.batch.empty() || a.batch.size() != b.batch.size()) return false;
    for (std::size_t i = 0; i < a.batch.size(); ++i) {
        const CommandType t = a.batch[i].type;
        if (t == CommandType::SetComponent && b.batch[i].type == t && a.batch[i].target == b.batch[i].target && a.batch[i].name == b.batch[i].name) continue;
        if ((t != CommandType::SetProperty && t != CommandType::SetOverride) || !same_fields(a.batch[i], b.batch[i])) return false;
    }
    return true;
}
}  // namespace

bool covers(const Command& wide, const Command& narrow) {
    if (wide.type != CommandType::Batch || narrow.type != CommandType::Batch || narrow.batch.empty() || wide.batch.size() <= narrow.batch.size()) return false;
    std::set<std::tuple<CommandType, LocalId, std::string_view>> sets;
    for (const Command& c : wide.batch) if (c.type != CommandType::SetProperty && c.type != CommandType::SetOverride) return false; else sets.emplace(c.type, c.target, c.name);
    return std::ranges::all_of(narrow.batch, [&](const Command& c) { return sets.contains({c.type, c.target, c.name}); });
}
namespace {
std::atomic<std::uint64_t> g_step_ids{0};
// The heap a value holds, by its strings, elements and members.
std::size_t heap_bytes(const core::json::Value& v) noexcept {
    switch (v.type()) {
        case core::json::Type::String: return v.as_string().size();
        case core::json::Type::Array: {
            std::size_t all = sizeof(core::json::Array) + v.as_array().size() * sizeof(core::json::Value);
            for (const core::json::Value& e : v.as_array()) all += heap_bytes(e);
            return all;
        }
        case core::json::Type::Object: {
            std::size_t all = sizeof(core::json::Object) + v.as_object().size() * sizeof(core::json::Object::value_type);
            for (const auto& [key, e] : v.as_object()) all += key.size() + heap_bytes(e);
            return all;
        }
        default: return 0;
    }
}
std::size_t heap_bytes(const Command& c) noexcept {
    std::size_t all = c.name.size() + heap_bytes(c.payload) + c.batch.size() * sizeof(Command);
    for (const Command& b : c.batch) all += heap_bytes(b);
    return all;
}
}  // namespace
std::uint64_t UndoStack::last_step_id() noexcept { return g_step_ids.load(); }
std::size_t held_bytes(const Command& command) noexcept { return sizeof(Command) + heap_bytes(command); }

std::size_t UndoStack::held(const Entry& e) noexcept {
    return sizeof(Entry) + heap_bytes(e.command) + heap_bytes(e.inverse) + e.side.size() + (e.lead != nullptr ? e.lead->bytes() : 0) + (e.effect != nullptr ? e.effect->bytes() : 0);
}

void UndoStack::recount(Entry& undo_step) noexcept {
    undo_bytes_ -= undo_step.bytes;
    undo_step.bytes = held(undo_step);
    undo_bytes_ += undo_step.bytes;
}

bool UndoStack::newest_sets_whole(LocalId target, std::string_view component) const noexcept {
    return !undo_.empty() && std::ranges::any_of(undo_.back().command.batch, [&](const Command& c) { return c.type == CommandType::SetComponent && c.target == target && c.name == component; });
}

void UndoStack::drop_oldest() noexcept {
    if (undo_.empty()) return;
    undo_bytes_ -= undo_.front().bytes;
    undo_.pop_front();
    ++dropped_;
}

bool UndoStack::drop_redo(std::uint64_t step) {
    const auto at = std::find_if(redo_.begin(), redo_.end(), [&](const Entry& e) { return e.id == step; });
    if (at == redo_.end()) return false;
    redo_bytes_ -= at->bytes;
    redo_.erase(at);
    return true;
}

Result UndoStack::apply(const Command& command, bool merge, std::shared_ptr<UndoEffect> effect) {
    Result r = scene::apply(doc_, command);
    if (r.partial) {  // half of it stands: the way back is the next undo
        ++sequence_;
        clear_redo();
        if (made_) made_();
        note(r.resolved);
        undo_.push_back(Entry{command, r.inverse, nullptr, nullptr, side_ != nullptr ? *side_ : std::string(), ++g_step_ids});
        ++steps_made_;
        recount(undo_.back());
        if (!owner_drops_ && undo_.size() > kMostSteps) drop_oldest();
    }
    if (!r.ok) return r;
    ++sequence_;
    clear_redo();
    if (made_) made_();
    note(r.resolved);
    const std::string side = side_ != nullptr ? *side_ : std::string();
    if (merge && effect == nullptr && !undo_.empty() && undo_.back().effect == nullptr && undo_.back().lead == nullptr && undo_.back().side == side && same_fields(undo_.back().command, command)) {
        undo_.back().command = command;  // the inverse of the first edit stays: one undo step for the drag
        recount(undo_.back());
        undo_.back().changed = ++g_step_ids;
        return r;
    }
    if (merge && effect == nullptr && !undo_.empty() && undo_.back().effect == nullptr && undo_.back().lead == nullptr && undo_.back().side == side && covers(command, undo_.back().command)) {
        undo_.back().inverse = cmd_batch({r.inverse, undo_.back().inverse});  // the new fields as they were, then the start of the others
        undo_.back().command = command;
        recount(undo_.back());
        undo_.back().changed = ++g_step_ids;
        return r;
    }
    const bool leads = effect != nullptr && effect->leads();
    undo_.push_back(Entry{command, r.inverse, leads ? effect : nullptr, leads ? nullptr : effect, side, ++g_step_ids});
    ++steps_made_;
    recount(undo_.back());
    if (!owner_drops_ && undo_.size() > kMostSteps) drop_oldest();
    return r;
}

Result UndoStack::apply_beside(const Command& command, std::shared_ptr<UndoEffect> effect) {
    std::deque<Entry> kept;
    kept.swap(redo_);
    Result r = apply(command, false, std::move(effect));
    if (!r.ok) { if (!r.partial) redo_.swap(kept); return r; }
    StepTouch own;
    step_touch(false, 0, own);
    const auto apart = [&](const Entry& e) {
        StepTouch later;
        later.add(e.command);
        later.add(e.inverse);
        std::string shared;
        return own.independent_of(later, shared) && later.independent_of(own, shared);
    };
    if (std::all_of(kept.begin(), kept.end(), apart)) redo_.swap(kept);
    return r;
}

namespace {
// Effects of joined steps, each group in the order of its steps; a leading one that refuses puts the ones before it back.
class JoinedEffects final : public UndoEffect, public std::enable_shared_from_this<JoinedEffects> {
public:
    std::vector<std::shared_ptr<UndoEffect>> parts;
    bool begin(bool redo, std::function<void()> then) override {
        if (ahead() != Ahead::Wanted) return false;
        start_ahead(redo, [self = shared_from_this(), redo, then = std::move(then)](bool done) { if (done) { then(); self->end_ahead(redo); } });
        return true;
    }
    Ahead ahead() const noexcept override {
        Ahead all = Ahead::Able;
        for (const auto& p : parts) { const Ahead one = p->ahead(); if (one == Ahead::Never) return one; if (one == Ahead::Wanted) all = one; }
        return all;
    }
    void start_ahead(bool redo, std::function<void(bool done)> ready) override { next_ahead(redo, 0, std::move(ready)); }
    void end_ahead(bool redo) override { for (std::size_t k = parts.size(); k-- > 0;) in_turn(redo, k).end_ahead(redo); }
    bool undo(std::string& error) override { return turn(false, error); }
    bool redo(std::string& error) override { return turn(true, error); }
    void touches(StepTouch& touch) const override { for (const auto& p : parts) p->touches(touch); }
    bool leads() const noexcept override { return !parts.empty() && parts.front()->leads(); }
    bool spent() const noexcept override { return std::any_of(parts.begin(), parts.end(), [](const auto& p) { return p->spent(); }); }
    std::size_t bytes() const noexcept override { std::size_t all = 0; for (const auto& p : parts) all += p->bytes(); return all; }
    bool writes_outside() const noexcept override { return std::any_of(parts.begin(), parts.end(), [](const auto& p) { return p->writes_outside(); }); }
    bool with_drag() const noexcept override { return std::all_of(parts.begin(), parts.end(), [](const auto& p) { return p->with_drag(); }); }

private:
    UndoEffect& in_turn(bool redo, std::size_t k) const { return *parts[redo ? k : parts.size() - 1 - k]; }
    void next_ahead(bool redo, std::size_t k, std::function<void(bool done)> ready) {
        if (k == parts.size()) { ready(true); return; }
        in_turn(redo, k).start_ahead(redo, [self = shared_from_this(), redo, k, ready = std::move(ready)](bool done) {
            if (done) { self->next_ahead(redo, k + 1, ready); return; }
            for (std::size_t back = k; back-- > 0;) self->in_turn(redo, back).end_ahead(redo);
            ready(false);
        });
    }
    bool turn(bool redo, std::string& error) {
        const std::size_t n = parts.size();
        bool all = true;
        for (std::size_t k = 0; k < n; ++k) {
            UndoEffect& part = in_turn(redo, k);
            if (redo ? part.redo(error) : part.undo(error)) continue;
            all = false;
            if (!leads()) continue;  // what only follows the document goes on
            for (std::string ignored; k-- > 0;) { UndoEffect& back = in_turn(redo, k); (void)(redo ? back.undo(ignored) : back.redo(ignored)); }
            break;
        }
        return all;
    }
};
void gather(std::vector<std::shared_ptr<UndoEffect>>& parts, std::shared_ptr<UndoEffect> effect) { if (effect != nullptr) parts.push_back(std::move(effect)); }
}  // namespace

std::shared_ptr<UndoEffect> joined_effects(std::vector<std::shared_ptr<UndoEffect>> parts) {
    if (parts.size() < 2) return parts.empty() ? nullptr : std::move(parts.front());
    auto group = std::make_shared<JoinedEffects>();
    group->parts = std::move(parts);
    return group;
}

void UndoStack::join(std::size_t count) {
    if (count < 2 || count > undo_.size()) return;
    std::vector<Command> commands, inverses;
    std::vector<std::shared_ptr<UndoEffect>> leads, effects;
    std::uint64_t changed = 0;
    for (std::size_t i = undo_.size() - count; i < undo_.size(); ++i) {
        changed = std::max(changed, undo_[i].changed);
        const auto empty = [](const Command& c) { return c.type == CommandType::Batch && c.batch.empty(); };
        if (!empty(undo_[i].command)) commands.push_back(std::move(undo_[i].command));
        if (!empty(undo_[i].inverse)) inverses.push_back(std::move(undo_[i].inverse));
        gather(leads, std::move(undo_[i].lead));
        gather(effects, std::move(undo_[i].effect));
        undo_bytes_ -= undo_[i].bytes;
    }
    std::string side = undo_.back().side;
    const std::uint64_t id = undo_.back().id;
    undo_.resize(undo_.size() - count);
    std::reverse(inverses.begin(), inverses.end());
    undo_.push_back(Entry{cmd_batch(std::move(commands)), cmd_batch(std::move(inverses)), joined_effects(std::move(leads)), joined_effects(std::move(effects)), std::move(side), id, changed});
    recount(undo_.back());
}

void UndoStack::absorb_leads(std::size_t count, const std::function<bool(UndoEffect& older, UndoEffect& newer)>& absorbs) {
    if (count < 2 || count > undo_.size() || !absorbs) return;
    Entry* older = nullptr;
    for (std::size_t i = undo_.size() - count; i < undo_.size(); ++i) {
        Entry& e = undo_[i];
        if (e.lead == nullptr) continue;
        if (older == nullptr || !absorbs(*older->lead, *e.lead)) { older = &e; continue; }
        e.lead = nullptr;
        recount(e);
        recount(*older);
        older->changed = ++g_step_ids;
    }
}

bool UndoStack::next_changes_document(bool redo) const {
    const std::deque<Entry>& s = redo ? redo_ : undo_;
    return !s.empty() && !(s.back().inverse.type == CommandType::Batch && s.back().inverse.batch.empty());
}

Result UndoStack::undo() { return turn(undo_, redo_, false); }
Result UndoStack::redo() { return turn(redo_, undo_, true); }

Result UndoStack::turn(std::deque<Entry>& from, std::deque<Entry>& to, bool redo) {
    const std::string verb = redo ? "redo" : "undo";
    if (from.empty()) { Result r; r.reason = verb + ": nothing to " + verb; return r; }
    std::size_t& from_bytes = redo ? redo_bytes_ : undo_bytes_;
    std::size_t& to_bytes = redo ? undo_bytes_ : redo_bytes_;
    Entry e = std::move(from.back());
    from.pop_back();
    from_bytes -= e.bytes;
    std::string error;
    if (e.lead != nullptr && !(redo ? e.lead->redo(error) : e.lead->undo(error))) {
        Result r;
        r.reason = verb + ": " + error;
        r.kept = !e.lead->spent();
        if (r.kept) { from_bytes += e.bytes; from.push_back(std::move(e)); }
        return r;
    }
    Result r = scene::apply(doc_, e.inverse);
    if (!r.ok) {
        // the step stays the next one, unless its files do not go back with it
        r.kept = e.lead == nullptr || (redo ? e.lead->undo(error) : e.lead->redo(error));
        r.reason = verb + " refused: " + r.reason;
        if (r.partial) { ++sequence_; note(r.resolved); e.inverse = cmd_batch({r.inverse, std::move(e.inverse)}); }
        if (r.kept) { e.bytes = held(e); from_bytes += e.bytes; from.push_back(std::move(e)); }
        return r;
    }
    ++sequence_;
    note(e.inverse);
    to.push_back(Entry{e.inverse, r.inverse, e.lead, e.effect, e.side, e.id, e.changed});
    to.back().bytes = held(to.back());
    to_bytes += to.back().bytes;
    // the document is there; a failure of the files is named in the warning and the step waits in the other stack
    if (e.effect != nullptr && !(redo ? e.effect->redo(error) : e.effect->undo(error))) r.warning = redo ? "redo: the document is redone but its files are not: " + error : "undo: the document is restored but its files are not: " + error;
    return r;
}

std::uint64_t UndoStack::step_id(bool redo, std::size_t from_top) const noexcept {
    const std::deque<Entry>& s = redo ? redo_ : undo_;
    return from_top < s.size() ? s[s.size() - 1 - from_top].id : 0;
}

std::uint64_t UndoStack::step_changed(bool redo, std::size_t from_top) const noexcept {
    const std::deque<Entry>& s = redo ? redo_ : undo_;
    return from_top < s.size() ? s[s.size() - 1 - from_top].changed : 0;
}

std::string_view UndoStack::step_side(bool redo, std::size_t from_top) const noexcept JAGE_LIFETIMEBOUND {
    const std::deque<Entry>& s = redo ? redo_ : undo_;
    return from_top < s.size() ? std::string_view(s[s.size() - 1 - from_top].side) : std::string_view();
}

std::string_view UndoStack::step_title(bool redo, std::size_t from_top) const noexcept JAGE_LIFETIMEBOUND {
    const std::deque<Entry>& s = redo ? redo_ : undo_;
    if (from_top >= s.size()) return {};
    const Entry& e = s[s.size() - 1 - from_top];
    const UndoEffect* effect = e.effect != nullptr ? e.effect.get() : e.lead.get();
    return effect != nullptr ? effect->title() : std::string_view();
}

std::string_view UndoStack::step_name(bool redo, std::size_t from_top) const noexcept {
    if (const std::string_view title = step_title(redo, from_top); !title.empty()) return title;
    const std::deque<Entry>& s = redo ? redo_ : undo_;
    if (from_top >= s.size()) return {};
    const Command* c = &s[s.size() - 1 - from_top].command;
    while (c->type == CommandType::Batch && !c->batch.empty()) c = &c->batch.front();
    return command_name(c->type);
}

void UndoStack::step_touch(bool redo, std::size_t from_top, StepTouch& out) const {
    const std::deque<Entry>& s = redo ? redo_ : undo_;
    if (from_top >= s.size()) return;
    out.add(s[s.size() - 1 - from_top].command);
    out.add(s[s.size() - 1 - from_top].inverse);
    for (const auto& effect : {s[s.size() - 1 - from_top].lead, s[s.size() - 1 - from_top].effect}) if (effect != nullptr) { effect->touches(out); out.outside = out.outside || effect->writes_outside(); out.apart = out.apart || !effect->with_drag(); }
}

void UndoStack::raise(bool redo, std::vector<std::size_t> from_top) {
    std::deque<Entry>& s = redo ? redo_ : undo_;
    std::sort(from_top.begin(), from_top.end(), std::greater<>());
    std::vector<Entry> raised;
    for (const std::size_t at : from_top) if (at < s.size()) raised.push_back(std::move(s[s.size() - 1 - at]));
    const std::size_t size = s.size();
    for (const std::size_t at : from_top) if (at < size) s.erase(s.end() - 1 - static_cast<std::ptrdiff_t>(at));  // the oldest first: the newer keep their places
    for (Entry& e : raised) s.push_back(std::move(e));
}

namespace {
void touch_subtree(const core::json::Value& entity, std::vector<std::string>& out) {
    if (entity.type() != core::json::Type::Object) return;
    if (const core::json::Value* id = entity.find("id"); id != nullptr && id->type() == core::json::Type::String) out.push_back(id->as_string());
    if (const core::json::Value* children = entity.find("children"); children != nullptr && children->type() == core::json::Type::Array)
        for (const core::json::Value& c : children->as_array()) touch_subtree(c, out);
}
}  // namespace

void StepTouch::add(const Command& c) {
    switch (c.type) {
        case CommandType::Batch: for (const Command& x : c.batch) add(x); return;
        case CommandType::SetSingleton: case CommandType::RemoveSingleton: changed.push_back("#" + c.name); return;
        case CommandType::SetBounds: changed.push_back("#bounds"); return;
        case CommandType::DestroyEntity: destroyed.push_back(c.target.str()); break;
        case CommandType::CreateEntity: touch_subtree(c.payload, changed); if (c.parent.valid()) used.push_back(c.parent.str()); break;
        case CommandType::InstantiatePrefab: case CommandType::Reparent: if (c.parent.valid()) used.push_back(c.parent.str()); break;
        default: break;
    }
    if (c.target.valid()) changed.push_back(c.target.str());
}

bool StepTouch::independent_of(const StepTouch& later, std::string& shared) const {
    const auto meets = [&](const std::vector<std::string>& a, const std::vector<std::string>& b) {
        for (const std::string& x : a) if (std::find(b.begin(), b.end(), x) != b.end()) { shared = x; return true; }
        return false;
    };
    if (outside && later.outside) { shared = "the same files"; return false; }
    return !meets(changed, later.changed) && !meets(changed, later.used) && !meets(used, later.destroyed);
}

struct UndoStack::Journal {
    std::string path;
    std::mutex mutex;
    struct Item { std::string entry, to; };  // neither: the file begins again; `to`: it goes on there
    std::vector<Item> waiting;
    bool writing = false;

    static void add(const std::shared_ptr<Journal>& j, std::string entry, std::string to = {}) {
        {
            const std::lock_guard lock(j->mutex);
            j->waiting.push_back({std::move(entry), std::move(to)});
            if (std::exchange(j->writing, true)) return;
        }
        if (!jobs::started()) { j->write(); return; }
        jobs::JobDesc d;
        d.name = "scene.journal";
        d.subsystem = "scene";
        d.background = true;
        d.fn = [j] { j->write(); };
        jobs::run(std::move(d));
    }
    void write() {
        platform::AppendFile file;  // queued work must open its own file after the folder check
        for (;;) {
            std::vector<Item> now;
            {
                const std::lock_guard lock(mutex);
                now.swap(waiting);
                if (now.empty()) { writing = false; return; }
            }
            for (Item& e : now) {
                if (!e.to.empty()) {
                    file.close();
                    if (!platform::rename(path, e.to)) (void)platform::remove_file(e.to);
                    path = std::move(e.to);
                }
                else if (e.entry.empty()) { file.close(); (void)platform::remove_file(path); }
                else if (file.is_open() || file.open(path)) (void)file.write(e.entry);
            }
        }
    }
};

void UndoStack::set_journal(std::string_view file) {
    journal_ = std::string(file);
    journal_bytes_ = 0;
    journal_file_ = std::make_shared<Journal>();
    journal_file_->path = journal_;
}

void UndoStack::move_journal(std::string_view file) {
    if (journal_file_ == nullptr) { set_journal(file); return; }
    if (journal_ == file) return;
    journal_ = std::string(file);
    Journal::add(journal_file_, {}, journal_);
}

void UndoStack::note(const Command& command) {
    constexpr std::uint64_t kMostBytes = 64ull << 20;
    if (journal_.empty() || (journal_bytes_ > kMostBytes && !saving_)) return;
    // one command per line: the writer is multi-line, so the journal separates entries with a marker line
    std::string entry = core::json::write(command.to_json()) + "\n---\n";
    if (saving_) since_save_ += entry;  // the journal after the save begins with these, whatever the full one still took
    if (journal_bytes_ > kMostBytes) return;
    journal_bytes_ += entry.size();
    Journal::add(journal_file_, std::move(entry));
    if (journal_bytes_ > kMostBytes) core::emit(core::Severity::Warning, "scene", "the undo journal " + journal_ + " holds 64 MiB and takes no more edits until the scene is saved");
}

void UndoStack::begin_save() {
    saving_ = true;
    since_save_.clear();
}

void UndoStack::end_save(bool saved) {
    if (!std::exchange(saving_, false)) return;
    std::string since = std::exchange(since_save_, {});
    if (!saved) return;
    restart_journal();
    if (since.empty() || journal_.empty()) return;
    journal_bytes_ = since.size();
    Journal::add(journal_file_, std::move(since));
}

void UndoStack::restart_journal() {
    journal_bytes_ = 0;
    if (!journal_.empty()) Journal::add(journal_file_, {});
}

bool replay_journal(Document& doc, std::string_view file, std::size_t& applied, std::string& error) {
    applied = 0;
    std::string text;
    if (!platform::read_text(file, text)) { error = "journal: cannot read"; return false; }
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t end = text.find("\n---\n", pos);
        if (end == std::string::npos) end = text.size();
        const std::string_view entry(text.data() + pos, end - pos);
        pos = end + 5;
        if (entry.find_first_not_of(" \n\r\t") == std::string_view::npos) continue;
        core::json::Value v;
        core::json::ParseError perr;
        if (!core::json::parse(entry, v, perr)) { error = "journal: malformed entry " + std::to_string(applied + 1) + ": " + perr.message; return false; }
        Command c;
        if (!Command::from_json(v, c, error)) return false;
        as_recorded(c);
        const Result r = apply(doc, c);
        if (!r.ok) { error = "journal: entry " + std::to_string(applied + 1) + " refused: " + r.reason; return false; }
        ++applied;
    }
    return true;
}

}  // namespace jage::scene
