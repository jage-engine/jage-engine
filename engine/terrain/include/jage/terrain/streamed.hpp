#pragma once
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <string>

#include "jage/renderer/renderer.hpp"
#include "jage/scene/project.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/terrain/render.hpp"

// A streamed world's terrain in a client: far tiles resident, chunk tiles built on jobs (manual 42, "Streaming").
namespace jage::terrain {

struct StreamedTerrainCounters {
    std::uint64_t wanted = 0, added = 0, removed = 0, slot_misses = 0, hurried = 0, failed = 0;
    std::uint64_t upload_bytes = 0, frame_bytes = 0, frame_bytes_peak = 0;  // the tiles' uploads: all, the last step's, the most one step took
    std::uint64_t gpu_bytes = 0, gpu_peak = 0;                              // both renderers' GPU bytes: slots, surface maps, layers, colour map, far tiles
    std::uint64_t clamped_frames = 0;                                       // frames whose far terrain drew a node coarser than the camera asks
    std::uint32_t clamped_peak = 0;                                         // the most such nodes in one frame
    std::uint32_t resident = 0, in_flight = 0, far_tiles = 0;
    std::int64_t build_ns_max = 0;                                          // the longest tile build on a job, thread CPU
};

class StreamedTerrain {
public:
    // What a start reads, bakes and encodes, made on any thread: the far tiles, the layer arrays and colour map no prebaked table holds.
    // The colour map bakes at `colour_texels` per far tile; what the device's profile does not read is dropped at `create`.
    struct Prepared;
    struct PreparedDelete { void operator()(Prepared* p) const noexcept; };
    using PreparedPtr = std::unique_ptr<Prepared, PreparedDelete>;
    [[nodiscard]] static PreparedPtr prepare(std::vector<std::uint8_t>&& far_bytes, const scene::WorldGrid& grid, TerrainMaterial material, std::uint32_t colour_texels, std::string& error);
    static void set_material_loaders(Prepared& prepared, renderer::MaterialTextureLoader load, renderer::MaterialTextureImportLoader import);  // its surface material's textures
    // The frame thread: a job makes what `create` else does itself, the arrays of `slots` tiles too (0: not those); `create` waits for it.
    static void stage(renderer::Renderer& r, Prepared& prepared, std::uint32_t slots = 0);
    [[nodiscard]] static bool staged(const Prepared& prepared) noexcept;  // no such job runs any more
    // The frame thread, once a frame until true: the job ended, and what a device with texture slots makes on this thread alone is made, a part a call.
    [[nodiscard]] static bool step(renderer::Renderer& r, Prepared& prepared);
    // The frame thread: the GPU objects over it; its far tiles follow through `add_far`.
    [[nodiscard]] static std::unique_ptr<StreamedTerrain> create(renderer::Renderer& r, PreparedPtr prepared, std::uint32_t slots, std::string& error);
    [[nodiscard]] bool add_far(std::size_t most, std::string& error);  // the next `most` far tiles, once a frame until far_pending is 0
    [[nodiscard]] std::size_t far_pending() const noexcept;
    // The three at once, for a thread that draws no frame.
    [[nodiscard]] static std::unique_ptr<StreamedTerrain> create(renderer::Renderer& r, std::vector<std::uint8_t>&& far_bytes, const scene::WorldGrid& grid, TerrainMaterial material,
                                                                 std::uint32_t slots, std::uint32_t colour_texels, std::string& error);
    ~StreamedTerrain();  // waits for its jobs
    StreamedTerrain(const StreamedTerrain&) = delete;
    StreamedTerrain& operator=(const StreamedTerrain&) = delete;

    // The frame thread: a chunk's terrain section, copied here, built into a tile on a job. A chunk released and asked for again before the
    // next upload step keeps its old tile drawn until the new one is added.
    void want(std::uint32_t chunk, std::uint32_t cx, std::uint32_t cz, const streaming::ClientTerrain& view);
    [[nodiscard]] bool ready(std::uint32_t chunk) const;  // drawn, or no slot was free (the far terrain draws it), or never asked for
    [[nodiscard]] std::vector<std::uint32_t> building() const;  // the chunks asked for whose tiles are not in yet, in request order
    void release(std::uint32_t chunk);                    // the tile leaves at the next upload step; waits for nothing
    void renew(std::uint32_t chunk);         // released to be wanted again: its tile draws until the new one is added
    void drop_renewed(std::uint32_t chunk);  // it is not wanted again after all: the tile leaves
    void finish(std::uint32_t chunk);                     // the frame thread with no frame record; waits for the tile (LatePolicy::Wait)
    [[nodiscard]] bool settle(std::uint32_t chunk);       // false while its tile is still in the making; a made one is in after it. The frame thread with no frame recording: built and added now
    void close();                                         // nothing draws any more, and no further tile is built; only `closed` and the destructor follow
    [[nodiscard]] bool closed() const;                    // no job runs: the destructor waits for nothing
    // The far tiles' samples on the global near samples (x0, z0) to (x1, z1), both included, take `code` of theirs. Between frames.
    [[nodiscard]] bool update_far(std::uint32_t x0, std::uint32_t z0, std::uint32_t x1, std::uint32_t z1, const std::function<bool(std::uint32_t, std::uint32_t, std::uint16_t&)>& code, std::string& error);
    // The render thread after its frame: the released tiles out, the built ones in, request order, until `until_ns` (platform::monotonic_ns), one at least.
    void upload(std::int64_t until_ns = std::numeric_limits<std::int64_t>::max());
    [[nodiscard]] StreamedTerrainCounters counters() const;
    [[nodiscard]] TerrainRenderer& near_terrain() noexcept;
    [[nodiscard]] TerrainRenderer* far_terrain() noexcept;  // null for tiles under 129 samples

    struct Impl;

private:
    explicit StreamedTerrain(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace jage::terrain
