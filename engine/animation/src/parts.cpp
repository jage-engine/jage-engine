#include "jage/animation/parts.hpp"
#include "jage/core/file_format.hpp"

#include <algorithm>

#include "internal.hpp"
#include "jage/animation/components.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/schema/schema.hpp"

namespace jage::animation {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

std::string text(const Value* v) { return v != nullptr && v->type() == Type::String ? v->as_string() : std::string(); }
std::vector<std::string> strings(const Value* v) {
    std::vector<std::string> out;
    if (v != nullptr && v->type() == Type::Array) for (const Value& x : v->as_array()) out.push_back(text(&x));
    return out;
}
Value strings_json(const std::vector<std::string>& v) { Array a; for (const std::string& s : v) a.emplace_back(s); return Value(std::move(a)); }
}  // namespace

const Part* PartCatalog::find(std::string_view id) const noexcept JAGE_LIFETIMEBOUND {
    for (const Part& p : parts) if (p.id == id) return &p;
    return nullptr;
}

bool catalog_from_json(const Value& v, PartCatalog& out, std::string& error) {
    if (v.type() != Type::Object || text(v.find("format")) != "jage-part-catalog") { error = "not a jage-part-catalog document"; return false; }
    if (core::newer_format(v, "jage-part-catalog", error)) return false;
    out = PartCatalog{};
    out.name = text(v.find("name"));
    out.defaults = strings(v.find("defaults"));
    if (const Value* ps = v.find("parts"); ps != nullptr && ps->type() == Type::Array) for (const Value& p : ps->as_array()) {
        Part part;
        part.id = text(p.find("id"));
        part.slot = text(p.find("slot"));
        part.regions = strings(p.find("regions"));
        part.covers = strings(p.find("covers"));
        if (const Value* ms = p.find("meshes"); ms != nullptr && ms->type() == Type::Array) for (const Value& m : ms->as_array()) part.meshes.push_back(PartMesh{text(m.find("mesh")), text(m.find("material"))});
        if (part.id.empty()) { error = "a part without an id"; return false; }
        out.parts.push_back(std::move(part));
    }
    return true;
}

Value catalog_to_json(const PartCatalog& c) {
    Object o;
    o.emplace_back("format", Value("jage-part-catalog"));
    o.emplace_back("version", Value(1));
    o.emplace_back("name", Value(c.name));
    o.emplace_back("defaults", strings_json(c.defaults));
    Array ps;
    for (const Part& p : c.parts) {
        Object po;
        po.emplace_back("id", Value(p.id));
        po.emplace_back("slot", Value(p.slot));
        po.emplace_back("regions", strings_json(p.regions));
        po.emplace_back("covers", strings_json(p.covers));
        Array ms;
        for (const PartMesh& m : p.meshes) { Object mo; mo.emplace_back("mesh", Value(m.mesh)); mo.emplace_back("material", Value(m.material)); ms.emplace_back(std::move(mo)); }
        po.emplace_back("meshes", Value(std::move(ms)));
        ps.emplace_back(std::move(po));
    }
    o.emplace_back("parts", Value(std::move(ps)));
    return Value(std::move(o));
}

void register_catalog(std::uint64_t id, const PartCatalog& catalog) { detail::store_catalog(id, catalog); }

std::vector<ResolvedPart> resolve_parts(const PartCatalog& catalog, std::span<const std::string> applied) {
    std::vector<ResolvedPart> out;
    for (const std::string& id : applied) {
        const Part* p = catalog.find(id);
        if (p == nullptr) continue;
        // a later part of the same slot replaces the earlier one
        std::erase_if(out, [&](const ResolvedPart& r) { return !p->slot.empty() && r.part->slot == p->slot; });
        out.push_back(ResolvedPart{p, true});
    }
    // what a part covers hides an earlier part all of whose regions are covered
    for (std::size_t i = 0; i < out.size(); ++i) {
        const Part& under = *out[i].part;
        if (under.regions.empty()) continue;
        for (std::size_t j = i + 1; j < out.size() && out[i].visible; ++j) {
            const Part& over = *out[j].part;
            const bool all = std::all_of(under.regions.begin(), under.regions.end(), [&](const std::string& r) { return std::find(over.covers.begin(), over.covers.end(), r) != over.covers.end(); });
            if (all) out[i].visible = false;
        }
    }
    return out;
}

bool assemble_appearance(ecs::World& w, ecs::Entity character, std::string& error) {
    const Appearance* app = w.get_read<Appearance>(character);
    if (app == nullptr) { error = "no Appearance"; return false; }
    const PartCatalog* catalog = detail::load_catalog(app->catalog.id, error);
    if (catalog == nullptr) return false;
    std::vector<std::string> applied;
    for (const schema::StringId& s : app->parts) applied.emplace_back(schema::intern_text(s));
    if (applied.empty()) applied = catalog->defaults;
    const std::vector<ResolvedPart> parts = resolve_parts(*catalog, applied);
    const schema::Type* mr = schema::find_type("MeshRenderer");
    const schema::Type* sm = schema::find_type("SkinnedMesh");
    if (mr == nullptr || sm == nullptr) return true;  // a build without the renderer: tier A alone
    // the existing part entities by name; the ones no longer applied go
    std::vector<std::pair<std::string, ecs::Entity>> existing;
    for (const schema::EntityRef c : ecs::children_of(w, character)) {
        const ecs::Entity e = ecs::Entity::from_id(c.id);
        const auto* n = w.get_read<scene::EntityName>(e);
        const std::string name = n != nullptr ? std::string(schema::intern_text(n->name)) : std::string();
        if (name.starts_with("part:")) existing.emplace_back(name, e);
    }
    std::vector<std::string> wanted;
    for (const ResolvedPart& rp : parts) for (std::size_t m = 0; m < rp.part->meshes.size(); ++m) wanted.push_back("part:" + rp.part->id + "/" + std::to_string(m));
    for (const auto& [name, e] : existing) if (std::find(wanted.begin(), wanted.end(), name) == wanted.end()) ecs::destroy_subtree(w, e);
    for (const ResolvedPart& rp : parts) {
        for (std::size_t m = 0; m < rp.part->meshes.size(); ++m) {
            const std::string name = "part:" + rp.part->id + "/" + std::to_string(m);
            ecs::Entity e = ecs::kNullEntity;
            for (const auto& [n, x] : existing) if (n == name && w.alive(x)) e = x;
            if (!e.valid()) {
                std::vector<ecs::TypeId> types{ecs::type_id<scene::Transform>(), ecs::type_id<scene::EntityName>(), mr->hash, sm->hash};
                e = w.create(types);
                if (!e.valid()) { error = "a part entity does not fit a chunk"; return false; }
                w.get<scene::EntityName>(e)->name = schema::intern(name);
                Object r;
                r.emplace_back("mesh", Value(rp.part->meshes[m].mesh));
                r.emplace_back("material", Value(rp.part->meshes[m].material));
                std::vector<schema::Issue> issues;
                (void)schema::from_json(*mr, Value(std::move(r)), w.get(e, mr->hash), issues, scene::scene_ref_codec());
                (void)ecs::set_parent(w, e, character);
            }
            w.set_enabled(e, rp.visible && w.enabled(character));
        }
    }
    return true;
}

}  // namespace jage::animation
