#include "jage/editor/inspector_ops.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "collider_check.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/prefab_ops.hpp"
#include "jage/editor/session.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/schema.hpp"

namespace jage::editor {
namespace {

// Where the cards a person may order begin: behind Transform, which stays first.
std::size_t first_free(const std::vector<std::string>& order) { return !order.empty() && order.front() == "Transform" ? 1 : 0; }
using core::json::Array;
using core::json::Object;
using core::json::Value;

struct ComponentClipboard final : CommandState {
    std::string type;
    Value value;
    ComponentClipboard(std::string t, Value v) : type(std::move(t)), value(std::move(v)) {}
};

struct PropertyClipboard final : CommandState {
    std::string type;
    std::string field;
    schema::Kind kind = schema::Kind::F32;
    Value value;
    PropertyClipboard(std::string t, std::string f, schema::Kind k, Value v) : type(std::move(t)), field(std::move(f)), kind(k), value(std::move(v)) {}
};

Value obj(std::initializer_list<std::pair<const char*, Value>> fields) {
    Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return Value(std::move(o));
}

bool is_placement(std::string_view type) noexcept {
    return type == "Transform" || type == "AffineTransform" || type == "WorldPosition";
}

std::string component_clipboard_key(const Session& s) {
    return s.seat() != nullptr ? "component.clipboard/" + s.seat()->name : "component.clipboard";
}

std::string property_clipboard_key(const Session& s) {
    return s.seat() != nullptr ? "property.clipboard/" + s.seat()->name : "property.clipboard";
}

CommandResult with_paste_resolved(CommandResult res, const CommandArgs& a, const std::vector<scene::LocalId>& targets,
                                  const std::string* type, const Value& value) {
    if (!res.ok) return res;
    Object o = a.params.type() == core::json::Type::Object ? a.params.as_object() : Object{};
    auto erase_key = [&](std::string_view k) {
        o.erase(std::remove_if(o.begin(), o.end(), [&](const auto& kv) { return kv.first == k; }), o.end());
    };
    if (a.str("id").empty() && a.get("ids") == nullptr) {
        erase_key("id");
        Array ids;
        for (const scene::LocalId id : targets) ids.emplace_back(id.str());
        o.emplace_back("ids", Value(std::move(ids)));
    }
    if (type != nullptr) {
        erase_key("type");
        o.emplace_back("type", Value(*type));
    }
    erase_key("value");
    o.emplace_back("value", value);
    res.resolved = Value(std::move(o));
    return res;
}

bool json_eq(const Value& a, const Value& b) {
    return core::json::write_line(a) == core::json::write_line(b);
}

Value schema_defaults(const schema::Type& st) {
    return schema::to_json(st, st.defaults, scene::scene_ref_codec());
}

const Value* walk_const(const Value& v, std::string_view path) {
    const Value* cur = &v;
    std::size_t i = 0;
    while (i <= path.size()) {
        const std::size_t dot = path.find('.', i);
        const std::string key(path.substr(i, dot == std::string_view::npos ? std::string_view::npos : dot - i));
        if (key.empty()) return nullptr;
        if (cur->type() == core::json::Type::Array) {
            std::size_t idx = 0;
            const auto [end, ec] = std::from_chars(key.data(), key.data() + key.size(), idx);
            if (ec != std::errc{} || end != key.data() + key.size() || idx >= cur->as_array().size()) return nullptr;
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

Value* walk_mut(Value& v, std::string_view path) {
    Value* cur = &v;
    std::size_t i = 0;
    while (i <= path.size()) {
        const std::size_t dot = path.find('.', i);
        const std::string key(path.substr(i, dot == std::string_view::npos ? std::string_view::npos : dot - i));
        if (key.empty()) return nullptr;
        if (cur->type() == core::json::Type::Array) {
            std::size_t idx = 0;
            const auto [end, ec] = std::from_chars(key.data(), key.data() + key.size(), idx);
            if (ec != std::errc{} || end != key.data() + key.size() || idx >= cur->as_array().size()) return nullptr;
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

// Resolves a dotted field path against a schema type, returning the leaf Field and whether an array element was indexed.
const schema::Field* resolve_schema_field(const schema::Type& root_type, std::string_view path, bool& indexed_element) {
    indexed_element = false;
    schema::KeyedPath key;
    if (schema::keyed_path(root_type, path, key)) {
        if (key.member.empty()) { indexed_element = true; return key.list; }
        return resolve_schema_field(*schema::find_type(key.list->type), key.member, indexed_element);
    }
    const schema::Type* cur_type = &root_type;
    const schema::Field* cur_field = nullptr;
    std::size_t i = 0;
    while (i <= path.size()) {
        const std::size_t dot = path.find('.', i);
        const std::string_view seg = path.substr(i, dot == std::string_view::npos ? std::string_view::npos : dot - i);
        if (seg.empty()) return nullptr;
        if (cur_field != nullptr && (cur_field->kind == schema::Kind::Buffer || cur_field->count > 1) && !indexed_element) {
            std::size_t idx = 0;
            const auto [end, ec] = std::from_chars(seg.data(), seg.data() + seg.size(), idx);
            if (ec != std::errc{} || end != seg.data() + seg.size()) return nullptr;
            indexed_element = true;
            if (dot == std::string_view::npos) return cur_field;
            if (cur_field->element != schema::Kind::Struct || cur_field->type == 0) return nullptr;
            cur_type = schema::find_type(cur_field->type);
            if (cur_type == nullptr) return nullptr;
            cur_field = nullptr;
            indexed_element = false;
            i = dot + 1;
            continue;
        }
        if (cur_type == nullptr) return nullptr;
        cur_field = nullptr; for (const schema::Field& fl : cur_type->fields) { if (fl.name == seg) { cur_field = &fl; break; } }
        if (cur_field == nullptr) return nullptr;
        indexed_element = false;
        if (dot == std::string_view::npos) return cur_field;
        if (cur_field->kind == schema::Kind::Struct && cur_field->type != 0) {
            cur_type = schema::find_type(cur_field->type);
            cur_field = nullptr;
        } else if (cur_field->kind != schema::Kind::Buffer && cur_field->count <= 1) {
            return nullptr;
        }
        i = dot + 1;
    }
    return cur_field;
}

bool json_matches_kind(schema::Kind kind, const Value& v) {
    auto all_nums = [](const Value& a, std::size_t n) {
        if (a.type() != core::json::Type::Array || a.as_array().size() != n) return false;
        for (const Value& x : a.as_array()) if (!x.is_number()) return false;
        return true;
    };
    switch (kind) {
        case schema::Kind::Bool: return v.type() == core::json::Type::Bool;
        case schema::Kind::I8: case schema::Kind::I16: case schema::Kind::I32: case schema::Kind::I64:
        case schema::Kind::U8: case schema::Kind::U16: case schema::Kind::U32: case schema::Kind::U64:
        case schema::Kind::F32: case schema::Kind::F64:
            return v.is_number();
        case schema::Kind::Enum:
            return v.is_number() || v.type() == core::json::Type::String;
        case schema::Kind::Vec2: return all_nums(v, 2);
        case schema::Kind::Vec3: case schema::Kind::Vec3d: return all_nums(v, 3);
        case schema::Kind::Vec4: case schema::Kind::Quat: case schema::Kind::Quatd: case schema::Kind::Color:
            return all_nums(v, 4);
        case schema::Kind::StringId: case schema::Kind::AssetRef: case schema::Kind::EntityRef:
        case schema::Kind::LocalizedString: case schema::Kind::LocalizedAsset:
            return v.type() == core::json::Type::String;
        case schema::Kind::Struct: return v.type() == core::json::Type::Object;
        case schema::Kind::Buffer:
            return v.type() == core::json::Type::Array;
    }
    return false;
}

bool value_compatible_with_field(std::string_view type, std::string_view field, const Value& val) {
    const schema::ReadScope read("scene");
    const schema::Type* st = schema::find_type(type);
    if (st == nullptr) return false;
    bool indexed = false;
    const schema::Field* sf = resolve_schema_field(*st, field, indexed);
    if (sf == nullptr) return false;
    if (sf->read_only) return false;
    if (!indexed && (sf->kind == schema::Kind::Buffer || sf->count > 1)) {
        if (val.type() != core::json::Type::Array) return false;
    } else if (indexed && sf->kind == schema::Kind::Buffer) {
        if (!json_matches_kind(sf->element, val)) return false;
    } else if (!json_matches_kind(sf->kind, val)) {
        return false;
    }
    Value probe = schema_defaults(*st);
    Value* slot = walk_mut(probe, field);
    schema::KeyedPath key;
    if (schema::keyed_path(*st, field, key)) {
        std::string error;
        if (!schema::set_keyed(probe, key, val, scene::scene_ref_codec(), error)) return false;
    } else if (slot == nullptr) {
        // Indexed element into an empty default buffer: validate by placing one element in the buffer.
        const std::size_t dot = field.rfind('.');
        if (!indexed || dot == std::string_view::npos) return true;
        Value* arr = walk_mut(probe, field.substr(0, dot));
        if (arr == nullptr || arr->type() != core::json::Type::Array) return false;
        arr->as_array().push_back(val);
    } else {
        *slot = val;
    }
    std::vector<std::uint8_t> storage(st->size);
    if (st->copy != nullptr) st->copy(storage.data(), st->defaults);
    else std::memcpy(storage.data(), st->defaults, st->size);
    std::vector<schema::Issue> issues;
    (void)schema::from_json(*st, probe, storage.data(), issues, scene::scene_ref_codec());
    if (st->destroy != nullptr) st->destroy(storage.data());
    for (const schema::Issue& iss : issues) if (iss.error) return false;
    return true;
}

std::vector<scene::LocalId> resolve_targets(const CommandArgs& a, Session& s) {
    std::vector<scene::LocalId> out;
    if (const Value* arr = a.get("ids"); arr != nullptr && arr->type() == core::json::Type::Array) {
        for (const Value& v : arr->as_array()) {
            if (v.type() != core::json::Type::String) return {};
            const scene::LocalId id = scene::LocalId::parse(v.as_string());
            if (id.valid() && std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
        }
        return out;
    }
    if (const std::string single = a.str("id"); !single.empty()) {
        const scene::LocalId id = scene::LocalId::parse(single);
        if (id.valid()) out.push_back(id);
        return out;
    }
    if (!s.selection().empty()) return s.selection();
    if (s.primary().valid()) out.push_back(s.primary());
    return out;
}

scene::LocalId resolve_single_target(const CommandArgs& a, Session& s) {
    if (const std::string single = a.str("id"); !single.empty()) return scene::LocalId::parse(single);
    return s.primary();
}

std::map<std::string, Value> effective_components(const Session& s, const scene::Entity& e,
                                                  std::map<std::string, Value>* baseline = nullptr) {
    if (e.prefab != nullptr) return prefab_effective_root_components(s, e, baseline);
    if (baseline != nullptr) baseline->clear();
    return e.components;
}

void append_component_values_update(const Session& s, const scene::Entity& e, const std::string& type,
                                    const Value& new_val, std::vector<scene::Command>& batch) {
    if (e.prefab == nullptr || e.components.contains(type) || is_placement(type) || s.playing()) {
        batch.push_back(scene::cmd_set_component(e.id, type, new_val));
        return;
    }
    std::map<std::string, Value> baseline;
    (void)prefab_effective_root_components(s, e, &baseline);
    const auto bit = baseline.find(type);
    if (bit == baseline.end() || new_val.type() != core::json::Type::Object || bit->second.type() != core::json::Type::Object) {
        batch.push_back(scene::cmd_set_component(e.id, type, new_val));
        return;
    }
    for (const auto& [k, fv] : new_val.as_object()) {
        const std::string ov_path = type + "/" + k;
        const Value* bv = bit->second.find(k);
        const bool has_ov = std::any_of(e.prefab->overrides.begin(), e.prefab->overrides.end(),
                                        [&](const scene::Override& o) { return o.path == ov_path; });
        if (bv != nullptr && json_eq(*bv, fv)) {
            if (has_ov) batch.push_back(scene::cmd_clear_override(e.id, ov_path));
        } else {
            batch.push_back(scene::cmd_set_override(e.id, ov_path, fv));
        }
    }
}

bool append_single_property_update(Session& s, const scene::Entity& e, std::string_view type,
                                   std::string_view field, const Value& new_val,
                                   std::vector<scene::Command>& batch, std::string& error) {
    FieldValues fields{{std::string(field), new_val}};
    append_shape_fields(s, *s.inspected_document(), e.id, type, fields);
    for (const auto& [name, value] : fields) {
        // in Play the play document's entity takes the value itself
        if (!s.playing() && prefab_build_property_set_commands(s, e.id, type, name, value, batch, error)) {
            if (!error.empty()) return false;
        } else if (s.playing() || e.components.contains(std::string(type))) {
            batch.push_back(scene::cmd_set_property(e.id, type, name, value));
        }
    }
    return true;
}

CommandResult apply_batch(Session& s, std::vector<scene::Command> batch, Value out) {
    if (batch.empty()) return CommandResult::fail("nothing to change");
    const scene::Command cmd = batch.size() == 1 ? std::move(batch.front()) : scene::cmd_batch(std::move(batch));
    const scene::Result r = s.apply(cmd);
    if (!r.ok) return CommandResult::fail(r.reason);
    return CommandResult::success(std::move(out));
}

CommandResult component_copy(Session& s, const CommandArgs& a) {
    OpenDocument* active = s.active();
    if (active == nullptr) return CommandResult::fail("no active scene");
    const std::string type = a.str("type");
    if (type.empty()) return CommandResult::fail("component type is required");
    const scene::LocalId id = resolve_single_target(a, s);
    const scene::Entity* e = s.inspected_document()->find(id);
    if (e == nullptr) return CommandResult::fail("no entity selected");

    const std::map<std::string, Value> eff = effective_components(s, *e);
    const auto it = eff.find(type);
    if (it == eff.end()) return CommandResult::fail("entity does not have component " + type);

    auto clip = std::make_unique<ComponentClipboard>(type, it->second);
    s.command_state(component_clipboard_key(s)) = std::move(clip);

    Object out;
    out.emplace_back("id", Value(id.str()));
    out.emplace_back("type", Value(type));
    out.emplace_back("value", it->second);
    return CommandResult::success(Value(std::move(out)));
}

CommandResult component_paste_new(Session& s, const CommandArgs& a) {
    OpenDocument* active = s.active();
    if (active == nullptr) return CommandResult::fail("no active scene");
    std::string paste_type;
    Value paste_value;
    if (const Value* given = a.get("value"); given != nullptr) {
        paste_type = a.str("type");
        if (paste_type.empty()) return CommandResult::fail("component type is required with value");
        if (given->type() != core::json::Type::Object) return CommandResult::fail("component value must be an object");
        paste_value = *given;
    } else {
        const auto* clip = static_cast<const ComponentClipboard*>(s.command_state(component_clipboard_key(s)).get());
        if (clip == nullptr || clip->type.empty()) return CommandResult::fail("no component copied");
        if (const std::string requested = a.str("type"); !requested.empty() && requested != clip->type) {
            return CommandResult::fail("copied component is " + clip->type + ", not " + requested);
        }
        paste_type = clip->type;
        paste_value = clip->value;
    }

    const std::vector<scene::LocalId> targets = resolve_targets(a, s);
    if (targets.empty()) return CommandResult::fail("no entity selected");

    std::vector<scene::Command> batch;
    Array pasted_ids;
    for (const scene::LocalId id : targets) {
        const scene::Entity* e = s.inspected_document()->find(id);
        if (e == nullptr) continue;
        const std::map<std::string, Value> eff = effective_components(s, *e);
        if (eff.contains(paste_type)) continue;
        batch.push_back(scene::cmd_set_component(id, paste_type, paste_value));
        pasted_ids.emplace_back(id.str());
    }
    if (batch.empty()) return CommandResult::fail("all selected entities already have " + paste_type + ": use component.paste_values");

    Object out;
    out.emplace_back("type", Value(paste_type));
    out.emplace_back("pasted", Value(static_cast<std::int64_t>(pasted_ids.size())));
    out.emplace_back("ids", Value(std::move(pasted_ids)));
    return with_paste_resolved(apply_batch(s, std::move(batch), Value(std::move(out))), a, targets, &paste_type, paste_value);
}

CommandResult component_paste_values(Session& s, const CommandArgs& a) {
    OpenDocument* active = s.active();
    if (active == nullptr) return CommandResult::fail("no active scene");
    std::string paste_type;
    Value paste_value;
    if (const Value* given = a.get("value"); given != nullptr) {
        paste_type = a.str("type");
        if (paste_type.empty()) return CommandResult::fail("component type is required with value");
        if (given->type() != core::json::Type::Object) return CommandResult::fail("component value must be an object");
        paste_value = *given;
    } else {
        const auto* clip = static_cast<const ComponentClipboard*>(s.command_state(component_clipboard_key(s)).get());
        if (clip == nullptr || clip->type.empty()) return CommandResult::fail("no component copied");
        const std::string requested = a.str("type");
        if (!requested.empty() && requested != clip->type) {
            return CommandResult::fail("copied component is " + clip->type + ", not " + requested);
        }
        paste_type = clip->type;
        paste_value = clip->value;
    }
    const std::vector<scene::LocalId> targets = resolve_targets(a, s);
    if (targets.empty()) return CommandResult::fail("no entity selected");

    std::vector<scene::Command> batch;
    Array updated_ids;
    for (const scene::LocalId id : targets) {
        const scene::Entity* e = s.inspected_document()->find(id);
        if (e == nullptr) continue;
        const std::map<std::string, Value> eff = effective_components(s, *e);
        if (!eff.contains(paste_type)) continue;
        const std::size_t before = batch.size();
        append_component_values_update(s, *e, paste_type, paste_value, batch);
        if (batch.size() > before) updated_ids.emplace_back(id.str());
    }
    if (batch.empty()) return CommandResult::fail("no selected entity has changes to paste for " + paste_type);

    Object out;
    out.emplace_back("type", Value(paste_type));
    out.emplace_back("updated", Value(static_cast<std::int64_t>(updated_ids.size())));
    out.emplace_back("ids", Value(std::move(updated_ids)));
    return with_paste_resolved(apply_batch(s, std::move(batch), Value(std::move(out))), a, targets, &paste_type, paste_value);
}

CommandResult component_reset(Session& s, const CommandArgs& a) {
    OpenDocument* active = s.active();
    if (active == nullptr) return CommandResult::fail("no active scene");
    const std::string type = a.str("type");
    if (type.empty()) return CommandResult::fail("component type is required");

    Value defaults;
    {
        const schema::ReadScope read("scene");
        const schema::Type* st = schema::find_type(type);
        if (st == nullptr || !st->is_component) return CommandResult::fail("unknown component type: " + type);
        defaults = schema_defaults(*st);
    }

    const std::vector<scene::LocalId> targets = resolve_targets(a, s);
    if (targets.empty()) return CommandResult::fail("no entity selected");

    std::vector<scene::Command> batch;
    Array reset_ids;
    for (const scene::LocalId id : targets) {
        const scene::Entity* e = s.inspected_document()->find(id);
        if (e == nullptr) continue;
        const std::map<std::string, Value> eff = effective_components(s, *e);
        if (!eff.contains(type)) continue;
        const std::size_t before = batch.size();
        append_component_values_update(s, *e, type, defaults, batch);
        if (batch.size() > before) reset_ids.emplace_back(id.str());
    }
    if (batch.empty()) return CommandResult::fail("no selected entity has component " + type + " to reset");

    Object out;
    out.emplace_back("type", Value(type));
    out.emplace_back("reset", Value(static_cast<std::int64_t>(reset_ids.size())));
    out.emplace_back("ids", Value(std::move(reset_ids)));
    return apply_batch(s, std::move(batch), Value(std::move(out)));
}

CommandResult component_move(Session& s, const CommandArgs& a, int delta) {
    OpenDocument* active = s.active();
    if (active == nullptr) return CommandResult::fail("no active scene");
    const std::string type = a.str("type");
    if (type.empty()) return CommandResult::fail("component type is required");

    const std::vector<scene::LocalId> targets = resolve_targets(a, s);
    if (targets.empty()) return CommandResult::fail("no entity selected");

    std::vector<scene::Command> batch;
    Array moved_ids;
    std::vector<std::string> last_order;
    for (const scene::LocalId id : targets) {
        const scene::Entity* e = s.inspected_document()->find(id);
        if (e == nullptr) continue;
        std::vector<std::string> order = inspector_component_order(s, *e);
        const auto it = std::find(order.begin(), order.end(), type);
        if (it == order.end()) continue;
        const std::size_t idx = static_cast<std::size_t>(it - order.begin());
        if (type == "Transform" || (delta < 0 && idx <= first_free(order))) continue;
        if (delta > 0 && idx + 1 >= order.size()) continue;
        std::swap(order[idx], order[delta < 0 ? idx - 1 : idx + 1]);
        last_order = order;
        batch.push_back(scene::cmd_reorder_components(id, std::move(order)));
        moved_ids.emplace_back(id.str());
    }
    if (batch.empty()) return CommandResult::fail("cannot move " + type + (delta < 0 ? " up" : " down"));

    Array order_arr;
    for (const std::string& t : last_order) order_arr.emplace_back(t);
    Object out;
    out.emplace_back("type", Value(type));
    out.emplace_back("direction", Value(delta < 0 ? "up" : "down"));
    out.emplace_back("moved", Value(static_cast<std::int64_t>(moved_ids.size())));
    out.emplace_back("ids", Value(std::move(moved_ids)));
    out.emplace_back("order", Value(std::move(order_arr)));
    return apply_batch(s, std::move(batch), Value(std::move(out)));
}

CommandResult component_move_up(Session& s, const CommandArgs& a) { return component_move(s, a, -1); }
CommandResult component_move_down(Session& s, const CommandArgs& a) { return component_move(s, a, +1); }

CommandResult property_copy(Session& s, const CommandArgs& a) {
    OpenDocument* active = s.active();
    if (active == nullptr) return CommandResult::fail("no active scene");
    const std::string type = a.str("type");
    const std::string field = a.str("field");
    if (type.empty() || field.empty()) return CommandResult::fail("type and field are required");
    const scene::LocalId id = resolve_single_target(a, s);
    const scene::Entity* e = s.inspected_document()->find(id);
    if (e == nullptr) return CommandResult::fail("no entity selected");

    const std::map<std::string, Value> eff = effective_components(s, *e);
    const auto it = eff.find(type);
    if (it == eff.end()) return CommandResult::fail("entity does not have component " + type);
    const auto* owner = schema::find_type(type);
    schema::KeyedPath key;
    const Value* val = owner != nullptr && schema::keyed_path(*owner, field, key) ? schema::keyed_value(it->second, key) : walk_const(it->second, field);
    if (val == nullptr) return CommandResult::fail("no field " + field + " in " + type);

    schema::Kind kind = schema::Kind::F32;
    {
        const schema::ReadScope read("scene");
        if (const schema::Type* st = schema::find_type(type)) {
            bool indexed = false;
            if (const schema::Field* sf = resolve_schema_field(*st, field, indexed)) {
                kind = indexed && sf->kind == schema::Kind::Buffer ? sf->element : sf->kind;
            }
        }
    }

    auto clip = std::make_unique<PropertyClipboard>(type, field, kind, *val);
    s.command_state(property_clipboard_key(s)) = std::move(clip);

    Object out;
    out.emplace_back("id", Value(id.str()));
    out.emplace_back("type", Value(type));
    out.emplace_back("field", Value(field));
    out.emplace_back("value", *val);
    return CommandResult::success(Value(std::move(out)));
}

CommandResult property_paste(Session& s, const CommandArgs& a) {
    OpenDocument* active = s.active();
    if (active == nullptr) return CommandResult::fail("no active scene");
    const std::string type = a.str("type");
    const std::string field = a.str("field");
    if (type.empty() || field.empty()) return CommandResult::fail("type and field are required");

    Value paste_val;
    if (const Value* given = a.get("value"); given != nullptr) {
        if (!value_compatible_with_field(type, field, *given)) {
            return CommandResult::fail("value is incompatible with " + type + "/" + field);
        }
        paste_val = *given;
    } else {
        const auto* clip = static_cast<const PropertyClipboard*>(s.command_state(property_clipboard_key(s)).get());
        if (clip == nullptr || clip->type.empty()) return CommandResult::fail("no property value copied");
        if (!value_compatible_with_field(type, field, clip->value)) {
            return CommandResult::fail("copied value from " + clip->type + "/" + clip->field + " is incompatible with " + type + "/" + field);
        }
        paste_val = clip->value;
    }

    const std::vector<scene::LocalId> targets = resolve_targets(a, s);
    if (targets.empty()) return CommandResult::fail("no entity selected");

    std::vector<scene::Command> batch;
    Array pasted_ids;
    std::string err;
    for (const scene::LocalId id : targets) {
        const scene::Entity* e = s.inspected_document()->find(id);
        if (e == nullptr) continue;
        const std::size_t before = batch.size();
        if (!append_single_property_update(s, *e, type, field, paste_val, batch, err)) return CommandResult::fail(err);
        if (batch.size() > before) pasted_ids.emplace_back(id.str());
    }
    if (batch.empty()) return CommandResult::fail("no selected entity has component " + type);

    Object out;
    out.emplace_back("type", Value(type));
    out.emplace_back("field", Value(field));
    out.emplace_back("pasted", Value(static_cast<std::int64_t>(pasted_ids.size())));
    out.emplace_back("value", paste_val);
    return with_paste_resolved(apply_batch(s, std::move(batch), Value(std::move(out))), a, targets, nullptr, paste_val);
}

CommandResult property_reset(Session& s, const CommandArgs& a) {
    OpenDocument* active = s.active();
    if (active == nullptr) return CommandResult::fail("no active scene");
    const std::string type = a.str("type");
    const std::string field = a.str("field");
    if (type.empty() || field.empty()) return CommandResult::fail("type and field are required");

    Value default_val;
    {
        const schema::ReadScope read("scene");
        const schema::Type* st = schema::find_type(type);
        if (st == nullptr || !st->is_component) return CommandResult::fail("unknown component type: " + type);
        const Value defs = schema_defaults(*st);
        schema::KeyedPath key;
        Value entry;
        const Value* dv = walk_const(defs, field);
        if (schema::keyed_path(*st, field, key)) {
            entry = schema_defaults(*schema::find_type(key.list->type));
            entry.set(key.list->keyed, key.key);
            dv = key.member.empty() ? &entry : walk_const(entry, key.member);
        }
        if (dv == nullptr) return CommandResult::fail("no default for field " + field + " in " + type);
        default_val = *dv;
    }

    const std::vector<scene::LocalId> targets = resolve_targets(a, s);
    if (targets.empty()) return CommandResult::fail("no entity selected");

    std::vector<scene::Command> batch;
    Array reset_ids;
    std::string err;
    for (const scene::LocalId id : targets) {
        const scene::Entity* e = s.inspected_document()->find(id);
        if (e == nullptr) continue;
        const std::size_t before = batch.size();
        if (!append_single_property_update(s, *e, type, field, default_val, batch, err)) return CommandResult::fail(err);
        if (batch.size() > before) reset_ids.emplace_back(id.str());
    }
    if (batch.empty()) return CommandResult::fail("no selected entity has component " + type);

    Object out;
    out.emplace_back("type", Value(type));
    out.emplace_back("field", Value(field));
    out.emplace_back("reset", Value(static_cast<std::int64_t>(reset_ids.size())));
    out.emplace_back("value", default_val);
    return apply_batch(s, std::move(batch), Value(std::move(out)));
}

constexpr CommandParam kCompCopy[] = {
    {"type", "string", "component type name", true},
    {"id", "string", "entity local id (default: primary selection)", false},
};
constexpr CommandParam kCompPasteNew[] = {
    {"type", "string", "component type name when pasting an explicit value", false},
    {"value", "object", "explicit component value (default: component clipboard)", false},
    {"id", "string", "target entity local id", false},
    {"ids", "array", "target entity local ids (default: current selection)", false},
};
constexpr CommandParam kCompPasteValues[] = {
    {"type", "string", "component type name (required with value; must match clipboard if omitted)", false},
    {"value", "object", "explicit component value (default: component clipboard)", false},
    {"id", "string", "target entity local id", false},
    {"ids", "array", "target entity local ids (default: current selection)", false},
};
constexpr CommandParam kCompTarget[] = {
    {"type", "string", "component type name", true},
    {"id", "string", "target entity local id", false},
    {"ids", "array", "target entity local ids (default: current selection)", false},
};
constexpr CommandParam kPropCopy[] = {
    {"type", "string", "component type name", true},
    {"field", "string", "dotted field path", true},
    {"id", "string", "entity local id (default: primary selection)", false},
};
constexpr CommandParam kPropPaste[] = {
    {"type", "string", "component type name", true},
    {"field", "string", "dotted field path", true},
    {"value", "any", "explicit property value (default: property clipboard)", false},
    {"id", "string", "target entity local id", false},
    {"ids", "array", "target entity local ids (default: current selection)", false},
};
constexpr CommandParam kPropTarget[] = {
    {"type", "string", "component type name", true},
    {"field", "string", "dotted field path", true},
    {"id", "string", "target entity local id", false},
    {"ids", "array", "target entity local ids (default: current selection)", false},
};

}  // namespace

std::vector<std::string> inspector_component_order(const Session& s, const scene::Entity& entity) {
    const std::map<std::string, Value> eff = effective_components(s, entity);
    std::vector<std::string> out;
    std::set<std::string> seen;
    // the place in the world comes first, whatever the stored order
    if (eff.contains("Transform") && seen.insert("Transform").second) out.emplace_back("Transform");
    for (const std::string& t : entity.component_order) {
        if (eff.contains(t) && seen.insert(t).second) out.push_back(t);
    }
    for (const auto& [t, _] : eff) {
        if (seen.insert(t).second) out.push_back(t);
    }
    return out;
}

std::string inspector_clipboard_component_type(const Session& s) {
    const auto* clip = static_cast<const ComponentClipboard*>(s.find_command_state(component_clipboard_key(s)));
    return clip != nullptr ? clip->type : std::string();
}

bool inspector_clipboard_property_compatible(const Session& s, std::string_view type, std::string_view field) {
    const auto* clip = static_cast<const PropertyClipboard*>(s.find_command_state(property_clipboard_key(s)));
    if (clip == nullptr || clip->type.empty()) return false;
    return value_compatible_with_field(type, field, clip->value);
}

std::vector<ui::MenuItem> inspector_play_menu_items(Session& s, const std::vector<scene::LocalId>& ids, std::string_view type, std::string_view field) {
    if (s.play_document() == nullptr) return {};
    std::size_t changed = 0, kept = 0;
    const auto count = [&](scene::LocalId id) { const Session::PlayMarks m = s.play_marks(id, type, field); changed += m.changed; kept += m.kept; };
    if (ids.empty()) count({});
    Array id_arr;
    for (const scene::LocalId id : ids) { count(id); id_arr.emplace_back(id.str()); }
    const bool keep = changed == 0 || kept < changed;
    Object args{{"type", Value(std::string(type))}, {"on", Value(keep)}};
    if (type.empty()) args.erase(args.begin());
    if (!field.empty()) args.emplace_back("field", Value(std::string(field)));
    if (ids.empty()) args.emplace_back("scene_values", Value(true)); else args.emplace_back("ids", Value(std::move(id_arr)));
    ui::MenuItem m;
    m.name = "play-keep";
    m.text = "Keep After Stop";
    m.enabled = changed != 0;
    m.checked = !keep;
    m.tooltip = changed == 0 ? "not changed in this Play" : keep ? "Stop writes it into the scene, in one undo step with everything else that is kept" : "kept after Stop: choose it again to let it go";
    m.run = [&s, args = Value(std::move(args))] { if (const CommandResult r = s.run("play.keep", args); !r.ok) s.log(core::Severity::Warning, "editor", r.error); };
    return {std::move(m)};
}

std::vector<ui::MenuItem> inspector_component_menu_items(Session& s, const std::vector<scene::LocalId>& ids,
                                                         std::string_view type) {
    std::vector<ui::MenuItem> out;
    OpenDocument* active = s.active();
    if (active == nullptr || ids.empty()) return out;
    const scene::Entity* primary = s.inspected_document()->find(ids.front());
    if (primary == nullptr) return out;

    Array id_arr;
    for (const scene::LocalId id : ids) id_arr.emplace_back(id.str());
    const Value ids_val(std::move(id_arr));
    const std::string sid = ids.front().str();
    const std::string tname(type);

    auto make_item = [&](std::string name, std::string text, bool enabled, std::string tooltip, std::function<void()> run) {
        ui::MenuItem m;
        m.name = std::move(name);
        m.text = std::move(text);
        m.enabled = enabled;
        m.tooltip = std::move(tooltip);
        m.run = std::move(run);
        return m;
    };

    out.push_back(make_item("component-reset", "Reset", true, "Reset " + tname + " to schema defaults",
                            [&s, ids_val, tname] { (void)s.run("component.reset", obj({{"ids", ids_val}, {"type", Value(tname)}})); }));
    out.push_back(ui::MenuItem::line());

    out.push_back(make_item("component-copy", "Copy Component", true, "Copy " + tname,
                            [&s, sid, tname] { (void)s.run("component.copy", obj({{"id", Value(sid)}, {"type", Value(tname)}})); }));

    const std::string clip_type = inspector_clipboard_component_type(s);
    bool any_missing_clip = false;
    if (!clip_type.empty()) {
        for (const scene::LocalId id : ids) {
            if (const scene::Entity* e = s.inspected_document()->find(id); e != nullptr && !effective_components(s, *e).contains(clip_type)) {
                any_missing_clip = true;
                break;
            }
        }
    }
    const std::string paste_new_label = clip_type.empty() ? "Paste Component as New" : "Paste Component as New (" + clip_type + ")";
    const std::string paste_new_why = clip_type.empty() ? "copy a component first"
                                                        : (any_missing_clip ? "" : "selected entities already have " + clip_type);
    out.push_back(make_item("component-paste-new", paste_new_label, !clip_type.empty() && any_missing_clip, paste_new_why,
                            [&s, ids_val] { (void)s.run("component.paste_new", obj({{"ids", ids_val}})); }));

    const bool can_paste_vals = !clip_type.empty() && clip_type == tname;
    const std::string paste_vals_why = clip_type.empty() ? "copy a component first"
                                                         : (can_paste_vals ? "" : "copied component is " + clip_type);
    out.push_back(make_item("component-paste-values", "Paste Component Values", can_paste_vals, paste_vals_why,
                            [&s, ids_val, tname] { (void)s.run("component.paste_values", obj({{"ids", ids_val}, {"type", Value(tname)}})); }));
    out.push_back(ui::MenuItem::line());

    const std::vector<std::string> order = inspector_component_order(s, *primary);
    const auto pos = std::find(order.begin(), order.end(), tname);
    const std::size_t idx = pos == order.end() ? 0 : static_cast<std::size_t>(pos - order.begin());
    const bool can_up = pos != order.end() && tname != "Transform" && idx > first_free(order);
    const bool can_down = pos != order.end() && tname != "Transform" && idx + 1 < order.size();
    out.push_back(make_item("component-move-up", "Move Up", can_up, can_up ? "" : tname == "Transform" ? "Transform stays first" : "already first",
                            [&s, ids_val, tname] { (void)s.run("component.move_up", obj({{"ids", ids_val}, {"type", Value(tname)}})); }));
    out.push_back(make_item("component-move-down", "Move Down", can_down, can_down ? "" : tname == "Transform" ? "Transform stays first" : "already last",
                            [&s, ids_val, tname] { (void)s.run("component.move_down", obj({{"ids", ids_val}, {"type", Value(tname)}})); }));

    if (primary->prefab != nullptr && !is_placement(tname)) {
        const bool has_comp_ov = prefab_component_has_overrides(s, *primary, tname);
        out.push_back(ui::MenuItem::line());
        const bool can_apply = has_comp_ov && !s.playing();
        const std::string apply_why = s.playing() ? "not available in play mode" : (has_comp_ov ? "Apply " + tname + " on primary selection to prefab" : "no overrides on " + tname);
        out.push_back(make_item("prefab-apply-component", "Apply " + tname + " to Prefab", can_apply, apply_why,
                                [&s, sid, tname] { (void)s.run("prefab.apply", obj({{"id", Value(sid)}, {"component", Value(tname)}})); }));
        out.push_back(make_item("prefab-revert-component", "Revert " + tname + " Overrides", has_comp_ov,
                                has_comp_ov ? "" : "no overrides on " + tname,
                                [&s, ids_val, tname] { (void)s.run("prefab.revert", obj({{"ids", ids_val}, {"component", Value(tname)}})); }));
    }

    if (std::vector<ui::MenuItem> play = inspector_play_menu_items(s, ids, tname, {}); !play.empty()) { out.push_back(ui::MenuItem::line()); out.push_back(std::move(play.front())); }

    const bool can_remove = std::all_of(ids.begin(), ids.end(), [&](scene::LocalId id) {
        const scene::Entity* e = s.inspected_document()->find(id);
        return e != nullptr && e->components.contains(tname);
    });
    out.push_back(ui::MenuItem::line());
    out.push_back(make_item("component-remove", "Remove Component", can_remove,
                            can_remove ? "" : "inherited from prefab: cannot remove",
                            [&s, ids_val, tname] { (void)s.run("component.remove", obj({{"ids", ids_val}, {"type", Value(tname)}})); }));
    return out;
}

std::vector<ui::MenuItem> inspector_field_menu_items(Session& s, const std::vector<scene::LocalId>& ids,
                                                     std::string_view type, std::string_view field,
                                                     bool overridden) {
    std::vector<ui::MenuItem> out;
    OpenDocument* active = s.active();
    if (active != nullptr && ids.empty()) return inspector_play_menu_items(s, ids, type, field);
    if (active == nullptr) return out;
    const scene::Entity* primary = s.inspected_document()->find(ids.front());
    if (primary == nullptr) return out;

    Array id_arr;
    for (const scene::LocalId id : ids) id_arr.emplace_back(id.str());
    const Value ids_val(std::move(id_arr));
    const std::string sid = ids.front().str();
    const std::string tname(type);
    const std::string fname(field);

    auto make_item = [&](std::string name, std::string text, bool enabled, std::string tooltip, std::function<void()> run) {
        ui::MenuItem m;
        m.name = std::move(name);
        m.text = std::move(text);
        m.enabled = enabled;
        m.tooltip = std::move(tooltip);
        m.run = std::move(run);
        return m;
    };

    out.push_back(make_item("property-copy", "Copy Value", true, "Copy " + tname + "/" + fname,
                            [&s, sid, tname, fname] { (void)s.run("property.copy", obj({{"id", Value(sid)}, {"type", Value(tname)}, {"field", Value(fname)}})); }));

    const bool can_paste = inspector_clipboard_property_compatible(s, tname, fname);
    out.push_back(make_item("property-paste", "Paste Value", can_paste, can_paste ? "" : "no compatible copied value",
                            [&s, ids_val, tname, fname] { (void)s.run("property.paste", obj({{"ids", ids_val}, {"type", Value(tname)}, {"field", Value(fname)}})); }));

    out.push_back(make_item("property-reset", "Reset to Default", true, "Reset " + fname + " to schema default",
                            [&s, ids_val, tname, fname] { (void)s.run("property.reset", obj({{"ids", ids_val}, {"type", Value(tname)}, {"field", Value(fname)}})); }));

    if (primary->prefab != nullptr && overridden && !is_placement(tname)) {
        out.push_back(ui::MenuItem::line());
        out.push_back(make_item("prefab-revert-field", "Revert Override", true, "Revert " + tname + "/" + fname + " to prefab value",
                                [&s, ids_val, tname, fname] { (void)s.run("prefab.revert", obj({{"ids", ids_val}, {"component", Value(tname)}, {"field", Value(fname)}})); }));
        const bool can_apply = !s.playing();
        out.push_back(make_item("prefab-apply-field", "Apply to Prefab", can_apply,
                                can_apply ? "Apply " + tname + "/" + fname + " on primary selection to prefab" : "not available in play mode",
                                [&s, sid, tname, fname] { (void)s.run("prefab.apply", obj({{"id", Value(sid)}, {"component", Value(tname)}, {"field", Value(fname)}})); }));
    }
    if (std::vector<ui::MenuItem> play = inspector_play_menu_items(s, ids, tname, fname); !play.empty()) { out.push_back(ui::MenuItem::line()); out.push_back(std::move(play.front())); }
    return out;
}

JAGE_EDITOR_COMMAND("component.copy", "Copy Component", "Entity", "", "copies a component's current values to the component clipboard", kCompCopy, &component_copy, true, true, false, None);
JAGE_EDITOR_COMMAND("component.paste_new", "Paste Component as New", "Entity", "", "adds the copied component onto selected entities that lack it in one undo step", kCompPasteNew, &component_paste_new, true, true, true, None);
JAGE_EDITOR_COMMAND("component.paste_values", "Paste Component Values", "Entity", "", "pastes copied component values onto selected entities with that component in one undo step", kCompPasteValues, &component_paste_values, true, true, true, None);
JAGE_EDITOR_COMMAND("component.reset", "Reset Component", "Entity", "", "resets a component to its schema defaults across selected entities in one undo step", kCompTarget, &component_reset, true, true, true, None);
JAGE_EDITOR_COMMAND("component.move_up", "Move Component Up", "Entity", "", "moves a component up one position in the Inspector order across selected entities in one undo step", kCompTarget, &component_move_up, true, true, true, None);
JAGE_EDITOR_COMMAND("component.move_down", "Move Component Down", "Entity", "", "moves a component down one position in the Inspector order across selected entities in one undo step", kCompTarget, &component_move_down, true, true, true, None);
JAGE_EDITOR_COMMAND("property.copy", "Copy Property Value", "Entity", "", "copies a single component field value to the property clipboard", kPropCopy, &property_copy, true, true, false, None);
JAGE_EDITOR_COMMAND("property.paste", "Paste Property Value", "Entity", "", "pastes a compatible copied or explicit field value across selected entities in one undo step", kPropPaste, &property_paste, true, true, true, None);
JAGE_EDITOR_COMMAND("property.reset", "Reset Property", "Entity", "", "resets a single component field to its schema default across selected entities in one undo step", kPropTarget, &property_reset, true, true, true, None);

}  // namespace jage::editor
