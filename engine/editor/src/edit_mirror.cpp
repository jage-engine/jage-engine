// The edit mirror: the active document with its prefabs expanded, instantiated once per edit for every view that draws Edit Mode.
#include "jage/editor/edit_mirror.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <utility>

#include "jage/animation/system.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/csg/brush.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/editor/edit_systems.hpp"
#include "jage/player/tiles.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/scene_hooks.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::string_view kStateKey = "editor.edit_mirror";

// Ensures the player's sprite tile dresser is linked whenever the editor is linked (including editor test binaries).
const schema::Registration kRegisterEditTileDresser{[] { physics::set_tile_dresser(&player::draw_tile_chunk, &player::draws_tile_sprites); }};

// First non-empty SpriteRenderer asset on a prefab template subtree, shown as the tile picture in Edit Mode.
std::uint64_t prefab_picture_sprite(const ecs::World& world, ecs::Entity root) {
    std::vector<ecs::Entity> walk{root};
    for (std::size_t i = 0; i < walk.size() && walk.size() < 256; ++i) {
        const ecs::Entity cur = walk[i];
        if (!world.alive(cur)) continue;
        if (const auto* sr = world.get_read<renderer::SpriteRenderer>(cur); sr != nullptr && sr->sprite.id != 0) return sr->sprite.id;
        for (const schema::EntityRef ch : ecs::children_of(world, cur)) walk.push_back(ecs::Entity::from_id(ch.id));
    }
    return 0;
}

// every mirror's counters draw from one sequence: a reader that outlives a mirror never sees a value again
std::atomic<std::uint64_t> g_counter{0};
std::uint64_t next_counter() noexcept { return g_counter.fetch_add(1, std::memory_order_relaxed) + 1; }

// Deep equality of two JSON values (component values of the mirror).
bool same(const Value& a, const Value& b) {
    if (a.is_number() && b.is_number()) return a.as_double() == b.as_double();
    if (a.type() != b.type()) return false;
    switch (a.type()) {
        case core::json::Type::Null: return true;
        case core::json::Type::Bool: return a.as_bool() == b.as_bool();
        case core::json::Type::String: return a.as_string() == b.as_string();
        case core::json::Type::Array: {
            const Array& x = a.as_array(); const Array& y = b.as_array();
            if (x.size() != y.size()) return false;
            for (std::size_t i = 0; i < x.size(); ++i) if (!same(x[i], y[i])) return false;
            return true;
        }
        case core::json::Type::Object: {
            const Object& x = a.as_object(); const Object& y = b.as_object();
            if (x.size() != y.size()) return false;
            for (std::size_t i = 0; i < x.size(); ++i) if (x[i].first != y[i].first || !same(x[i].second, y[i].second)) return false;
            return true;
        }
        default: return false;
    }
}

// Entity references of the mirror's components resolve through its own map while values are written.
constinit thread_local const std::map<scene::LocalId, ecs::Entity>* t_mirror = nullptr;
constinit thread_local const ecs::World* t_mirror_world = nullptr;
std::string ref_to_text(std::uint64_t) { return {}; }
bool ref_from_text(std::string_view text, std::uint64_t& id) {
    id = 0;
    if (text.empty()) return true;
    if (std::uint64_t stable = 0; scene::parse_stable_ref(text, stable)) {
        const ecs::Entity found = t_mirror_world != nullptr ? ecs::find_stable(*t_mirror_world, stable) : ecs::Entity{};
        if (!found.valid()) return false;
        id = found.id();
        return true;
    }
    const scene::LocalId l = scene::LocalId::parse(text);
    if (!l.valid() || t_mirror == nullptr) return false;
    const auto it = t_mirror->find(l);
    if (it == t_mirror->end()) return false;
    id = it->second.id();
    return true;
}
std::string asset_to_text(std::uint64_t, std::uint64_t) { return {}; }
bool asset_from_text(std::string_view text, std::uint64_t, std::uint64_t& id) { id = text.empty() ? 0 : std::strtoull(std::string(text).c_str(), nullptr, 16); return true; }

std::uint64_t type_revision(const std::string& name) {
    const schema::Type* t = schema::find_type(name);
    return t != nullptr ? t->revision : 0;
}

bool enabled_value(const scene::Entity& e) {
    const auto en = e.components.find("Enabled");
    const Value* v = en != e.components.end() ? en->second.find("value") : nullptr;
    return v == nullptr || v->type() != core::json::Type::Bool || v->as_bool();
}

// The mirror's entity set, hierarchy, component types and enabled flags agree: values can be written in place.
bool same_structure(const scene::Document& a, const scene::Document& b) {
    if (a.singletons().size() != b.singletons().size()) return false;
    for (const auto& entry : a.singletons()) if (!b.singletons().contains(entry.first)) return false;
    const std::vector<scene::LocalId> ia = a.all(), ib = b.all();
    if (ia != ib) return false;
    for (const scene::LocalId id : ia) {
        const scene::Entity* x = a.find(id);
        const scene::Entity* y = b.find(id);
        if (x->parent != y->parent || x->components.size() != y->components.size() || enabled_value(*x) != enabled_value(*y)) return false;
        for (auto i = x->components.begin(), j = y->components.begin(); i != x->components.end(); ++i, ++j) if (i->first != j->first) return false;
    }
    return true;
}

}  // namespace

scene::LocalId document_owner(const scene::Document& active, const scene::Document& expanded, scene::LocalId id) {
    for (const scene::Entity* e = expanded.find(id); e != nullptr; e = e->parent.valid() ? expanded.find(e->parent) : nullptr)
        if (active.find(e->id) != nullptr) return e->id;
    return {};
}

EditMirror::EditMirror(Session& session) : s_(session), revision_(next_counter()), structure_(next_counter()), binding_(next_counter()), transforms_(next_counter()) {}
EditMirror::~EditMirror() {
    tile_streamer_.reset();
    if (observer_ && world_ != nullptr) std::exchange(observer_, {})(world_.get(), nullptr);
    if (world_ != nullptr) scripting::untrack_world(*world_);
}

ecs::Entity EditMirror::entity(scene::LocalId id) const noexcept {
    const auto it = entities_.find(id);
    return it != entities_.end() ? it->second : ecs::Entity{};
}

scene::LocalId EditMirror::owner_of(std::uint64_t world_entity) const noexcept {
    const auto it = owner_.find(world_entity);
    return it != owner_.end() ? it->second : scene::LocalId{};
}

bool EditMirror::types_moved() {
    const std::uint64_t now = schema::registration_revision();
    if (std::exchange(registered_, now) == now) return false;
    return std::any_of(types_.begin(), types_.end(), [](const auto& t) { return type_revision(t.first) != t.second; });
}

void EditMirror::rebuild(std::unique_ptr<scene::Document> expanded) {
    // the project's systems hold the world: they end while it stands
    tile_streamer_.reset();
    if (EditSystemsRun* run = world_ != nullptr ? find_edit_systems(s_) : nullptr; run != nullptr) run->world_leaves(*world_);
    const std::unique_ptr<ecs::World> before = std::exchange(world_, std::make_unique<ecs::World>());
    if (before != nullptr) scripting::untrack_world(*before);
    scripting::track_world(*world_);  // a component that changes its layout takes the rows along until sync reads the document again
    entities_.clear();
    singletons_.clear();
    owner_.clear();
    types_.clear();
    registered_ = schema::registration_revision();
    const OpenDocument* d = s_.active();
    if (expanded != nullptr) {
        const auto used = [&](const std::string& type) { if (!types_.contains(type)) types_.emplace(type, type_revision(type)); };
        for (const scene::LocalId id : expanded->all()) for (const auto& [type, value] : expanded->find(id)->components) used(type);
        for (const auto& [type, value] : expanded->singletons()) used(type);
        const scene::Instantiated inst = scene::instantiate(*expanded, *world_);
        if (s_.project() != nullptr) {
            if (auto bind = scene::prepare_scene_files(*s_.project(), *expanded, false)) bind(*world_, inst.order);
        }
        entities_ = inst.entities;
        animation::name_entities(*world_, inst.order, inst.names);  // a sequence poses an actor by its bones' names
        // instantiate appends the singleton entities after the local ids.
        for (std::size_t i = entities_.size(); i < inst.order.size(); ++i) singletons_.emplace(inst.names[i], inst.order[i]);
        for (const auto& [id, e] : entities_) owner_[e.id()] = d != nullptr ? document_owner(*d->doc, *expanded, id) : scene::LocalId{};
    }
    if (before != nullptr) csg::adopt_combines(*before, *world_);  // a greybox stays on screen until its changed tree's result is ready
    expanded_ = std::move(expanded);
    ++stats_.rebuilds;
    revision_ = next_counter();
    structure_ = next_counter();
    binding_ = next_counter();
    if (observer_) observer_(before.get(), world_.get());
}

void EditMirror::refresh_scene_files() {
    if (!world_ || !expanded_ || !s_.project()) return;
    if (auto bind = scene::prepare_scene_files(*s_.project(), *expanded_, false)) {
        std::vector<ecs::Entity> rows;
        rows.reserve(entities_.size());
        for (const auto& pair : entities_) rows.push_back(pair.second);
        bind(*world_, rows);
        binding_ = next_counter();
    }
}

bool EditMirror::stream_edit_tiles(const physics::TileViewRect& view, bool show, physics::TileStats& stats, std::string& error) {
    stats = {};
    error.clear();
    if (!world_) return true;
    if (!tile_streamer_) tile_streamer_ = std::make_unique<physics::TileStreamer>(*world_);
    if (!tile_streamer_->wanted()) return true;
    if (!show) {
        tile_streamer_->clear_view(stats);
        if (stats.unloaded > 0) world_->advance_tick();
        return true;
    }
    const bool ok = tile_streamer_->update_view(view, stats, error, &prefab_picture_sprite);
    if (stats.loaded > 0 || stats.unloaded > 0) world_->advance_tick();
    return ok;
}

bool EditMirror::sync(std::string& error) {
    (void)error;
    OpenDocument* d = s_.active();
    const bool same_project = project_ == s_.project_revision();
    if (d == nullptr) {
        if (world_ == nullptr || doc_ != nullptr || !same_project) { rebuild(nullptr); prefabs_.reset(); doc_ = nullptr; project_ = s_.project_revision(); }
        else ++stats_.unchanged;
        return true;
    }
    const std::uint64_t sequence = d->undo->sequence();
    // a selection step moves the undo sequence and no content: nothing to bring over
    const std::uint64_t prefab_rev = s_.prefab_revision();
    const bool typed = types_moved();
    if (world_ != nullptr && !typed && same_project && doc_ == d->doc.get() && prefab_revision_ == prefab_rev && (sequence_ == sequence || content_ == d->revision)) { sequence_ = sequence; ++stats_.unchanged; return true; }
    JAGE_PROFILE_ZONE("editor.mirror.sync", "editor");
    const bool same_doc = same_project && doc_ == d->doc.get();
    const bool held = s_.in_window();
    if (held) prefabs_.reset();
    else if (!same_doc || prefabs_ == nullptr || prefab_revision_ != prefab_rev) prefabs_ = std::make_unique<scene::PrefabCache>();
    else prefabs_->forget_misses();
    scene::PrefabCache& prefabs = held ? s_.held_prefabs() : *prefabs_;
    auto fresh = std::make_unique<scene::Document>();
    std::vector<scene::Issue> issues;
    (void)scene::expand_prefabs(*d->doc, s_.prefab_loader(prefabs), *fresh, issues, prefabs);
    if (world_ != nullptr && !typed && same_doc && expanded_ != nullptr && same_structure(*expanded_, *fresh)) {
        bool water_changed = false;
        // the common edit: values of components the mirror already has, written in place
        world_->advance_tick();
        const schema::RefCodec codec{&ref_to_text, &ref_from_text, &asset_to_text, &asset_from_text};
        t_mirror = &entities_;
        t_mirror_world = world_.get();
        bool rebind = false, transform_changed = false;
        for (const auto& [name, made] : singletons_) {
            const auto now = fresh->singletons().find(name);
            const auto was = expanded_->singletons().find(name);
            if (now == fresh->singletons().end() || was == expanded_->singletons().end() || same(now->second, was->second)) continue;
            const schema::Type* st = schema::find_type(name);
            void* data = st != nullptr && st->is_component ? world_->get(made, st->hash) : nullptr;
            if (data == nullptr) continue;
            std::vector<schema::Issue> issues_now;
            (void)schema::from_json(*st, now->second, data, issues_now, codec);
            rebind = true;
        }
        for (const scene::LocalId id : fresh->all()) {
            const scene::Entity* now = fresh->find(id);
            const scene::Entity* was = expanded_->find(id);
            const auto made = entities_.find(id);
            if (made == entities_.end()) continue;
            for (auto i = now->components.begin(), j = was->components.begin(); i != now->components.end(); ++i, ++j) {
                if (same(i->second, j->second)) continue;
                const schema::Type* st = schema::find_type(i->first);
                void* data = st != nullptr && st->is_component ? world_->get(made->second, st->hash) : nullptr;
                if (data == nullptr) continue;
                std::vector<schema::Issue> si;
                (void)schema::from_json(*st, i->second, data, si, codec);
                if (i->first == "Water") water_changed = true;
                if (i->first == "Transform" || i->first == "AffineTransform") transform_changed = true;
                else rebind = true;
            }
        }
        t_mirror = nullptr;
        t_mirror_world = nullptr;
        expanded_ = std::move(fresh);
        if (water_changed) refresh_scene_files();
        ++stats_.in_place;
        if (rebind || transform_changed) revision_ = next_counter();
        if (rebind) binding_ = next_counter();
        if (transform_changed) transforms_ = next_counter();
    } else {
        // the prefab refusals once per rebuild, never per edit
        for (const scene::Issue& i : issues) if (i.field == "prefab") s_.log(core::Severity::Warning, "viewport", i.text());
        rebuild(std::move(fresh));
    }
    doc_ = d->doc.get();
    sequence_ = sequence;
    content_ = d->revision;
    project_ = s_.project_revision();
    prefab_revision_ = prefab_rev;
    return true;
}

EditMirror& edit_mirror(Session& s) {
    std::unique_ptr<CommandState>& state = s.command_state(kStateKey);
    if (state == nullptr) state = std::make_unique<EditMirror>(s);
    return static_cast<EditMirror&>(*state);
}

EditMirror* find_edit_mirror(Session& s) { return static_cast<EditMirror*>(s.command_state(kStateKey).get()); }

void release_edit_mirror(Session& s) { s.command_state(kStateKey).reset(); }

}  // namespace jage::editor
