#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "jage/vegetation/vegetation.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The CPU stage (manual 48, "Grow and cull"): the GPU stage's two steps in integers, its oracle and the path of a device without
// compute buffers. vegetation_core.slang mirrors the integer decisions bit for bit.
namespace jage::vegetation {

// A 32-bit multiply-xorshift mix; hash(x, z, place, salt) of the global quad, the place and a salt.
[[nodiscard]] constexpr std::uint32_t mix32(std::uint32_t v) noexcept {
    v ^= v >> 16;
    v *= 0x7FEB352Du;
    v ^= v >> 15;
    v *= 0x846CA68Bu;
    v ^= v >> 16;
    return v;
}
[[nodiscard]] constexpr std::uint32_t hash(std::int32_t x, std::int32_t z, std::uint32_t place, std::uint32_t salt) noexcept {
    return mix32(mix32(mix32(static_cast<std::uint32_t>(x) ^ salt * 0x9E3779B1u) + static_cast<std::uint32_t>(z)) + place);
}
inline constexpr std::uint32_t kSaltLive = 0x2C1B3C6Du, kSaltPose = 0x297A2D39u, kSaltSize = 0x1D8E4E27u;

// The 16-byte candidate and instance: x and z in the chunk at 1/128 quad; height at 1/256 code and yaw; plant row, chunk slot,
// rank, size and still; the cell's growth, the two slope bytes and the quad's terrain layer. A place that holds no plant is all zero.
struct Record { std::uint32_t w[4]{}; [[nodiscard]] bool operator==(const Record&) const = default; };
static_assert(sizeof(Record) == 16);
[[nodiscard]] constexpr bool record_lives(const Record& r) noexcept { return (r.w[3] & 0xFFu) != 0; }
[[nodiscard]] constexpr std::uint32_t record_x(const Record& r) noexcept { return r.w[0] & 0xFFFFu; }
[[nodiscard]] constexpr std::uint32_t record_z(const Record& r) noexcept { return r.w[0] >> 16; }
[[nodiscard]] constexpr std::uint32_t record_height(const Record& r) noexcept { return r.w[1] & 0xFFFFFFu; }
[[nodiscard]] constexpr std::uint32_t record_yaw(const Record& r) noexcept { return r.w[1] >> 24; }
[[nodiscard]] constexpr std::uint32_t record_plant(const Record& r) noexcept { return r.w[2] & 0x3FFu; }
[[nodiscard]] constexpr std::uint32_t record_slot(const Record& r) noexcept { return (r.w[2] >> 10) & 0xFu; }
[[nodiscard]] constexpr std::uint32_t record_rank(const Record& r) noexcept { return (r.w[2] >> 14) & 0xFFu; }
[[nodiscard]] constexpr std::uint32_t record_size(const Record& r) noexcept { return (r.w[2] >> 22) & 0xFFu; }
[[nodiscard]] constexpr bool record_still(const Record& r) noexcept { return ((r.w[2] >> 30) & 1u) != 0; }
[[nodiscard]] constexpr std::uint32_t record_growth(const Record& r) noexcept { return r.w[3] & 0xFFu; }
[[nodiscard]] constexpr std::uint32_t record_layer(const Record& r) noexcept { return r.w[3] >> 24; }

// The ground a block grows on: sample (x, z) at (z + apron) * side + x + apron, quad (x, z) at (z + 1) * quad_side + x + 1, both
// with their apron, as client package section 6 and the terrain's slot arrays hold them; `remap` maps a world layer to the record's.
struct Ground {
    std::span<const std::uint16_t> codes;
    std::uint32_t side = 0, apron = 0;
    std::span<const std::uint8_t> quads;
    std::uint32_t quad_side = 0;
    std::span<const std::uint8_t> remap;  // 256 entries, empty: none
    [[nodiscard]] std::uint32_t code(std::int32_t x, std::int32_t z) const noexcept;
    [[nodiscard]] std::uint32_t quad(std::int32_t x, std::int32_t z) const noexcept;
};
// The arithmetic shift that keeps twice a 63 degree slope's code difference a quad in a signed byte.
[[nodiscard]] std::uint32_t slope_shift(double quantum, double spacing) noexcept;

// The type table as the stages read it, one buffer: head, cover rows (64 bytes), plant rows (64 bytes); words in that order.
// A cover row: places and count, 7 plant and share words, then its layer mask over the array layers the stages read.
inline constexpr std::uint32_t kTableHeadWords = 8, kCoverWords = 16, kCoverMaskAt = 8, kPlantWords = 16;
struct TableBuffer {
    std::vector<std::uint32_t> words;
    std::uint32_t covers_at = 0, plants_at = 0;
};
// `remap` (256 entries, empty: none) turns each cover's world layers into the array layers Ground::quad and the GPU stage read.
[[nodiscard]] TableBuffer table_buffer(const Table& table, std::uint32_t quads, std::uint32_t slope_shift, std::span<const std::uint8_t> remap = {});

struct GrowBlock { std::int32_t chunk_x = 0, chunk_z = 0; std::uint32_t slot = 0, block = 0; };
// One block of 256 cells (a page) into its 256 * max_places candidates at cell * max_places + place.
void grow_block(const TableBuffer& table, const Ground& ground, std::span<const std::uint32_t> page, std::uint32_t quads, GrowBlock at, std::span<Record> out) noexcept;
// The block's living places of the plants `plant_casts` marks, as grow_block makes them, in cell and place order; `cover_casts` marks the covers that hold one.
void grow_casters(const TableBuffer& table, const Ground& ground, std::span<const std::uint32_t> page, std::uint32_t quads, GrowBlock at, std::span<const std::uint8_t> cover_casts,
                  std::span<const std::uint8_t> plant_casts, std::vector<Record>& out);

// What a frame culls with: the eye at 1/32768 of a chunk's side, each slot's chunk, per plant its squared reach, keep table and
// switches in the same units; made on the CPU in strict code so both stages read the same integers.
inline constexpr float kLevelFadeFraction = 1.0f / 6.0f;  // the part of a switch's band over which a place shrinks before its own and grows after it
inline constexpr std::uint32_t kEyeUnits = 32768, kKeepSteps = 64, kReachLimit = 30720, kWholeHeight = 65536;
struct PlantFrame {
    std::uint32_t reach2 = 0, caster2 = 0, step2 = 1;
    std::uint32_t level_d2[kMaxLevels - 1]{};      // the squared distance past which every place is past the switch
    std::uint32_t band_d2[kMaxLevels - 1]{};       // and up to which none is; the same without levels of its own
    bool own = false;                              // the levels have meshes of their own
    std::uint32_t ranks[kMaxLevels - 1]{255, 255, 255};  // the greatest rank that draws the level after the switch
    std::uint8_t keep[kKeepSteps]{};
    std::uint32_t first_key = 0, levels = 1;
    // a switch and the pixel reach by height hold for the row's greatest height, for a place at its own share of it
    std::uint32_t least = kWholeHeight;            // the least height over the greatest
    bool by_height[kMaxLevels - 1]{};
    std::uint32_t pixel_d2 = 0xFFFFFFFFu;          // the squared distance past which the plant is lower than two pixels
    std::uint8_t shift[kMaxLevels]{};              // the powers of two level_d2 and band_d2 of each switch and, last, pixel_d2 are to be taken by
};
struct CullFrame {
    std::int32_t eye_chunk_x = 0, eye_chunk_z = 0;
    std::uint32_t eye_x = 0, eye_z = 0;
    std::uint32_t reach_q = 0, quads = 0, keys = 0, max_places = 0;
    std::int32_t slot_dx[kSlots]{}, slot_dz[kSlots]{};
    std::vector<PlantFrame> plants;
    std::int32_t level_dx = 0, level_dz = 0;  // from the held eye to the live eye, in grid units
};
struct FrameInputs {
    double eye_x = 0, eye_z = 0;          // world metres
    double origin_x = 0, origin_z = 0;    // the grid's origin
    double chunk_side = 0;                // the grid's cell
    float reach_scale = 1;                // vegetation.reach
    float density = 1;                    // vegetation.density
    std::span<const std::array<float, kMaxLevels - 1>> switches;  // per plant, metres for its greatest height; empty: every level's switch at the reach
    std::span<const std::array<bool, kMaxLevels - 1>> settled;    // per plant the switches that hold for every height; empty: none
    std::span<const float> limits;        // per plant, metres its greatest height is not drawn past, its thinning unchanged; empty: its reach
};
// The thinning lever (manual 15): 1 within 12 m, `density` past 24 m, a smoothstep between.
[[nodiscard]] float density_at(float density, float distance) noexcept;
// An eye on the grid: its chunk and its place in it at 1/32768 of the side.
struct GridEye {
    std::int32_t chunk_x = 0, chunk_z = 0;
    std::uint32_t x = 0, z = 0;
    [[nodiscard]] bool operator==(const GridEye&) const = default;
};
[[nodiscard]] GridEye grid_eye(double eye_x, double eye_z, double origin_x, double origin_z, double chunk_side) noexcept;
[[nodiscard]] CullFrame cull_frame(const Table& table, const Resident& resident, const FrameInputs& in);
// The frame as the GPU stage reads it (vegetation_core.slang, IVegFrame): a head of 28 words, then 31 words a plant.
inline constexpr std::uint32_t kFrameHeadWords = 28, kFrameReliefWord = 24, kPlantFrameWords = 31;
[[nodiscard]] std::vector<std::uint32_t> frame_words(const CullFrame& frame);

struct BlockRef { std::uint32_t slot = 0, block = 0; std::span<const Record> candidates; };
// Per key a count and the prefix; instances in the order key, block, cell, place.
struct Lists {
    std::vector<std::uint32_t> counts, offsets;
    std::vector<Record> instances;
};
// The camera's list; the blocks in ascending global order; split over jobs when the pool runs.
void cull(const CullFrame& frame, std::span<const BlockRef> blocks, Lists& out);
// The place's key or kNoKey; the one decision both stages make.
inline constexpr std::uint32_t kNoKey = 0xFFFFFFFFu;
[[nodiscard]] std::uint32_t place_key(const CullFrame& frame, const Record& r) noexcept;

// The casters' distances (manual 48, "Sun shadows"), listed on the CPU for both stages: a place's squared distance from an eye and the least
// and greatest of a block's places, in the units of PlantFrame's.
struct SquaredSpan { std::uint64_t least = 0, greatest = 0; };
[[nodiscard]] std::uint64_t place_distance2(const GridEye& eye, std::int32_t chunk_x, std::int32_t chunk_z, std::uint32_t quads, const Record& r) noexcept;
[[nodiscard]] SquaredSpan block_distance2(const GridEye& eye, std::int32_t chunk_x, std::int32_t chunk_z, std::uint32_t quads, std::uint32_t block) noexcept;
// The plant's keep byte at a squared distance, kNoKeep past its caster reach: a place whose rank is at most it casts.
inline constexpr std::uint32_t kNoKeep = 0xFFFFFFFFu;
[[nodiscard]] std::uint32_t caster_keep(const PlantFrame& plant, std::uint64_t distance2) noexcept;
// The height a place stands at over its row's greatest, in 1/65536, as the vertex stage draws it; `least`: PlantFrame's.
[[nodiscard]] std::uint32_t least_height(const VegetationPlant& plant) noexcept;
[[nodiscard]] std::uint32_t height_share(std::uint32_t least, const Record& r) noexcept;
// The mesh level the camera's list draws a place at, and its rank among those that draw it, on 0 to 255; kNoLevel for a place that ended at a
// switch. A place takes a switch of its own in the switch's band, by its size byte.
inline constexpr std::uint32_t kNoLevel = 0xFFFFFFFFu;
struct PlaceLevel { std::uint32_t level = 0, rank = 0; [[nodiscard]] bool operator==(const PlaceLevel&) const = default; };
[[nodiscard]] PlaceLevel place_level(const PlantFrame& plant, const Record& r, std::uint64_t distance2) noexcept;
inline constexpr float kRankBand = 25.6f;
// The height left by thinning at the live eye, with the rank relative to the selected level.
[[nodiscard]] float rank_fade(const PlantFrame& plant, std::uint32_t rank, std::uint32_t distance2) noexcept;
// Change both ends together. An unused switch stays out of reach.
[[nodiscard]] PlantFrame scaled_switches(PlantFrame plant, double error) noexcept;
// The selected level after thinning, or kNoLevel. The eye for the mesh can differ from the eye for the range.
[[nodiscard]] std::uint32_t kept_level(const PlantFrame& plant, const Record& r, std::uint32_t distance2, std::uint64_t level_distance2) noexcept;
// The share of its size a place has at a squared distance: 1, less beside its own switch, where one mesh ends and the next begins.
[[nodiscard]] float level_growth(const PlantFrame& plant, const Record& r, std::uint64_t distance2) noexcept;
// The level of a plant whose levels are its mesh's own chain, at a height share.
[[nodiscard]] std::uint32_t camera_level(const PlantFrame& plant, std::uint32_t height, std::uint64_t distance2) noexcept;
// Whether a place at that height share is lower than two pixels of a view that ends its plants there.
[[nodiscard]] bool past_pixels(const PlantFrame& plant, std::uint32_t height, std::uint64_t distance2) noexcept;

// The CPU stage's candidates kept per slot and block, grown again when a page changes or the slot takes another chunk.
class CpuStage {
public:
    void reset(const Table& table, std::uint32_t quads, std::uint32_t slope_shift, std::span<const std::uint8_t> remap = {});
    // Grows the blocks of slot i whose pages are listed (all when the slot's chunk changed), on jobs when the pool runs.
    void grow(const Resident& resident, std::uint32_t slot, std::span<const std::uint32_t> pages, const Ground& ground);
    [[nodiscard]] std::span<const Record> block(std::uint32_t slot, std::uint32_t block) const noexcept;
    [[nodiscard]] std::uint32_t max_places() const noexcept { return max_places_; }
    [[nodiscard]] std::uint64_t grown_blocks() const noexcept { return grown_; }
private:
    TableBuffer table_;
    std::uint32_t quads_ = 0, max_places_ = 0;
    std::array<std::vector<Record>, kSlots> slots_{};
    std::array<std::uint64_t, kSlots> generation_{};
    std::uint64_t grown_ = 0;
};

}  // namespace jage::vegetation

JAGE_FP_STRICT_END
