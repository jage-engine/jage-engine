// The impostor of a whole LOD group in documents: its parts and key as the extractor finds them, and the switch that sets one.
// source: own, manual 15 "One impostor for a whole tree"
#include "jage/renderer/group_impostor.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>

#include "jage/assets/mesh.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"

namespace jage::renderer {
namespace {

using core::json::Value;

template <class T>
bool read_component(const scene::Entity& e, const char* type, T& out) {
    const auto it = e.components.find(type);
    if (it == e.components.end()) return false;
    const schema::ReadScope read("renderer");
    const schema::Type* st = schema::find_type(type);
    std::vector<schema::Issue> issues;
    return st != nullptr && schema::from_json(*st, it->second, &out, issues, scene::scene_ref_codec());
}
template <class T>
Value component_json(const char* type, const T& value) {
    const schema::ReadScope read("renderer");
    const schema::Type* st = schema::find_type(type);
    return st != nullptr ? schema::to_json(*st, &value, scene::scene_ref_codec()) : Value();
}
std::string hex(std::uint64_t id) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(id));
    return id == 0 ? std::string() : std::string(text);
}
bool disabled(const scene::Entity& e) {
    const auto it = e.components.find("Enabled");
    const Value* v = it != e.components.end() ? it->second.find("value") : nullptr;
    return v != nullptr && v->type() == core::json::Type::Bool && !v->as_bool();
}
// Folds the entity's own transform under `place` and `matrix`; a sheared transform wins over a plain one, as in the world.
void place_under(const scene::Entity& e, std::uint64_t& place, Mat4& matrix) {
    if (scene::AffineTransform a; read_component(e, "AffineTransform", a)) { place = impostor_place(place, a); matrix = scene::local_matrix(a) * matrix; return; }
    if (scene::Transform t; read_component(e, "Transform", t)) { place = impostor_place(place, t); matrix = scene::local_matrix(t) * matrix; }
}
enum class Part { Drawn, Unread, None };
// Whether the entity's renderer can be in an impostor: a skinned part or a cloth moves, a shadow caster alone is not seen.
Part drawn_renderer(const scene::Entity& e, MeshRenderer& mr) {
    if (!e.components.contains("MeshRenderer") || e.components.contains("SkinnedMesh") || e.components.contains("Cloth")) return Part::None;
    if (!read_component(e, "MeshRenderer", mr)) return Part::Unread;
    return mr.mesh.id != 0 && mr.shadow_casting_mode != ShadowCastingMode::ShadowsOnly && mr.weather_cover != WeatherCover::Only ? Part::Drawn : Part::None;
}
bool endless(const LodGroup& group) { return group.levels.size() == 1 && !(group.levels[0].screen_height > 0); }

}  // namespace

MeshBox database_mesh_boxes(assets::Database& db) {
    struct Box { bool read = false; schema::Vec3 lo{}, hi{}; };
    return [&db, known = std::make_shared<std::unordered_map<std::uint64_t, Box>>()](std::uint64_t mesh, schema::Vec3& lo, schema::Vec3& hi) {
        const auto [it, first] = known->try_emplace(mesh);
        Box& box = it->second;
        if (first) {
            std::vector<assets::MeshPrimitive> parts;
            core::Sha256 hash;
            std::string error;
            (void)assets::load_model_primitives(db, assets::AssetId{mesh}, parts, hash, error);
            for (const assets::MeshPrimitive& p : parts) for (const assets::Vec3& v : p.positions) {
                if (!box.read) { box = Box{true, {v.x, v.y, v.z}, {v.x, v.y, v.z}}; continue; }
                box.lo = {std::min(box.lo.x, v.x), std::min(box.lo.y, v.y), std::min(box.lo.z, v.z)};
                box.hi = {std::max(box.hi.x, v.x), std::max(box.hi.y, v.y), std::max(box.hi.z, v.z)};
            }
        }
        lo = box.lo;
        hi = box.hi;
        return box.read;
    };
}

DocumentLodMembers::DocumentLodMembers(const scene::Document& doc) {
    const std::vector<scene::LocalId> all = doc.all();
    std::unordered_map<std::uint64_t, scene::LocalId> stable;  // filled at the first reference that needs it
    for (const scene::LocalId id : all) {
        const scene::Entity* e = doc.find(id);
        LodMember m;
        if (e == nullptr || !read_component(*e, "LodMember", m) || m.group.id == 0) continue;
        scene::LocalId group{static_cast<std::uint32_t>(m.group.id)};
        if (m.group.id >= scene::kFirstStableRef) {
            if (stable.empty()) for (const scene::LocalId other : all) if (const scene::Entity* o = doc.find(other); o != nullptr) stable.emplace(o->stable, other);
            const auto it = stable.find(m.group.id);
            if (it == stable.end()) continue;
            group = it->second;
        }
        members_[group].push_back(Member{id, m.level});
    }
}

std::span<const DocumentLodMembers::Member> DocumentLodMembers::of(scene::LocalId group) const noexcept {
    const auto it = members_.find(group);
    return it != members_.end() ? std::span<const Member>(it->second) : std::span<const Member>();
}

bool read_group_impostor(const scene::Document& doc, const DocumentLodMembers& members, const scene::Entity& root, ImpostorRequest& r, std::string& why) {
    LodGroup group;
    if (!read_component(root, "LodGroup", group) || !read_component(root, "Impostor", r.component)) { why = "the Impostor or LodGroup component does not read"; return false; }
    if (group.levels.empty()) { why = "its LodGroup has no level"; return false; }
    if (!(group_impostor_height(group, r.component.screen_fraction) > 0)) { why = "its Impostor has the screen_fraction 0 and the LodGroup has no end, so it is never shown"; return false; }
    struct Found { std::uint32_t level; bool below; ImpostorRequestPart part; bool overrides; };
    std::vector<Found> found;
    const std::uint32_t shown = group_impostor_level(group, r.component.screen_fraction);
    r.level = 0;
    for (const DocumentLodMembers::Member& m : members.of(root.id)) {
        const scene::Entity* e = doc.find(m.entity);
        Found f{m.level, false, {}, false};
        if (m.level > shown) continue;
        const Part kind = drawn_renderer(*e, f.part.renderer);
        if (kind == Part::Unread) { why = "the MeshRenderer of its part " + e->name + " does not read"; return false; }
        if (kind == Part::None) continue;
        bool on = true;
        for (const scene::Entity* at = e; at != nullptr && on; at = at->parent.valid() ? doc.find(at->parent) : nullptr) {
            if (at->id == root.id) { f.below = true; break; }
            on = !disabled(*at);
            place_under(*at, f.part.place, f.part.to_group);
        }
        if (!on) continue;
        f.part.name = e->name;
        f.part.hash = impostor_part_hash(f.part.renderer, f.part.place);
        f.overrides = e->components.contains("MaterialOverride");
        r.level = std::max(r.level, m.level);
        found.push_back(std::move(f));
    }
    std::uint64_t sum = 0;
    r.parts.clear();
    for (Found& f : found) {
        if (f.level != r.level) continue;
        if (!f.below) { why = "its part " + f.part.name + " does not stand below it"; return false; }
        sum += f.part.hash;
        r.overrides = r.overrides || f.overrides;
        r.parts.push_back(std::move(f.part));
    }
    if (r.parts.empty()) { why = "no renderer draws in the levels of its LodGroup"; return false; }
    // the order the bake reads them in is the same in every document
    std::stable_sort(r.parts.begin(), r.parts.end(), [](const ImpostorRequestPart& a, const ImpostorRequestPart& b) { return a.hash < b.hash; });
    r.key = group_impostor_key(sum, r.component);
    r.renderer = r.parts.front().renderer;
    r.mesh = hex(r.renderer.mesh.id);
    r.material = hex(material_of(r.renderer, 0));
    return true;
}

namespace {

// Where a component of an expanded entity is written: on the entity itself, or as overrides of the prefab instance that holds it.
struct Slot { scene::LocalId owner; std::string prefix; bool nested = false; };
struct Tree {
    scene::Document expanded;
    std::vector<scene::LocalId> below;  // the root first
    std::map<scene::LocalId, Slot> slots;
};

bool open_tree(const scene::Document& doc, scene::LocalId root, const scene::PrefabLoader& load, Tree& t, std::string& why) {
    std::vector<scene::Issue> issues;
    if (doc.find(root) == nullptr) { why = "no entity " + root.str(); return false; }
    if (!scene::expand_prefabs(doc, load, t.expanded, issues)) { why = issues.empty() ? std::string("its prefabs do not expand") : issues.front().text(); return false; }
    t.below = t.expanded.subtree(root);
    for (const scene::LocalId id : doc.subtree(root)) {
        const scene::Entity* e = doc.find(id);
        if (e->prefab == nullptr) { t.slots[id] = Slot{id, {}, false}; continue; }
        // an instance's entities come first below it, in the order of its prefab
        scene::Document flat;
        const scene::Document* prefab = load(e->prefab->path);
        if (prefab == nullptr || !scene::expand_prefabs(*prefab, load, flat, issues)) { why = "prefab " + e->prefab->path + " does not load"; return false; }
        const std::vector<scene::LocalId> own = flat.all(), made = t.expanded.subtree(id);
        for (std::size_t i = 0; i < own.size() && i < made.size(); ++i) t.slots[made[i]] = Slot{id, i == 0 ? std::string() : own[i].str() + "/", true};
    }
    return true;
}

void set_component(const Tree& t, scene::LocalId at, const char* type, const Value& value, std::vector<scene::Command>& out) {
    const Slot& s = t.slots.at(at);
    if (!s.nested) { out.push_back(scene::cmd_set_component(s.owner, type, value)); return; }
    for (const auto& [field, v] : value.as_object()) out.push_back(scene::cmd_set_override(s.owner, s.prefix + type + "/" + field, v));
}
// False when the component is the nested prefab's own, which only its own switch takes away.
bool remove_component(const scene::Document& doc, const Tree& t, scene::LocalId at, const char* type, std::vector<scene::Command>& out) {
    const Slot& s = t.slots.at(at);
    const scene::Entity* e = doc.find(s.owner);
    if (!s.nested || (s.prefix.empty() && e->components.contains(type))) { out.push_back(scene::cmd_remove_component(s.owner, type)); return true; }
    const std::string path = s.prefix + type + "/";
    bool any = false;
    for (const scene::Override& o : e->prefab->overrides) if (o.path.starts_with(path)) { out.push_back(scene::cmd_clear_override(s.owner, o.path)); any = true; }
    return any;
}

// The topmost LOD groups at and below the root.
std::vector<const scene::Entity*> groups_of(const scene::Document& expanded, scene::LocalId root) {
    std::vector<const scene::Entity*> groups;
    const auto walk = [&](const auto& self, scene::LocalId id) -> void {
        const scene::Entity* e = expanded.find(id);
        if (e == nullptr) return;
        if (e->components.contains("LodGroup")) { groups.push_back(e); return; }
        for (const scene::LocalId c : e->children) self(self, c);
    };
    walk(walk, root);
    return groups;
}

// The group the switch makes: one endless level around the meshes of `drawn`, in the root's space.
bool whole_group(const scene::Document& expanded, const scene::Entity& root, std::span<const scene::LocalId> drawn, const MeshBox& box, LodGroup& group, std::string& why) {
    group = {};
    group.cross_fade = true;
    (void)group.levels.push_back(LodLevel{0.0f, 0.05f});
    schema::Vec3 lo{}, hi{};
    bool first = true;
    for (const scene::LocalId id : drawn) {
        const scene::Entity* e = expanded.find(id);
        MeshRenderer mr;
        schema::Vec3 mesh_lo{}, mesh_hi{};
        if (e == nullptr || !read_component(*e, "MeshRenderer", mr) || !box(mr.mesh.id, mesh_lo, mesh_hi)) { why = "the mesh of " + (e != nullptr ? e->name : id.str()) + " does not read"; return false; }
        Mat4 matrix;
        std::uint64_t unused = 0;
        for (const scene::Entity* at = e; at != nullptr && at->id != root.id; at = at->parent.valid() ? expanded.find(at->parent) : nullptr) place_under(*at, unused, matrix);
        for (int c = 0; c < 8; ++c) {
            const schema::Vec3 p = matrix.transform_point({(c & 1) != 0 ? mesh_hi.x : mesh_lo.x, (c & 2) != 0 ? mesh_hi.y : mesh_lo.y, (c & 4) != 0 ? mesh_hi.z : mesh_lo.z});
            if (first) lo = hi = p;
            first = false;
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
        }
    }
    group.size = std::max({hi.x - lo.x, hi.y - lo.y, hi.z - lo.z});
    group.reference_point = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f};
    if (!(group.size > 0)) { why = root.name + " has no size"; return false; }
    return true;
}
// Whether a group of one endless level is the one the switch makes of its members; a group made by hand is not the switch's to take.
bool made_by_switch(const scene::Document& expanded, const scene::Entity& root, const LodGroup& group, std::span<const DocumentLodMembers::Member> parts, const MeshBox& box) {
    std::vector<scene::LocalId> drawn;
    for (const DocumentLodMembers::Member& m : parts) { if (m.level != 0) return false; drawn.push_back(m.entity); }
    LodGroup made;
    std::string unread;
    if (!whole_group(expanded, root, drawn, box, made, unread)) return false;
    const auto near = [slack = 1e-4f * made.size](float a, float b) { return std::fabs(a - b) <= slack; };
    return group.cross_fade == made.cross_fade && group.animate_cross_fade == made.animate_cross_fade && group.levels[0].fade_width == made.levels[0].fade_width && near(group.size, made.size) &&
           near(group.reference_point.x, made.reference_point.x) && near(group.reference_point.y, made.reference_point.y) && near(group.reference_point.z, made.reference_point.z);
}

// What stands below the root beside the parts of the impostors, as the inspector and the command name it.
void name_stays(const Tree& t, const std::vector<ImpostorSwitch::Group>& groups, const std::map<scene::LocalId, std::uint32_t>& levels, std::vector<ImpostorSwitch::Stay>& out) {
    static constexpr std::pair<const char*, const char*> kKinds[] = {
        {"SkinnedMesh", "a skinned part moves"}, {"Cloth", "a cloth moves"}, {"Light", "a light keeps shining"}, {"ParticleEmitter", "particles keep playing"},
        {"ParticleGraph", "particles keep playing"}, {"TrailRenderer", "a trail"}, {"SpriteRenderer", "a sprite"}, {"DecalProjector", "a decal"}, {"Collider", "a collider"},
        {"MaterialOverride", "its property override shows on the mesh alone"}};
    for (const scene::LocalId id : t.below) {
        const scene::Entity* e = t.expanded.find(id);
        if (e == nullptr) continue;
        for (const auto& [type, what] : kKinds) if (e->components.contains(type)) out.push_back({e->name, what});
        MeshRenderer mr;
        if (!groups.empty() && drawn_renderer(*e, mr) == Part::Drawn && !levels.contains(id)) out.push_back({e->name, "a mesh in no level of the LOD group"});
    }
}

}  // namespace

bool impostor_switched_on(const scene::Document& expanded, scene::LocalId root) {
    const std::vector<const scene::Entity*> groups = groups_of(expanded, root);
    return !groups.empty() && std::ranges::all_of(groups, [](const scene::Entity* g) { return g->components.contains("Impostor"); });
}

bool switch_impostor(const scene::Document& doc, scene::LocalId root, bool on, std::optional<float> screen_fraction, const scene::PrefabLoader& load, const MeshBox& box, ImpostorSwitch& out, std::string& why) {
    out = {};
    link_renderer_components();
    Tree t;
    if (!open_tree(doc, root, load, t, why)) return false;
    const scene::Entity& top = *t.expanded.find(root);
    const DocumentLodMembers members(t.expanded);
    std::vector<const scene::Entity*> groups = groups_of(t.expanded, root);
    std::map<scene::LocalId, std::uint32_t> levels;  // the renderers in a level of one of the groups
    for (const scene::Entity* g : groups) for (const DocumentLodMembers::Member& m : members.of(g->id)) levels.emplace(m.entity, m.level);

    if (!on) {
        for (const scene::Entity* g : groups) {
            if (!g->components.contains("Impostor")) continue;
            if (!remove_component(doc, t, g->id, "Impostor", out.commands)) { out.stays.push_back({g->name, "its impostor is set in its own prefab"}); continue; }
            LodGroup group;
            const std::span<const DocumentLodMembers::Member> parts = members.of(g->id);
            if (!read_component(*g, "LodGroup", group) || !endless(group)) continue;
            if (!std::ranges::all_of(parts, [&](const DocumentLodMembers::Member& m) { return t.slots.contains(m.entity); }) || !made_by_switch(t.expanded, *g, group, parts, box)) {
                out.stays.push_back({g->name, "its LOD group is not as the switch makes one"});
                continue;
            }
            bool gone = true;
            std::vector<scene::Command> takes;
            for (const DocumentLodMembers::Member& m : parts) gone = remove_component(doc, t, m.entity, "LodMember", takes) && gone;
            gone = remove_component(doc, t, g->id, "LodGroup", takes) && gone;
            if (gone) out.commands.insert(out.commands.end(), std::make_move_iterator(takes.begin()), std::make_move_iterator(takes.end()));
        }
        return true;
    }

    if (groups.empty()) {
        // one endless level, so that the impostor has a height to stand below and the parts an owner
        if (top.components.contains("Impostor")) { why = top.name + " has an Impostor for its own MeshRenderer; remove it first, or keep it: it stands for this one mesh"; return false; }
        std::vector<scene::LocalId> drawn;
        for (const scene::LocalId id : t.below) {
            const scene::Entity* e = t.expanded.find(id);
            if (MeshRenderer mr; e != nullptr && drawn_renderer(*e, mr) == Part::Drawn) drawn.push_back(id);
        }
        if (drawn.empty()) { why = top.name + " has no mesh an impostor can be made from"; return false; }
        LodGroup group;
        if (!whole_group(t.expanded, top, drawn, box, group, why)) return false;
        for (const scene::LocalId id : drawn) {
            levels.emplace(id, 0u);
            LodMember member;
            member.group.id = root.value;
            set_component(t, id, "LodMember", component_json("LodMember", member), out.commands);
        }
        set_component(t, root, "LodGroup", component_json("LodGroup", group), out.commands);
        Impostor impostor;
        if (screen_fraction) impostor.screen_fraction = *screen_fraction;
        set_component(t, root, "Impostor", component_json("Impostor", impostor), out.commands);
        out.groups.push_back({root, top.name, 0, 1, drawn.size(), true});
        name_stays(t, out.groups, levels, out.stays);
        return true;
    }

    for (const scene::Entity* g : groups) {
        Impostor impostor;
        const bool has = read_component(*g, "Impostor", impostor);
        const bool other = screen_fraction && impostor.screen_fraction != *screen_fraction;
        if (screen_fraction) impostor.screen_fraction = *screen_fraction;
        const Value value = component_json("Impostor", impostor);
        if (!has || other) set_component(t, g->id, "Impostor", value, out.commands);
        t.expanded.find(g->id)->components["Impostor"] = value;
        ImpostorRequest r;
        LodGroup group;
        if (!read_group_impostor(t.expanded, members, *g, r, why) || !read_component(*g, "LodGroup", group)) { why = g->name + ": " + why; return false; }
        out.groups.push_back({g->id, g->name, r.level, static_cast<std::uint32_t>(group.levels.size()), r.parts.size(), false});
    }
    name_stays(t, out.groups, levels, out.stays);
    return true;
}

}  // namespace jage::renderer
