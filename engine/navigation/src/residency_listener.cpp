// The residency listener: a chunk's section 7 tiles enter the world's meshes in place at its activation and leave at its deactivation (manual 47).
#include <algorithm>

#include "world_impl.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/streaming/residency.hpp"

namespace jage::navigation {
namespace {

constexpr std::uint32_t kSlotsWithoutIndex = 4096;

void activated(streaming::Residency& residency, ecs::World& world, std::uint32_t unit, std::uint64_t) {
    JAGE_PROFILE_ZONE("nav.tiles", "navigation");
    const streaming::ServerPackage* p = residency.package(unit);
    if (p == nullptr || p->navigation.empty()) return;
    const std::span<std::uint8_t> bytes = residency.package_bytes(unit);
    const std::size_t at = static_cast<std::size_t>(p->navigation.data() - bytes.data());
    if (at + p->navigation.size() > bytes.size()) return;
    TileSetView view;
    std::string error;
    const std::string name = "chunk " + std::to_string(unit);
    if (!view_tile_set(bytes.subspan(at, p->navigation.size()), view, error)) { core::emit(core::Severity::Error, "navigation", name + ": section 7 is refused: " + error); return; }
    detail::NavWorld& w = detail::world_of(world);
    const streaming::WorldIndex* index = residency.index();
    const std::span<const streaming::NavigationEntry> sized = index != nullptr ? index->navigation() : std::span<const streaming::NavigationEntry>{};
    if (!sized.empty() && sized[0].settings_hash != view.settings_hash) {
        core::emit(core::Severity::Error, "navigation", name + ": section 7 was baked with other navigation settings than the world index names: bake the package again");
        return;
    }
    // the meshes are made anew for this chunk's settings when none is resident, or when the index names them (a swap to other settings)
    const bool empty = w.unit_tiles.empty() && std::all_of(w.meshes.begin(), w.meshes.end(), [](const std::unique_ptr<Mesh>& m) { return m->stats().tiles == 0; });
    const bool named = !sized.empty() && w.settings_hash != view.settings_hash;
    if (w.meshes.empty() || empty || named) {
        w.changing = true;
        for (const auto& [u, tiles] : w.unit_tiles)
            for (const detail::UnitTile& t : tiles) (void)w.meshes[t.profile]->remove_tile(t.x, t.z, t.layer);
        const bool dropped = !w.unit_tiles.empty();
        w.unit_tiles.clear();
        w.sources.clear();
        w.loaded = TileSet{};
        w.runtime = false;
        w.changing = false;
        if (dropped) detail::meshes_replaced(world);
        NavSettings settings;
        std::vector<std::uint32_t> slots;
        for (std::size_t i = 0; i < view.profiles.size(); ++i) {
            settings.profiles.push_back(view.profiles[i].profile);
            slots.push_back(i < sized.size() ? sized[i].tiles : kSlotsWithoutIndex);
        }
        if (!detail::install(w, settings, slots, error)) { core::emit(core::Severity::Error, "navigation", name + ": " + error); return; }
        w.settings_hash = view.settings_hash;
        detail::apply_world_settings(world);
    }
    if (w.settings_hash != view.settings_hash || w.meshes.size() != view.profiles.size()) {
        core::emit(core::Severity::Error, "navigation", name + ": section 7 was baked with other navigation settings than the resident chunks: bake the package again");
        return;
    }
    w.changing = true;
    w.residency = &residency;
    w.index = index;
    std::vector<detail::UnitTile>& mine = w.unit_tiles[unit];
    for (std::size_t pi = 0; pi < view.profiles.size(); ++pi)
        for (const TileView& t : view.profiles[pi].tiles) {
            if (!w.meshes[pi]->add_tile(t.mesh_data, error)) { core::emit(core::Severity::Error, "navigation", name + ": " + error); continue; }
            mine.push_back(detail::UnitTile{static_cast<std::uint32_t>(pi), t.x, t.z, t.layer});
            w.sources[detail::SourceKey{static_cast<std::uint32_t>(pi), t.z, t.x, t.layer}] = detail::TileSource{t.layer_data, t.mesh_data, true, false};
        }
    w.changing = false;
    // a resident obstacle's footprint carves the new tiles in this commit, so no tick sees them uncarved
    std::vector<detail::SourceKey> reached, keys;
    for (const auto& [entity, c] : w.carved) detail::tiles_of(w, c.carve, reached);
    for (const detail::SourceKey& k : reached)
        for (const detail::UnitTile& t : mine)
            if (std::get<0>(k) == t.profile && std::get<1>(k) == t.z && std::get<2>(k) == t.x && std::get<3>(k) == t.layer) keys.push_back(k);
    if (!keys.empty()) detail::carve_tiles(world, w, keys, {}, true);
    detail::refresh_links(world, w, true);
    w.warned_no_mesh = false;
    for (std::uint32_t pi = 0; pi < view.profiles.size(); ++pi) detail::tiles_changed(world, pi, {}, true);
}

void deactivating(streaming::Residency& residency, ecs::World& world, std::uint32_t unit, std::uint64_t) {
    JAGE_PROFILE_ZONE("nav.tiles", "navigation");
    detail::NavWorld* w = detail::find_world(world);
    if (w == nullptr) return;
    const auto it = w->unit_tiles.find(unit);
    if (it == w->unit_tiles.end()) return;
    w->changing = true;
    for (const detail::UnitTile& t : it->second) {
        (void)w->meshes[t.profile]->remove_tile(t.x, t.z, t.layer);
        w->sources.erase(detail::SourceKey{t.profile, t.z, t.x, t.layer});
    }
    w->changing = false;
    const std::vector<detail::UnitTile> left = std::move(it->second);
    w->unit_tiles.erase(it);
    if (w->residency == &residency) w->index = residency.index();
    detail::refresh_links(world, *w, true);
    for (std::uint32_t pi = 0; pi < w->meshes.size(); ++pi) detail::tiles_changed(world, pi, left, false);
}

// the residency's packages go with it: its tiles leave the meshes, so none points into freed bytes and a new residency adds them again
void ended(streaming::Residency& residency, ecs::World& world) {
    detail::NavWorld* w = detail::find_world(world);
    if (w == nullptr || w->residency != &residency) return;
    w->changing = true;
    for (const auto& [unit, tiles] : w->unit_tiles)
        for (const detail::UnitTile& t : tiles) (void)w->meshes[t.profile]->remove_tile(t.x, t.z, t.layer);
    w->changing = false;
    w->unit_tiles.clear();
    w->sources.clear();
    w->residency = nullptr;
    w->index = nullptr;
    detail::refresh_links(world, *w, true);
    detail::meshes_replaced(world);
}

const schema::Registration g_listener{[] { streaming::add_chunk_listener(streaming::ChunkListener{&activated, &deactivating, &ended}); }};

}  // namespace
}  // namespace jage::navigation
