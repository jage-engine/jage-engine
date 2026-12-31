#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/texture.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/scene/project.hpp"
#include "jage/streaming/cloud_ground.hpp"
#include "jage/streaming/index.hpp"
#include "jage/terrain/streamed.hpp"

// A streamed world's terrain in a client, set up alike for the player and the editor's scene view (manual 42, "Streaming").
namespace jage::player {

struct WorldTerrainDesc {
    const scene::Project* project = nullptr;
    std::string_view profile;                    // whose streaming.client and renderer settings win; empty: the project's
    std::string_view index_path;                 // the client index; terrain.jagefar lies beside it
    const streaming::WorldIndex* index = nullptr;
    assets::DerivationCache* derivations = nullptr;  // holds the layer arrays
    const std::atomic<bool>* stop = nullptr;     // once true: the preparation ends with "stopped" before its next part or file
};

// What the terrain's start reads and derives, made on any thread.
struct PreparedWorldTerrain {
    bool present = false;  // false: the world has none
    std::string path;
    terrain::StreamedTerrain::PreparedPtr stream;
    std::unique_ptr<assets::Database> surface;  // null without a surface material: its textures are derived and bind through this database
    struct SurfaceTexture { std::string reference; assets::TextureBlob blob; };
    streaming::LandHeights land;  // its ground, for an editor whose terrain changes
    std::shared_ptr<const weather::CloudGround> clouds_land;  // what the weather's clouds read of it, for the world's start
    std::vector<SurfaceTexture> surface_textures;  // read here, so the frames that bind them read none; step_world_terrain takes them
};

struct WorldTerrain {
    std::unique_ptr<terrain::StreamedTerrain> terrain;  // null: the world has none
    std::uint32_t slots = 0;
};

// The far terrain, and the material of streaming.client.terrain_layers and terrain_surface_material or of generated layers.
[[nodiscard]] bool prepare_world_terrain(const WorldTerrainDesc& desc, PreparedWorldTerrain& out, std::string& error);
// The frame thread: a job makes what the start needs of the device and the material (StreamedTerrain::stage), for the slots of that ring and margin.
void stage_world_terrain(renderer::Renderer& renderer, const scene::Project& project, std::string_view profile, PreparedWorldTerrain& prepared, std::int32_t load_radius, std::int32_t margin);
// The frame thread, once a frame until true: one texture of the surface material a call, then StreamedTerrain::step.
[[nodiscard]] bool step_world_terrain(renderer::Renderer& renderer, PreparedWorldTerrain& prepared);
// The frame thread: the GPU objects; the far tiles follow through StreamedTerrain::add_far. The near slots take the sources' widest
// load ring and the residency's margin. What stage_world_terrain and step_world_terrain were not asked for happens here.
[[nodiscard]] bool start_world_terrain(renderer::Renderer& renderer, const scene::Project& project, std::string_view profile, PreparedWorldTerrain&& prepared, std::int32_t load_radius, std::int32_t margin,
                                       WorldTerrain& out, std::string& error);

}  // namespace jage::player
