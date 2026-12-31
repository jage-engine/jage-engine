// A scene's navigation tiles enter the world before its entities are made and leave with it (manual 47, "A scene outside a world").
#include "scene_tiles.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "world_impl.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/scene_hooks.hpp"
#include "jage/schema/schema.hpp"

namespace jage::navigation {
namespace detail {

bool document_settings(const scene::Document& doc, NavSettings& out, bool& present) {
    present = false;
    const auto it = doc.singletons().find("NavSettings");
    if (it == doc.singletons().end()) return true;
    const schema::ReadScope read("navigation");
    const schema::Type* t = schema::find_type("NavSettings");
    std::vector<schema::Issue> issues;
    if (t == nullptr || !schema::from_json(*t, it->second, &out, issues)) return false;
    present = true;
    return true;
}

struct SceneTiles {
    TileSet set;
    bool there = false;
    std::string error;  // why the scene has none
    std::atomic<bool> told{false};  // the error, by the first of the worlds that share this
};

}  // namespace detail

namespace {

// the file a build shipped beside the scene; without one the scene's bake, where this process holds it (a project folder)
bool scene_bytes(const scene::Project& project, const scene::Document& doc, std::vector<std::uint8_t>& bytes, std::string& error, const std::atomic<bool>* stop) {
    const std::string relative = scene::scene_file_path(detail::kSceneFolder, doc.name(), detail::kSceneExtension);
    std::string path, why;
    if (platform::checked_child(project.resolved_root().get(), project.folder(), relative, path, why) && platform::exists(path)) {
        if (platform::read_file(path, bytes)) return true;
        error = relative + " does not read";
        return false;
    }
    for (const scene::SceneFile& f : scene::scene_files())
        if (f.folder == detail::kSceneFolder && f.bake != nullptr) return f.bake(project, doc, bytes, error, stop);
    error = "no " + relative + ": build the project again (jage build)";
    return false;
}

std::shared_ptr<detail::SceneTiles> read_scene(const scene::Project& project, const scene::Document& doc, const std::atomic<bool>* stop) {
    JAGE_PROFILE_ZONE("nav.scene", "navigation");
    auto made = std::make_shared<detail::SceneTiles>();
    detail::SceneTiles& t = *made;
    const std::string name = "scene " + std::string(doc.name());
    NavSettings settings;
    bool present = false;
    if (!detail::document_settings(doc, settings, present)) { t.error = name + ": its NavSettings do not load"; return made; }
    if (!present) return made;
    std::vector<std::uint8_t> bytes;
    std::string error;
    if (!scene_bytes(project, doc, bytes, error, stop)) t.error = name + " has no navigation tiles: " + error;
    else if (bytes.empty()) return made;
    else if (!read_tile_set(bytes, t.set, error)) t.error = name + ": its tile set is refused: " + error;
    else if (t.set.settings_hash != settings_hash(settings)) t.error = name + ": its tiles were baked with other navigation settings: build the project again";
    else t.there = true;
    return made;
}

bool reads(const scene::Document& doc) { return doc.kind() == scene::DocumentKind::Scene && doc.singletons().contains("NavSettings"); }

scene::SceneArrival prepare(const scene::Project& project, const scene::Document& doc, const std::atomic<bool>* stop) {
    return [tiles = read_scene(project, doc, stop)](ecs::World& world) { detail::world_of(world).ahead = tiles; };
}

void entering(ecs::World& world, const scene::Project& project, std::uint32_t scene, const scene::Document& doc) {
    detail::NavWorld* const held = detail::find_world(world);
    std::shared_ptr<detail::SceneTiles> tiles = held != nullptr ? std::exchange(held->ahead, nullptr) : nullptr;
    if (!reads(doc)) return;
    if (tiles == nullptr) {
        const core::LoadWait wait("the navigation tiles of a scene that no job read ahead; Scenes.LoadAsync reads them beside the frames", doc.name());
        tiles = read_scene(project, doc, nullptr);
    }
    std::string error = tiles->error;
    if (error.empty() && !tiles->there) return;
    const bool last = tiles.use_count() == 1;  // no other world takes them
    if (error.empty() && !detail::install_set(world, last ? std::move(tiles->set) : tiles->set, false, error)) error = "scene " + std::string(doc.name()) + ": " + error;
    if (!error.empty()) {
        if (!tiles->told.exchange(true)) core::emit(core::Severity::Error, "navigation", error);
        return;
    }
    detail::world_of(world).scene = scene;
    detail::world_of(world).of_scene = true;
}

void left(ecs::World& world, std::uint32_t scene) {
    detail::NavWorld* w = detail::find_world(world);
    if (w == nullptr || !w->of_scene || w->scene != scene) return;
    w->meshes.clear();
    w->sources.clear();
    w->carved.clear();
    w->loaded = TileSet{};
    w->of_scene = false;
    detail::meshes_replaced(world);
}

const schema::Registration g_listener{[] { scene::add_scene_listener(scene::SceneListener{&entering, &left, &reads, &prepare}); }};

}  // namespace
}  // namespace jage::navigation
