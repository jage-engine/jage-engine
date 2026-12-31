#pragma once
#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

#include "jage/scene/origin.hpp"
#include "jage/schema/types.hpp"
#include "jage/streaming/index.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Interest management (manual 27 "Interest"): which ghosts a connection receives.
namespace jage::replication {

// A ghost as interest sees it: its slot, where it is and whether it has a place at all (a ghost without a Transform is global).
struct InterestGhost {
    std::uint32_t slot = 0;
    schema::Vec3 position{};
    bool placed = false;
    schema::Vec3d world_position{};
    bool has_world_position = false;
};

// The spatial index of interest, one concrete type: a hash grid over x and z, or the chunks of a streamed world's index in dense
// per-chunk buckets. It branches once per rebuild and once per query between the two; no virtual call.
class Interest {
public:
    enum class Kind : std::uint8_t { Grid = 0, Streaming = 1 };
    explicit Interest(float cell_size = 64) : cell_(cell_size > 0 ? cell_size : 64) {}
    void use_grid(float cell_size) noexcept;
    void use_geodetic(bool on) noexcept { geodetic_ = on; }
    // The frame the streamed world's chunks are in, once per send tick before the rebuild.
    void use_frame(const scene::GridFrame& grid) noexcept { frame_ = grid; }
    // The streamed world's chunks, graph chunks included; a query crosses at most `hops` doors (manual 27, "Interest by connectivity").
    // The index need not outlive this.
    void use_world(const streaming::WorldIndex& index, std::uint32_t hops = 1);
    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    // Called once per send tick with every placed ghost.
    void rebuild(std::span<const InterestGhost> ghosts);
    // What a query through doors marks; one per thread that queries at once.
    struct Scratch {
        std::vector<std::uint32_t> stamp, frontier, next;
        std::uint32_t generation = 0;
    };
    // Appends the slots of the ghosts within `radius` of `focus`; `radius` below 0 means everything placed.
    void query(const schema::Vec3& focus, float radius, std::vector<std::uint32_t>& out) const { query(focus, radius, out, scratch_); }
    void query(const schema::Vec3& focus, float radius, std::vector<std::uint32_t>& out, Scratch& scratch) const;
    void query_world(const schema::Vec3d& focus, double radius, std::vector<std::uint32_t>& out) const { query_world(focus, radius, out, scratch_); }
    void query_world(const schema::Vec3d& focus, double radius, std::vector<std::uint32_t>& out, Scratch& scratch) const;
    // Appends the slots within `radius` of `focus` by place alone, graph chunks by their bounds and no doors (lag compensation).
    void query_area(const schema::Vec3& focus, float radius, std::vector<std::uint32_t>& out) const;
    void query_area_world(const schema::Vec3d& focus, double radius, std::vector<std::uint32_t>& out) const;
    [[nodiscard]] std::size_t cells() const noexcept;  // populated grid cells, or chunks holding a ghost
private:
    [[nodiscard]] std::uint64_t key(std::int32_t x, std::int32_t z) const noexcept {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) | static_cast<std::uint32_t>(z);
    }
    // 21 bits per axis: cells a multiple of 2^21 apart share a key, the distance test tells them apart
    [[nodiscard]] static std::uint64_t key3(std::int32_t x, std::int32_t y, std::int32_t z) noexcept {
        const auto axis = [](std::int32_t v) { return static_cast<std::uint64_t>(static_cast<std::uint32_t>(v)) & 0x1FFFFFu; };
        return (axis(x) << 42) | (axis(y) << 21) | axis(z);
    }
    void rebuild_grid(std::span<const InterestGhost> ghosts);
    void rebuild_chunks(std::span<const InterestGhost> ghosts);
    void query_grid(const schema::Vec3& focus, float radius, std::vector<std::uint32_t>& out) const;
    void query_grid_2d(const schema::Vec3d& focus, double radius, std::vector<std::uint32_t>& out) const;
    void query_grid_3d(const schema::Vec3d& focus, double radius, std::vector<std::uint32_t>& out) const;
    void query_chunks(const schema::Vec3& focus, float radius, std::vector<std::uint32_t>& out, Scratch& s) const;
    [[nodiscard]] std::uint32_t locate(const schema::Vec3& p) const noexcept;
    [[nodiscard]] schema::Vec3 in_chunks(const schema::Vec3d& world) const noexcept;  // a world place as the chunk buckets hold it
    // the chunks through doors from the marked ones, up to the hops, their members tested
    void walk_doors(const schema::Vec3& focus, float r2, std::vector<std::uint32_t>& out, Scratch& s) const;
    Kind kind_ = Kind::Grid;
    bool geodetic_ = false;
    scene::GridFrame frame_;
    float cell_;
    std::vector<std::pair<std::uint64_t, InterestGhost>> sorted_;              // by cell key
    std::unordered_map<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>> cells_;  // cell key to a range of sorted_
    streaming::GridLookup lookup_{};
    std::vector<std::uint32_t> start_;       // per chunk the first member, chunk count + 1 entries
    std::vector<InterestGhost> in_frame_;    // of the last rebuild in a Geodetic world, their positions as in_chunks has them
    std::vector<std::uint32_t> chunk_of_;    // per ghost of the last rebuild: its chunk, kNoChunk beyond the grid
    std::vector<InterestGhost> members_;     // by chunk, in ghost order within one
    std::vector<InterestGhost> outside_;     // beyond the grid: every query walks them
    std::uint32_t populated_ = 0;
    // graph chunks: bounds, the ones over each grid cell or beyond the grid, the doors of every chunk
    std::uint32_t grid_cells_ = 0, hops_ = 1;
    std::vector<float> bounds_;              // per graph chunk min x y z, max x y z
    std::vector<std::uint32_t> overlay_start_, overlay_, beyond_;
    std::vector<std::uint32_t> door_start_, doors_;
    mutable Scratch scratch_;
};

}  // namespace jage::replication

JAGE_FP_STRICT_END
