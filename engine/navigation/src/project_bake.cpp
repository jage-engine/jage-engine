// The bake of a scene outside a world: the expanded document in a world of its own, through the run-time bake and the derivation cache.
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "scene_tiles.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/navigation/bake_world.hpp"
#include "jage/physics/document_meshes.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/scene_hooks.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"
#include "jage/spline/spline.hpp"
#include "jage/water/water.hpp"

namespace jage::navigation {
namespace {

template <typename T> void mix(core::Sha256Stream& h, const T& v) { h.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&v), sizeof v)); }
void mix_text(core::Sha256Stream& h, std::string_view text) { mix(h, static_cast<std::uint64_t>(text.size())); h.update(text); }

bool bake_file(const scene::Project& project, const scene::Document& expanded, std::vector<std::uint8_t>& bytes, std::string& error, const std::atomic<bool>* stop) {
    bytes.clear();
    bool present = false;
    std::vector<MissingTile> missing;
    if (!bake_scene_tiles(project, expanded, bytes, present, missing, error, stop)) return false;
    for (const MissingTile& m : missing)
        core::emit(core::Severity::Error, "navigation", "scene " + std::string(expanded.name()) + " ships without a navigation tile: " + m.reason + (m.profile != 0 ? " (profile " + std::to_string(m.profile) + ")" : ""));
    return true;
}

constexpr const char* kStopped = "the bake was stopped";
bool is_set(const std::atomic<bool>* stop) noexcept { return stop != nullptr && stop->load(std::memory_order_acquire); }

// What gives the tiles their form, besides the hierarchy. All of it is the engine's: a script reload may change any other type under the
// bake's world, where no lock holds it back.
constexpr ecs::TypeId kRead[] = {
    ecs::type_id<scene::Transform>(), ecs::type_id<scene::AffineTransform>(),
    ecs::type_id<csg::CsgBody>(), ecs::type_id<csg::CsgCombine>(), ecs::type_id<csg::CsgBrush>(),
    ecs::type_id<physics::Collider>(), ecs::type_id<physics::RigidBody>(),
    ecs::type_id<NavSettings>(), ecs::type_id<NavModifier>(), ecs::type_id<NavModifierVolume>(),
    ecs::type_id<water::Water>(), ecs::type_id<water::LakeOutline>(), ecs::type_id<spline::Spline>(), ecs::type_id<spline::SplineSweep>(),
};
bool reads(ecs::TypeId type) noexcept { return std::ranges::find(kRead, type) != std::end(kRead); }
// A place alone gives no tile its form: a light or a camera that moves bakes nothing.
bool gives_form(ecs::TypeId type) noexcept { return reads(type) && type != ecs::type_id<scene::Transform>() && type != ecs::type_id<scene::AffineTransform>(); }

// The part of a scene the tiles come from, which the key names and the bake reads: the objects that give form and all above them, each
// with its components of kRead and its Enabled.
scene::Document form_of(const scene::Document& expanded) {
    const std::vector<scene::LocalId> ids = expanded.all();  // a parent before its children
    std::set<scene::LocalId> kept;
    for (auto id = ids.rbegin(); id != ids.rend(); ++id) {
        const scene::Entity& e = *expanded.find(*id);
        if (!kept.contains(*id) && std::ranges::none_of(e.components, [](const auto& c) { return gives_form(core::fnv1a64(c.first)); })) continue;
        kept.insert(*id);
        if (e.parent.valid()) kept.insert(e.parent);
    }
    scene::Document form;
    form.set_space(expanded.space());
    for (const scene::LocalId id : ids) {
        if (!kept.contains(id)) continue;
        const scene::Entity& e = *expanded.find(id);
        scene::Entity& made = form.create({}, e.parent, id, e.stable);
        made.stable = e.stable;
        for (const auto& [type, value] : e.components) if (type == "Enabled" || reads(core::fnv1a64(type))) made.components.emplace(type, value);
    }
    for (const auto& [type, value] : expanded.singletons()) if (reads(core::fnv1a64(type))) form.singletons().emplace(type, value);
    return form;
}

// An object goes by its place in the tree, not by its local id: a new object moves the ids of what prefabs bring.
void mix_form(core::Sha256Stream& h, const scene::Document& form) {
    const auto values = [&h](const std::map<std::string, core::json::Value>& of) {
        mix(h, static_cast<std::uint64_t>(of.size()));
        for (const auto& [type, value] : of) { mix_text(h, type); mix_text(h, core::json::write(value)); }
    };
    mix(h, form.space());
    values(form.singletons());
    std::map<scene::LocalId, std::uint64_t> place;
    std::uint64_t count = 0;
    for (const scene::LocalId id : form.all()) {
        const scene::Entity& e = *form.find(id);
        place[id] = ++count;
        mix(h, e.parent.valid() ? place[e.parent] : std::uint64_t{0});
        mix(h, e.stable);
        values(e.components);
    }
}

// The mesh a CsgBody is cut from comes from what this process has bound, and until then the body is empty: the scene does not say which.
core::Sha256 body_meshes(const scene::Document& form) {
    core::Sha256Stream h;
    for (const scene::LocalId id : form.all()) {
        const auto& components = form.find(id)->components;
        const auto body = components.find("CsgBody");
        const core::json::Value* source = body != components.end() ? body->second.find("source") : nullptr;
        const core::json::Value* mesh = source != nullptr ? source->find("mesh") : nullptr;
        if (mesh == nullptr || mesh->type() != core::json::Type::String || mesh->as_string().empty()) continue;
        csg::Solid solid;
        csg::Mesh shape;
        std::string why;
        const bool bound = csg::find_mesh(std::strtoull(mesh->as_string().c_str(), nullptr, 16), solid) && solid.to_mesh(shape, why);
        mix(h, bound ? shape.hash() : std::uint64_t{0});
    }
    return h.finish();
}

// What the bake reads of the scene, from a world of its own; the types are read while its entities are made and not after.
bool read_scene_geometry(const scene::Document& form, WorldGeometry& out, std::string& why, const std::atomic<bool>* stop) {
    constexpr std::int64_t kPartNs = 20'000'000;
    ecs::World world;
    physics::mark_bake_world(world);
    {
        std::optional<schema::ReadScope> read(std::in_place, "navigation");
        scene::Instantiation entities(form, world, 0, [](const schema::Type& t) { return reads(t.hash); });
        for (std::int64_t began = platform::monotonic_ns(); !is_set(stop) && !entities.step();) {
            if (platform::monotonic_ns() - began < kPartNs) continue;
            read.reset();  // a type that changes waits for this part alone
            read.emplace("navigation");
            began = platform::monotonic_ns();
        }
    }
    bool gathered = false;
    const std::function<void()> parts[] = {
        [&] { csg::update(world, true); },
        [&] { csg::update_combines(world, true); },
        [&] { scene::TransformSystem transforms; (void)transforms.update(world); },
        [&] { physics::sync(world); },
        [&] { gathered = read_world_geometry(world, out, why); },
    };
    for (const std::function<void()>& part : parts) if (!is_set(stop)) part();
    physics::release(world);
    csg::release(world);
    if (!gathered && is_set(stop)) why = kStopped;
    return gathered;
}

const schema::Registration g_file{[] { scene::add_scene_file(scene::SceneFile{detail::kSceneFolder, detail::kSceneExtension, &bake_file}); }};

}  // namespace

bool bake_scene_tiles(const scene::Project& project, const scene::Document& expanded, std::vector<std::uint8_t>& bytes, bool& present, std::vector<MissingTile>& missing, std::string& error, const std::atomic<bool>* stop) {
    bytes.clear();
    NavSettings settings;
    if (!detail::document_settings(expanded, settings, present)) { error = "its NavSettings do not load"; return false; }
    if (!present || expanded.kind() != scene::DocumentKind::Scene) { present = false; return true; }
    std::set<std::uint64_t> meshes;
    std::vector<std::string> issues;
    const physics::MeshHold held(scene::document_asset_ids(expanded));  // a release while this runs counts no user of them
    if (!physics::bind_document_meshes(project, expanded, meshes, issues, physics::MeshOwner::Scenes)) {
        error = issues.empty() ? "the scene's collider meshes are still importing" : issues.front();
        return false;
    }
    const scene::Document form = form_of(expanded);
    core::Sha256Stream h;
    h.update(kBakeRules);
    h.update(" scene");
    h.update(recast_version());
    mix(h, physics::static_block_format());
    mix(h, settings_hash(settings));
    mix_form(h, form);
    const core::Sha256 cut_from = body_meshes(form);
    h.update(std::span<const std::uint8_t>(cut_from.bytes));
    const std::vector<std::uint64_t> ids(meshes.begin(), meshes.end());
    std::vector<core::Sha256> digests;
    physics::mesh_asset_digests(project, ids, digests);
    for (std::size_t i = 0; i < ids.size(); ++i) {
        mix(h, ids[i]);
        if (i < digests.size()) h.update(std::span<const std::uint8_t>(digests[i].bytes.data(), 32));
    }
    if (is_set(stop)) { error = kStopped; return false; }
    const std::string root(project.folder());
    assets::DerivationCache cache(platform::join(root, "cache/derived"), assets::cache_server_for_project(root), assets::derivation_cache_max_bytes_for_project(root));
    std::vector<std::uint8_t> partial;
    std::string why;
    const bool ok = cache.derive(h.finish(), [&](std::vector<std::uint8_t>& out) {
        physics::link_physics_components();
        link_navigation_components();
        WorldGeometry geometry;
        if (!read_scene_geometry(form, geometry, why, stop)) return false;
        const bool bound_anew = !(body_meshes(form) == cut_from);
        TileSet set;
        if (!bake_world_tiles(geometry, set, missing, why, stop)) return false;
        out = write_tile_set(set);
        if (missing.empty() && !bound_anew) return true;
        partial = std::move(out);  // the cache keeps no tile set with a gap, nor one whose key names other meshes than it was baked from
        return false;
    }, bytes);
    if (!partial.empty()) { bytes = std::move(partial); return true; }
    if (!ok) { error = why.empty() ? "the tiles' derivation failed" : why; return false; }
    return true;
}

}  // namespace jage::navigation
