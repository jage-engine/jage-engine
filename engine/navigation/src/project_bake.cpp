// The bake of a scene outside a world: the expanded document in a world of its own, through the run-time bake and the derivation cache.
#include <algorithm>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "scene_tiles.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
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

// What the bake reads of the scene, from a world of its own; the types are read while its entities are made and not after.
bool read_scene_geometry(const scene::Document& expanded, WorldGeometry& out, std::string& why, const std::atomic<bool>* stop) {
    constexpr std::int64_t kPartNs = 20'000'000;
    ecs::World world;
    physics::mark_bake_world(world);
    {
        std::optional<schema::ReadScope> read(std::in_place, "navigation");
        scene::Instantiation entities(expanded, world, 0, [](const schema::Type& t) { return std::ranges::find(kRead, t.hash) != std::end(kRead); });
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
    core::Sha256Stream h;
    h.update(kBakeRules);
    h.update(" scene");
    h.update(recast_version());
    mix(h, physics::static_block_format());
    mix(h, settings_hash(settings));
    mix(h, expanded.content_hash());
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
        if (!read_scene_geometry(expanded, geometry, why, stop)) return false;
        TileSet set;
        if (!bake_world_tiles(geometry, set, missing, why, stop)) return false;
        out = write_tile_set(set);
        if (missing.empty()) return true;
        partial = std::move(out);  // the cache keeps no tile set with a gap
        return false;
    }, bytes);
    if (!missing.empty() && !partial.empty()) { bytes = std::move(partial); return true; }
    if (!ok) { error = why.empty() ? "the tiles' derivation failed" : why; return false; }
    return true;
}

}  // namespace jage::navigation
