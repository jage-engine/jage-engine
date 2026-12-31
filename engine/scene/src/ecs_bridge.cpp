#include "jage/scene/ecs_bridge.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <utility>

#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"

namespace jage::scene {
namespace {
// the codec that resolves local ids to world entity ids during instantiation (per thread)
constinit thread_local const std::map<LocalId, ecs::Entity>* t_map = nullptr;
constinit thread_local const std::vector<std::pair<std::uint64_t, ecs::Entity>>* t_stable = nullptr;
constinit thread_local const ecs::World* t_world = nullptr;
std::string to_text(std::uint64_t id) { (void)id; return {}; }
bool from_text(std::string_view text, std::uint64_t& id) {
    id = 0;
    if (text.empty()) return true;
    if (std::uint64_t stable = 0; parse_stable_ref(text, stable)) {
        // the document's own entities first, then one scan of the world's stable ids
        if (t_stable != nullptr) {
            const auto it = std::lower_bound(t_stable->begin(), t_stable->end(), std::pair<std::uint64_t, ecs::Entity>{stable, ecs::Entity{}}, [](const auto& a, const auto& b) { return a.first < b.first; });
            if (it != t_stable->end() && it->first == stable) { id = it->second.id(); return true; }
        }
        const ecs::Entity found = t_world != nullptr ? ecs::find_stable(*t_world, stable) : ecs::Entity{};
        if (!found.valid()) return false;
        id = found.id();
        return true;
    }
    const LocalId l = LocalId::parse(text);
    if (!l.valid() || t_map == nullptr) return false;
    const auto it = t_map->find(l);
    if (it == t_map->end()) return false;
    id = it->second.id();
    return true;
}
std::string asset_to_text(std::uint64_t, std::uint64_t) { return {}; }
bool asset_from_text(std::string_view text, std::uint64_t, std::uint64_t& id) { id = text.empty() ? 0 : std::strtoull(std::string(text).c_str(), nullptr, 16); return true; }
}  // namespace

namespace {
// The references of one part of an instantiation resolve against its own entities and its world.
struct RefsOf {
    RefsOf(const std::map<LocalId, ecs::Entity>& map, const std::vector<std::pair<std::uint64_t, ecs::Entity>>& stable, const ecs::World& world) noexcept { t_map = &map; t_stable = &stable; t_world = &world; }
    ~RefsOf() { t_map = nullptr; t_stable = nullptr; t_world = nullptr; }
    RefsOf(const RefsOf&) = delete;
    RefsOf& operator=(const RefsOf&) = delete;
    schema::RefCodec codec{&to_text, &from_text, &asset_to_text, &asset_from_text};
};
}  // namespace

Instantiation::Instantiation(const Document& doc, ecs::World& world, std::uint32_t owner, std::function<bool(const schema::Type&)> with)
    : doc_(doc), world_(world), owner_(owner), with_(std::move(with)), ids_(doc.all()) {}

void Instantiation::create(LocalId id) {
    const Entity* e = doc_.find(id);
    std::vector<ecs::TypeId> types;
    for (const auto& [type, value] : e->components) {
        const schema::Type* st = schema::find_type(type);
        if (st != nullptr && st->is_component) { if (!with_ || with_(*st)) types.push_back(st->hash); }
        else out_.issues.push_back(Issue{std::string(doc_.directory()), e->name, type, "", "", "not a component type, skipped"});
        lacks_types_ = lacks_types_ || st == nullptr;
    }
    if (e->parent.valid()) types.push_back(ecs::type_id<ecs::Parent>());
    if (!e->children.empty()) types.push_back(ecs::type_id<ecs::Children>());
    if (owner_ != 0 && std::find(types.begin(), types.end(), ecs::type_id<SceneOwner>()) == types.end()) types.push_back(ecs::type_id<SceneOwner>());
    if (e->stable != 0) types.push_back(ecs::type_id<ecs::StableId>());
    const ecs::Entity created = world_.create(types);
    if (!created.valid()) { out_.issues.push_back(Issue{std::string(doc_.directory()), e->name, "", "", "", "the components do not fit one chunk (16 KiB per row), the entity is not created"}); return; }
    out_.entities[id] = created;
    out_.order.push_back(created);
    out_.names.push_back(e->name);
}

void Instantiation::fill(LocalId id) {
    const RefsOf refs(out_.entities, stable_, world_);
    const Entity* e = doc_.find(id);
    const auto made = out_.entities.find(id);
    if (made == out_.entities.end()) return;
    const ecs::Entity we = made->second;
    for (const auto& [type, value] : e->components) {
        const schema::Type* st = schema::find_type(type);
        if (st == nullptr || !st->is_component) continue;
        void* data = world_.get(we, st->hash);
        if (data == nullptr) continue;
        std::vector<schema::Issue> si;
        (void)schema::from_json(*st, value, data, si, refs.codec);
        for (const schema::Issue& s : si) if (s.error) out_.issues.push_back(Issue{std::string(doc_.directory()), e->name, type, s.field, "", s.message});
    }
    if (owner_ != 0) world_.get<SceneOwner>(we)->scene = owner_;
    if (e->stable != 0) world_.get<ecs::StableId>(we)->value = e->stable;
    if (e->parent.valid()) (void)ecs::set_parent(world_, we, out_.entities[e->parent]);
}

void Instantiation::singletons() {
    const RefsOf refs(out_.entities, stable_, world_);
    // a singleton is an entity of its own carrying the one component, named and owned like the document's entities
    for (const auto& [type, value] : doc_.singletons()) {
        const schema::Type* st = schema::find_type(type);
        lacks_types_ = lacks_types_ || st == nullptr;
        if (st == nullptr || !st->is_component) { out_.issues.push_back(Issue{std::string(doc_.directory()), "", type, "", "", "singleton of a type that is not a component, skipped"}); continue; }
        if (with_ && !with_(*st)) continue;
        for (const LocalId id : doc_.all()) if (doc_.find(id)->components.contains(type)) out_.issues.push_back(Issue{std::string(doc_.directory()), doc_.find(id)->name, type, "", "", "an entity carries the scene's singleton type too; the first one in the world applies"});
        bool held = false;
        ecs::Query holders(world_, ecs::QueryDesc{{st->hash}, {}, {}, {}, false});
        holders.each_chunk([&](ecs::ChunkView& v) { held = held || v.count > 0; });
        if (held && type != "Environment") out_.issues.push_back(Issue{std::string(doc_.directory()), "", type, "", "", "another scene in the world carries this singleton already; the first one in the world applies"});
        std::vector<ecs::TypeId> types{st->hash};
        if (owner_ != 0) types.push_back(ecs::type_id<SceneOwner>());
        const ecs::Entity made = world_.create(types);
        if (!made.valid()) { out_.issues.push_back(Issue{std::string(doc_.directory()), "", type, "", "", "the singleton does not fit one chunk (16 KiB per row), it is not created"}); continue; }
        std::vector<schema::Issue> si;
        (void)schema::from_json(*st, value, world_.get(made, st->hash), si, refs.codec);
        for (const schema::Issue& s : si) if (s.error) out_.issues.push_back(Issue{std::string(doc_.directory()), "", type, s.field, "", s.message});
        if (owner_ != 0) world_.get<SceneOwner>(made)->scene = owner_;
        out_.order.push_back(made);
        out_.names.push_back(type);
    }
    if (doc_.space() == WorldSpace::Local) return;
    bool has_config = false;
    ecs::Query existing(world_, ecs::QueryDesc{{ecs::type_id<WorldSpaceConfig>()}, {}, {}, {}, true});
    existing.each_chunk([&](ecs::ChunkView& v) { has_config = has_config || v.count > 0; });
    if (has_config) return;
    std::vector<ecs::TypeId> types{ecs::type_id<WorldSpaceConfig>()};
    if (owner_ != 0) types.push_back(ecs::type_id<SceneOwner>());
    const ecs::Entity made = world_.create(types);
    if (!made.valid()) return;
    world_.get<WorldSpaceConfig>(made)->space = doc_.space();
    if (owner_ != 0) world_.get<SceneOwner>(made)->scene = owner_;
    out_.order.push_back(made);
    out_.names.push_back("WorldSpaceConfig");
}

// First the entities with their component sets, then the values with references resolved and the hierarchy, then what a parent disables.
bool Instantiation::step() {
    if (at_ < ids_.size()) {
        const LocalId id = ids_[at_++];
        switch (pass_) {
            case Pass::Create: create(id); break;
            case Pass::Values: fill(id); break;
            case Pass::Enabled:
                // an entity whose Enabled is false hides with its subtree (Unity's activeInHierarchy)
                if (const auto made = out_.entities.find(id); made != out_.entities.end() && !enabled_in_hierarchy(doc_, id)) world_.set_enabled(made->second, false);
                break;
            case Pass::Done: break;
        }
        return false;
    }
    if (pass_ == Pass::Done) return true;
    if (pass_ == Pass::Create) {
        for (const auto& [id, made] : out_.entities) if (const Entity* e = doc_.find(id); e != nullptr && e->stable != 0) stable_.emplace_back(e->stable, made);
        std::sort(stable_.begin(), stable_.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    } else if (pass_ == Pass::Values) {
        singletons();
    }
    pass_ = static_cast<Pass>(static_cast<std::uint8_t>(pass_) + 1);
    at_ = pass_ == Pass::Done ? ids_.size() : 0;
    return pass_ == Pass::Done;
}

Instantiated instantiate(const Document& doc, ecs::World& world, std::uint32_t owner) {
    JAGE_PROFILE_ZONE("scene.instantiate", "scene");
    Instantiation parts(doc, world, owner);
    while (!parts.step()) {}
    return parts.take();
}

namespace {
constinit thread_local const std::function<std::uint64_t(LocalId)>* t_stable_of = nullptr;

bool ref_in_world(std::string_view text, std::uint64_t& id) {
    id = 0;
    if (text.empty()) return true;
    std::uint64_t stable = 0;
    if (!parse_stable_ref(text, stable)) {
        const LocalId l = LocalId::parse(text);
        stable = l.valid() && t_stable_of != nullptr ? (*t_stable_of)(l) : 0;
    }
    const ecs::Entity found = stable != 0 && t_world != nullptr ? ecs::find_stable(*t_world, stable) : ecs::Entity{};
    id = found.valid() ? found.id() : 0;
    return found.valid();
}
std::string id_text(std::uint64_t id) { return std::to_string(id); }
std::string asset_id_text(std::uint64_t id, std::uint64_t) { return std::to_string(id); }

// What the world keeps beside a document's components.
bool plumbing(ecs::TypeId type) noexcept {
    return type == ecs::type_id<LocalToWorld>() || type == ecs::type_id<SceneOwner>() || type == ecs::type_id<ecs::StableId>() || type == ecs::type_id<ecs::Parent>() || type == ecs::type_id<ecs::Children>();
}

// A value of a component outside the world.
struct Scratch {
    const schema::Type* type;
    std::vector<std::max_align_t> bytes;
    explicit Scratch(const schema::Type& t) : type(&t), bytes(t.size / sizeof(std::max_align_t) + 1) {
        if (t.copy != nullptr && t.defaults != nullptr) t.copy(data(), t.defaults);
        else if (t.defaults != nullptr) std::memcpy(data(), t.defaults, t.size);
    }
    Scratch(Scratch&& o) noexcept : type(std::exchange(o.type, nullptr)), bytes(std::move(o.bytes)) {}
    Scratch& operator=(Scratch&&) = delete;
    ~Scratch() { if (type != nullptr && type->copy != nullptr && type->destroy != nullptr) type->destroy(data()); }
    void* data() noexcept { return bytes.data(); }
};
}  // namespace

bool enabled_in_hierarchy(const Document& doc, LocalId id) {
    for (const Entity* e = doc.find(id); e != nullptr; e = e->parent.valid() ? doc.find(e->parent) : nullptr) {
        const auto en = e->components.find("Enabled");
        const core::json::Value* v = en != e->components.end() ? en->second.find("value") : nullptr;
        if (v != nullptr && v->type() == core::json::Type::Bool && !v->as_bool()) return false;
    }
    return true;
}

ValueUpdate update_values(ecs::World& world, ecs::Entity into, const Entity& e, const std::function<bool(const schema::Type&)>& with, const std::function<std::uint64_t(LocalId)>& stable_of) {
    const ecs::Archetype* archetype = world.archetype_of(into);
    if (archetype == nullptr) return ValueUpdate::Mismatch;
    std::vector<Scratch> values;
    t_world = &world;
    t_stable_of = &stable_of;
    const schema::RefCodec codec{nullptr, &ref_in_world, nullptr, &asset_from_text};
    bool fits = true;
    for (const auto& [name, value] : e.components) {
        const schema::Type* st = schema::find_type(name);
        if (st == nullptr || !st->is_component || !with(*st)) continue;
        if (archetype->column_index(st->hash) < 0) { fits = false; break; }
        Scratch& made = values.emplace_back(*st);
        std::vector<schema::Issue> issues;
        (void)schema::from_json(*st, value, made.data(), issues, codec);
        if (std::any_of(issues.begin(), issues.end(), [](const schema::Issue& i) { return i.error; })) { fits = false; break; }
    }
    t_world = nullptr;
    t_stable_of = nullptr;
    if (!fits) return ValueUpdate::Mismatch;
    std::size_t held = 0;
    for (const ecs::Archetype::Column& c : archetype->columns()) if (!plumbing(c.type) && c.schema != nullptr && c.schema->is_component && with(*c.schema)) ++held;
    std::size_t given = 0;
    for (const Scratch& v : values) given += plumbing(v.type->hash) ? 0u : 1u;
    if (held != given) return ValueUpdate::Mismatch;
    bool written = false;
    const schema::RefCodec ids{&id_text, nullptr, &asset_id_text, nullptr};
    for (Scratch& v : values) {
        const schema::Type& t = *v.type;
        const void* now = world.get_read(into, t.hash);
        const bool same = t.trivial ? std::memcmp(now, v.data(), t.size) == 0 : core::json::write(schema::to_json(t, now, ids)) == core::json::write(schema::to_json(t, v.data(), ids));
        if (same) continue;
        void* row = world.get(into, t.hash);
        if (t.trivial) std::memcpy(row, v.data(), t.size);
        else { t.destroy(row); t.copy(row, v.data()); }
        written = true;
    }
    return written ? ValueUpdate::Written : ValueUpdate::Same;
}

}  // namespace jage::scene
