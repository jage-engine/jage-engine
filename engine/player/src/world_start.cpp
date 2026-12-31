#include "jage/player/world_start.hpp"

#include "jage/core/profile_stream.hpp"
#include "jage/schema/schema.hpp"

namespace jage::player {

bool prepare_world(const WorldStartDesc& d, PreparedWorld& out, std::string& error) {
    JAGE_PROFILE_ZONE("stream.prepare", "player");
    const scene::Project& project = *d.project;
    const auto step = [&](std::string_view name) {
        if (d.stop != nullptr && d.stop->load(std::memory_order_acquire)) { error = "stopped"; return false; }
        if (d.work != nullptr) d.work->step(name);
        return true;
    };
    out.world = d.world;
    if (d.pack) {
        core::ProfileStep packages("Check world packages", "Streaming");
        if (!step("Checking the world's files") || !streaming::pack_world(project, d.world, streaming::PackageTarget::Client, 0, out.pack, error, d.pack_wait_seconds, d.stop, d.bake_beside, d.leave_out_newer)) return false;
        packages.finish(out.pack.chunks);
    } else {
        out.pack.index = d.index_path;
    }
    core::ProfileStep index_step("World index and asset databases", "Streaming");
    if (!step("Reading the world's index")) return false;
    out.index = std::make_unique<streaming::WorldIndex>();
    if (out.pack.pending == nullptr ? !streaming::WorldIndex::read(out.pack.index, *out.index, error) : !streaming::WorldIndex::parse(out.pack.index_bytes, *out.index, error)) return false;
    if (d.pack) {
        const auto paths_of = [&](streaming::PackageTarget target, std::vector<std::string>& paths) {
            paths.assign(out.index->unit_count(), {});
            for (std::uint32_t u = 0; u < out.index->unit_count(); ++u)
                if (const streaming::PackageEntry* e = out.index->package(target, u); e != nullptr && e->present()) paths[u] = streaming::packed_package_path(project, d.world, target, out.index->unit_name(u));
        };
        paths_of(streaming::PackageTarget::Client, out.paths);
        paths_of(streaming::PackageTarget::Proxy, out.proxy_paths);
    }
    if (!step("Opening the asset index") || !renderer::StreamedAssets::open_databases(project, out.databases, error)) return false;
    index_step.finish();
#if JAGE_PLAYER_TERRAIN
    core::ProfileStep ground_step("Prepare terrain layers and ground", "Terrain");
    if (!step("Preparing the terrain")) return false;
    const WorldTerrainDesc terrain{.project = &project, .profile = d.profile, .index_path = out.pack.index, .index = out.index.get(), .derivations = &out.databases.callers->derivations(), .stop = d.stop};
    if (!prepare_world_terrain(terrain, out.terrain, error)) return false;
    ground_step.finish();
    core::ProfileStep vegetation_step("Prepare vegetation", "Vegetation");
    if (!out.terrain.present || !step("Preparing the vegetation")) return !out.terrain.present;
    {
        const schema::ReadScope types("player");
        if (!vegetation::open_world(project, d.world, out.cells, out.cells_error)) { out.cells.table_present = false; return true; }
    }
    if (!out.cells.table_present) return true;
    out.cells_db = std::make_unique<assets::Database>(project.resolved_root());
    if (!out.cells_db->open()) { out.cells_error = "the project's asset database does not open"; return true; }
    out.cells_db->ensure_indexed();
    (void)vegetation::prepare_project_table(*out.cells_db, out.cells.table, out.cells_table, out.cells_error, d.levels_beside);
#endif
    return true;
}

}  // namespace jage::player
