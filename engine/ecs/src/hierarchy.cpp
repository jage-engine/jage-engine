#include "jage/ecs/hierarchy.hpp"

#include <algorithm>
#include <utility>
#include <unordered_map>
#include <vector>

#include "jage/core/diagnostics.hpp"

namespace jage::ecs {

JAGE_COMPONENT_IMPL(Parent, 1) { JAGE_FIELD(entity); JAGE_FIELD(depth).read_only().hidden(); }
JAGE_COMPONENT_IMPL(Children, 1) { JAGE_FIELD(entities); }

namespace {

void refresh_depths(World& w, Entity e, std::uint32_t depth) {
    if (Parent* p = w.get<Parent>(e)) p->depth = depth;
    if (const Children* c = w.get_read<Children>(e))
        for (const auto ref : c->entities) refresh_depths(w, Entity::from_id(ref.id), depth + 1);
}

void remove_from_parent(World& w, Entity child, Entity parent) {
    if (Children* c = w.get<Children>(parent)) {
        auto& refs = c->entities;
        refs.erase(std::remove_if(refs.begin(), refs.end(), [&](schema::EntityRef ref) { return ref.id == child.id(); }), refs.end());
        if (c->entities.empty()) w.remove(parent, type_id<Children>());
    }
}

}  // namespace

Entity parent_of(const World& w, Entity child) noexcept {
    const Parent* p = w.get_read<Parent>(child);
    return (p == nullptr || p->entity.id == 0) ? kNullEntity : Entity::from_id(p->entity.id);
}

std::span<const schema::EntityRef> children_of(const World& w JAGE_LIFETIMEBOUND, Entity parent) noexcept {
    const Children* c = w.get_read<Children>(parent);
    return c == nullptr ? std::span<const schema::EntityRef>{} : std::span<const schema::EntityRef>(c->entities);
}

std::uint32_t depth_of(const World& w, Entity e) noexcept {
    const Parent* p = w.get_read<Parent>(e);
    return (p == nullptr || p->entity.id == 0) ? 0 : p->depth + 1;  // a Parent with no entity is a root
}

bool is_descendant(const World& w, Entity e, Entity ancestor) noexcept {
    Entity cur = parent_of(w, e);
    for (int guard = 0; cur.valid() && guard < 100000; ++guard) {
        if (cur == ancestor) return true;
        cur = parent_of(w, cur);
    }
    return false;
}

bool set_parent(World& w, Entity child, Entity parent) {
    if (!w.alive(child) || !w.alive(parent) || child == parent || is_descendant(w, parent, child)) return false;
    const Entity old = parent_of(w, child);
    if (old == parent) return true;
    if (!w.can_add(child, type_id<Parent>()) || !w.can_add(parent, type_id<Children>())) {
        core::emit(core::Severity::Error, "ecs", "set_parent refused: the child's or the parent's row would not fit one chunk with the link component; nothing changed");
        return false;
    }
    if (old.valid()) remove_from_parent(w, child, old);
    if (!w.has<Children>(parent)) w.add(parent, type_id<Children>());
    w.get<Children>(parent)->entities.push_back(schema::EntityRef{child.id()});
    if (!w.has<Parent>(child)) w.add(child, type_id<Parent>());
    w.get<Parent>(child)->entity = schema::EntityRef{parent.id()};
    refresh_depths(w, child, depth_of(w, parent));
    return true;
}

bool detach(World& w, Entity child) {
    const Entity old = parent_of(w, child);
    if (!old.valid()) return false;
    remove_from_parent(w, child, old);
    w.remove(child, type_id<Parent>());
    if (const Children* c = w.get_read<Children>(child)) {
        std::vector<schema::EntityRef> copy(c->entities.begin(), c->entities.end());
        for (const auto ref : copy) refresh_depths(w, Entity::from_id(ref.id), 0);  // the child is a root now
    }
    return true;
}

namespace {

void collect(const World& w, Entity e, std::vector<Entity>& out) {
    out.push_back(e);
    for (const schema::EntityRef c : children_of(w, e)) collect(w, Entity::from_id(c.id), out);
}

// entity references of a value that point into the copied subtree, rewritten to the copies
void remap(const schema::Type& t, void* data, const std::unordered_map<std::uint64_t, std::uint64_t>& copies) {
    visit_entity_refs(t, data, [&](schema::EntityRef& r) {
        if (const auto it = copies.find(r.id); it != copies.end()) r.id = it->second;
    });
}

}  // namespace

Entity instantiate_subtree(World& w, Entity root) {
    if (!w.alive(root)) return kNullEntity;
    std::vector<Entity> sources;
    collect(w, root, sources);
    if (sources.size() == 1) return w.instantiate(root);
    std::unordered_map<std::uint64_t, std::uint64_t> copies;
    std::vector<Entity> made;
    made.reserve(sources.size());
    for (const Entity s : sources) {
        made.push_back(w.instantiate(s));
        copies[s.id()] = made.back().id();
    }
    for (const Entity e : made) {
        const Archetype* a = w.archetype_of(e);
        if (a == nullptr) continue;
        std::vector<std::pair<TypeId, const schema::Type*>> types;
        for (const Archetype::Column& c : a->columns()) if (c.schema != nullptr) types.emplace_back(c.type, c.schema);
        for (const auto& [type, schema] : types)
            if (void* data = w.get(e, type)) remap(*schema, data, copies);
    }
    return made.front();
}

void destroy_subtree(World& w, Entity root) {
    if (!w.alive(root)) return;
    std::vector<Entity> rows;
    const auto visit = [&](auto& self, Entity e) -> void {
        for (const schema::EntityRef c : children_of(w, e)) self(self, Entity::from_id(c.id));
        rows.push_back(e);
    };
    visit(visit, root);
    w.destroy_entities(std::move(rows));
}

}  // namespace jage::ecs
