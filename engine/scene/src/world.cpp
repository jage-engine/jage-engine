#include "jage/scene/world.hpp"

#include <memory>
#include <algorithm>
#include <map>

#include "jage/scene/prefab.hpp"
#include "jage/schema/schema.hpp"

namespace jage::scene {

std::size_t EditWorld::open(std::unique_ptr<Document> doc) { docs_.push_back(std::move(doc)); return docs_.size() - 1; }

std::size_t EditWorld::owner_of(std::uint64_t stable) const noexcept {
    for (std::size_t s = 0; s < docs_.size(); ++s) for (const LocalId id : docs_[s]->all()) if (docs_[s]->find(id)->stable == stable) return s;
    return static_cast<std::size_t>(-1);
}
LocalId EditWorld::local_of(std::uint64_t stable, std::size_t& slot) const noexcept {
    for (std::size_t s = 0; s < docs_.size(); ++s) for (const LocalId id : docs_[s]->all()) if (docs_[s]->find(id)->stable == stable) { slot = s; return id; }
    slot = static_cast<std::size_t>(-1);
    return {};
}

Result EditWorld::apply(const Command& command) {
    if (docs_.empty()) { Result r; r.reason = "no scene open"; return r; }
    return scene::apply(*docs_[active_], command);
}

namespace {
struct Ref { std::string field; LocalId local; std::uint64_t stable = 0; };
void collect_refs(const schema::Type& type, const core::json::Value& object, std::vector<Ref>& out, const std::string& prefix) {
    for (const schema::Field& f : type.fields) {
        const core::json::Value* v = object.find(std::string(f.name));
        if (v == nullptr) continue;
        auto one = [&](const core::json::Value& cell, schema::Kind kind, std::uint64_t nested, const std::string& path) {
            if (kind == schema::Kind::EntityRef) {
                std::uint64_t stable = 0;
                if (parse_stable_ref(cell.as_string(), stable)) out.push_back(Ref{path, {}, stable});
                else if (const LocalId id = LocalId::parse(cell.as_string()); id.valid()) out.push_back(Ref{path, id, 0});
            }
            else if (kind == schema::Kind::Struct) { if (const schema::Type* n = schema::find_type(nested)) collect_refs(*n, cell, out, path + "."); }
        };
        const std::string path = prefix + std::string(f.name);
        if (f.kind == schema::Kind::Buffer || f.count > 1) { std::size_t i = 0; for (const core::json::Value& e : v->as_array()) one(e, f.kind == schema::Kind::Buffer ? f.element : f.kind, f.type, path + "[" + std::to_string(i++) + "]"); }
        else one(*v, f.kind, f.type, path);
    }
}
}  // namespace

Result EditWorld::move_entity(std::uint64_t stable, std::size_t to, LocalId new_parent, std::uint32_t index) {
    Result r;
    std::size_t from;
    const LocalId id = local_of(stable, from);
    if (!id.valid()) { r.reason = "move: no entity with this stable id"; return r; }
    if (to >= docs_.size()) { r.reason = "move: target scene is not open"; return r; }
    if (from == to) { r.reason = "move: already in that scene"; return r; }
    Document& src = *docs_[from];
    Document& dst = *docs_[to];
    if (new_parent.valid() && dst.find(new_parent) == nullptr) { r.reason = "move: parent does not exist in the target scene"; return r; }
    const Entity* e = src.find(id);
    const LocalId old_parent = e->parent;
    const auto siblings = old_parent.valid() ? src.find(old_parent)->children : src.roots();
    const std::uint32_t old_index = static_cast<std::uint32_t>(std::find(siblings.begin(), siblings.end(), id) - siblings.begin());
    // copy the subtree with fresh local ids and the same stable ids, remap references inside it
    std::map<LocalId, LocalId> map;
    std::vector<LocalId> created;
    struct Copier { static void copy(const Document& s, LocalId sid, Document& d, LocalId parent, std::map<LocalId, LocalId>& m, std::vector<LocalId>& c) { const Entity* se = s.find(sid); Entity& n = d.create(se->name, parent, {}, se->stable); n.components = se->components; n.component_order = se->component_order; if (se->prefab != nullptr) n.prefab = std::make_unique<PrefabInstance>(*se->prefab); m[sid] = n.id; c.push_back(n.id); for (const LocalId ch : se->children) copy(s, ch, d, n.id, m, c); } };
    Copier::copy(src, id, dst, new_parent, map, created);
    (void)dst.reparent(created.front(), new_parent, index);
    for (const LocalId c : created) { Entity* ce = dst.find(c); for (auto& [type, value] : ce->components) if (const schema::Type* st = schema::find_type(type)) remap_references(*st, value, map); }
    (void)src.destroy(id);
    r.ok = true;
    r.created = created.front();
    // the inverse as data: a move back, expressed through the document commands of both scenes
    r.inverse.type = CommandType::Batch;
    r.inverse.name = "move-entity-back";
    r.inverse.stable = stable;
    r.inverse.index = old_index;
    r.inverse.parent = old_parent;
    r.inverse.target = LocalId{static_cast<std::uint32_t>(from)};
    r.resolved = r.inverse;
    r.resolved.name = "move-entity";
    r.resolved.target = LocalId{static_cast<std::uint32_t>(to)};
    return r;
}

std::vector<CrossReference> EditWorld::cross_references() const {
    std::vector<CrossReference> out;
    for (std::size_t s = 0; s < docs_.size(); ++s) {
        const Document& d = *docs_[s];
        for (const LocalId id : d.all()) {
            const Entity* e = d.find(id);
            for (const auto& [type, value] : e->components) {
                const schema::Type* st = schema::find_type(type);
                if (st == nullptr) continue;
                std::vector<Ref> refs;
                collect_refs(*st, value, refs, "");
                for (const Ref& r : refs) {
                    std::string target_scene = "none";
                    if (r.stable != 0) {
                        const std::size_t owner = owner_of(r.stable);
                        if (owner == s) continue;  // a reference by stable id into its own scene
                        if (owner != static_cast<std::size_t>(-1)) target_scene = std::string(docs_[owner]->name());
                    } else {
                        if (d.find(r.local) != nullptr) continue;  // resolves inside the scene
                        // the id belongs to another open scene or to nothing: both are errors, never nulled
                        for (std::size_t o = 0; o < docs_.size(); ++o) if (o != s && docs_[o]->find(r.local) != nullptr) target_scene = std::string(docs_[o]->name());
                    }
                    out.push_back(CrossReference{std::string(d.name()), e->name, type, r.field, target_scene});
                }
            }
        }
    }
    return out;
}

bool EditWorld::save_all(std::vector<Issue>& issues) const {
    bool ok = true;
    // a document loaded below a root saves below it again
    for (const auto& d : docs_)
        if (!d->directory().empty() && !d->save(issues)) ok = false;
    return ok;
}

}  // namespace jage::scene
