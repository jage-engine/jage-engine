#pragma once
#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include "jage/core/work.hpp"
#include "jage/assets/assets.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/scene/project.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/pack.hpp"
#if JAGE_PLAYER_TERRAIN
#include "jage/player/world_terrain.hpp"
#include "jage/vegetation/render.hpp"
#endif

// What a streamed world's start reads, packs, derives and encodes, before its first chunk streams (manual 41, "Starting a world"): one
// call on any thread, so a thread that draws frames only makes the GPU objects over it.
namespace jage::player {

struct WorldStartDesc {
    const scene::Project* project = nullptr;  // the caller's own instance on another thread
    std::string world = {}, profile = {};     // profile: whose streaming.client and renderer settings win; empty: the project's
    bool pack = true;                         // false: a built game's index, at `index_path`
    std::string index_path = {};
    double pack_wait_seconds = 600;           // for another process's pack of the world
    const std::atomic<bool>* stop = nullptr;  // once true: false with "stopped" at the next step
    core::Work* work = nullptr;               // told each step
    bool levels_beside = false;               // Renderer::levels_beside: the plants' levels the cache lacks are not derived here
    bool bake_beside = false;                 // the chunks to bake are left to PreparedWorld::pack.pending, which the caller starts
    bool leave_out_newer = false;             // the editor: chunks a newer engine wrote are left out and named in pack.newer, not refused
};

struct PreparedWorld {
    std::string world;
    streaming::PackResult pack;
    std::unique_ptr<streaming::WorldIndex> index;
    std::vector<std::string> paths, proxy_paths;  // each unit's packages in the project's cache, empty where the index names none; none for a built game
    renderer::StreamedAssets::Databases databases;
    // the caller's marks of what the disk held before the first file was read: the asset index, the prefabs, its open documents
    std::uint64_t index_mark = 0, prefab_mark = 0;
    std::map<std::string, std::uint64_t> document_marks;
#if JAGE_PLAYER_TERRAIN  // a profile that draws terrain
    PreparedWorldTerrain terrain;
    vegetation::WorldCells cells;                 // table_present false: the world grows none
    std::unique_ptr<assets::Database> cells_db;
    vegetation::PreparedTable cells_table;
    std::string cells_error;                      // why the cells did not prepare; the world starts without them in an editor
#endif
};
[[nodiscard]] bool prepare_world(const WorldStartDesc& desc, PreparedWorld& out, std::string& error);

}  // namespace jage::player
