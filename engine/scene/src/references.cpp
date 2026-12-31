#include "jage/scene/references.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <utility>

#include "jage/core/profiler.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/schema.hpp"

namespace jage::scene {
namespace {
// Most types name no entity: their values are not looked at.
bool names_entities(const schema::Type& type, int depth = 0) {
    constexpr int kDeepest = 8;  // a list of its own type ends here
    for (const schema::Field& f : type.fields) {
        const schema::Kind kind = f.kind == schema::Kind::Buffer ? f.element : f.kind;
        if (kind == schema::Kind::EntityRef) return true;
        if (kind != schema::Kind::Struct) continue;
        const schema::Type* nested = schema::find_type(f.type);
        if (nested != nullptr && (depth >= kDeepest || names_entities(*nested, depth + 1))) return true;
    }
    return false;
}

// "<component>/<field>" or "<prefab id>/<component>/<field>"
bool split_override(std::string_view path, std::string_view& component, std::string_view& field) {
    const std::size_t last = path.rfind('/');
    if (last == std::string_view::npos || last == 0) return false;
    const std::size_t before = path.rfind('/', last - 1);
    component = before == std::string_view::npos ? path.substr(0, last) : path.substr(before + 1, last - before - 1);
    field = path.substr(last + 1);
    return !component.empty() && !field.empty();
}
}  // namespace

std::vector<NamedField> empty_names(const Document& doc, const NameTest& test, std::vector<Command>& commands) {
    JAGE_PROFILE_ZONE("scene.empty-names", "scene");
    const schema::ReadScope read("scene");
    std::vector<NamedField> out;
    NamedField at;
    std::map<const schema::Type*, bool> known;
    const auto names = [&](const schema::Type* type) {
        if (type == nullptr) return false;
        const auto [it, fresh] = known.try_emplace(type, false);
        if (fresh) it->second = names_entities(*type);
        return it->second;
    };
    // the value without the names, or false when it has none
    const auto emptied = [&](const schema::Type& type, const std::string& prefix, core::json::Value& value, std::string_view override_field) {
        const std::size_t before = out.size();
        const auto cell = [&](std::string_view field, core::json::Value& c) {
            if (c.as_string().empty() || !test(at.entity.valid() ? doc.find(at.entity) : nullptr, c.as_string())) return;
            out.push_back(NamedField{at.entity, at.name, override_field.empty() ? prefix + "." + std::string(field) : prefix, c.as_string()});
            c = core::json::Value(std::string());
        };
        if (override_field.empty()) visit_entity_refs(type, value, cell);
        else visit_override_entity_refs(type, override_field, value, cell);
        return out.size() != before;
    };
    for (const LocalId id : doc.all()) {
        const Entity* e = doc.find(id);
        if (e == nullptr) continue;
        at.entity = id;
        at.name = e->name;
        for (const auto& [type, value] : e->components) {
            const schema::Type* st = schema::find_type(type);
            if (!names(st)) continue;
            core::json::Value next = value;
            const std::size_t first = out.size();
            if (!emptied(*st, type, next, {})) continue;
            if (type == "Joint") {
                for (std::size_t i = first; i < out.size(); ++i) out[i].component_goes = true;
                commands.push_back(cmd_remove_component(id, type));
                continue;
            }
            Command c = cmd_set_component(id, type, std::move(next));
            c.as_is = true;
            commands.push_back(std::move(c));
        }
        if (e->prefab == nullptr) continue;
        for (const Override& ov : e->prefab->overrides) {
            std::string_view component, field;
            const schema::Type* st = split_override(ov.path, component, field) ? schema::find_type(component) : nullptr;
            if (!names(st)) continue;
            core::json::Value next = ov.value;
            if (emptied(*st, ov.path, next, field)) commands.push_back(cmd_put_override(id, ov.path, std::move(next)));
        }
    }
    at = NamedField{{}, "scene settings", {}, {}};
    for (const auto& [type, value] : doc.singletons()) {
        const schema::Type* st = schema::find_type(type);
        if (!names(st)) continue;
        core::json::Value next = value;
        if (!emptied(*st, type, next, {})) continue;
        Command c = cmd_set_singleton(type, std::move(next));
        c.as_is = true;
        commands.push_back(std::move(c));
    }
    return out;
}

std::size_t fill_names(const Document& doc, std::span<const NamedField> fields, std::vector<Command>& commands) {
    const schema::ReadScope read("scene");
    std::size_t filled = 0;
    // the value with the names of `entity`'s fields of this type, or false when none of them is empty
    const auto fill = [&](LocalId entity, const std::string& type, core::json::Value& value) {
        const schema::Type* st = schema::find_type(type);
        const std::size_t before = filled;
        if (st != nullptr) visit_entity_refs(*st, value, [&](std::string_view field, core::json::Value& cell) {
            if (!cell.as_string().empty()) return;
            for (const NamedField& f : fields) {
                if (!(f.entity == entity) || f.field.size() != type.size() + 1 + field.size() || !f.field.starts_with(type) || f.field[type.size()] != '.' || !f.field.ends_with(field)) continue;
                cell = core::json::Value(f.target);
                ++filled;
                return;
            }
        });
        return filled != before;
    };
    std::set<LocalId> entities;
    for (const NamedField& f : fields) entities.insert(f.entity);
    for (const LocalId id : entities) {
        const Entity* e = id.valid() ? doc.find(id) : nullptr;
        if (id.valid() && e == nullptr) continue;
        for (const auto& part : e != nullptr ? e->components : doc.singletons()) {
            const std::string& type = part.first;
            if (std::ranges::none_of(fields, [&](const NamedField& f) { return f.entity == id && f.field.starts_with(type + "."); })) continue;
            core::json::Value next = part.second;
            if (!fill(id, type, next)) continue;
            Command c = id.valid() ? cmd_set_component(id, type, std::move(next)) : cmd_set_singleton(type, std::move(next));
            c.as_is = true;
            commands.push_back(std::move(c));
        }
    }
    return filled;
}

}  // namespace jage::scene
