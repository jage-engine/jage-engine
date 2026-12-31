#pragma once
// The terrain's relief near the camera (manual 42, "Relief"): the field of its heights in rings around a camera, the nodes that draw it.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/renderer/ground_patch.hpp"
#include "jage/terrain/render.hpp"

namespace jage::terrain::detail {

// terrain_relief.slang and terrain_relief_compose.slang read these layouts
inline constexpr std::uint32_t kReliefRings = 7, kReliefSide = 512, kReliefTile = 8, kReliefTiles = kReliefSide / kReliefTile, kReliefQuads = 16;
inline constexpr std::uint32_t kReliefWords = 24, kDetailWords = 12, kReliefHead = kHeaderWords + kReliefWords + kDetailWords, kComposeWords = 20;
inline constexpr std::uint32_t kDetailLevels = 4, kDetailSide = 1024, kDetailTiles = kDetailSide / kReliefTile;
inline constexpr std::uint32_t kDetailBudget = 6144;  // tiles of the fine field made in a frame at most
inline constexpr float kDepthBlend = 0.15f;  // the height blend of a table with a depth that names none
inline constexpr std::uint32_t kPatchHead = 8, kPieceWords = 12, kPatchWords = 24;
inline constexpr float kReliefBasinDepth = 0.35f, kReliefBasinFloor = 0.012f;  // metres: a deeper hollow drains, a shallower one holds no puddle

// The rings of a terrain: each doubles the step of the one before, the last still finer than the terrain's own quads.
struct ReliefPlan {
    std::uint32_t rings = 0;                // 0: no relief
    std::uint32_t water_ring = 0, near_ring = 0;
    float fine = 0;                         // metres between the points of the first ring
    float distance = 0, fade_start = 0, fade_inverse = 0;
    std::array<float, kReliefRings> range{}, morph_start{}, morph_inverse{};
    bool operator==(const ReliefPlan&) const = default;
    [[nodiscard]] float step(std::uint32_t ring) const noexcept { return fine * static_cast<float>(1u << ring); }
};
// The fine field a pixel steps through: its levels double the step from one to the next.
struct DetailPlan {
    std::uint32_t levels = 0, below = 0, steps = 0;  // `below`: how often the terrain's quads are halved for the first level
    float fine = 0, fade_start = 0, fade_inverse = 0;
    bool operator==(const DetailPlan&) const = default;
};
[[nodiscard]] DetailPlan detail_plan(double spacing, std::uint32_t steps, float distance) noexcept;
[[nodiscard]] ReliefPlan relief_plan(double spacing, float finest, float distance, float lod_distance) noexcept;
void relief_words(const ReliefPlan& p, std::span<std::uint32_t> out) noexcept;  // the plan's part of the kReliefWords words

// The camera's terrain nodes parted: what the plain draw keeps, the rings' nodes, and the terrain's own that hold a patch.
struct ReliefNodes {
    std::vector<TerrainNode> plain, rings, flat;
    void clear() noexcept { plain.clear(); rings.clear(); flat.clear(); }
};
class ReliefPatches;
// `first`: the finest ring drawn; `steps_to`: metres within which the terrain's own nodes take the relief's form for a pixel's steps; `reach`: metres the relief moves the ground by at most, for the nodes' boxes.
void relief_nodes(std::span<const TerrainNode> from, const ReliefPlan& p, std::uint32_t first, float steps_to, float reach, const schema::Vec3& eye, const ReliefPatches* patches, bool field, ReliefNodes& out);

// The levels the hollows of a grid of heights run over at and each hollow's depth; one deeper than kReliefBasinDepth drains at its floor.
// `water`: how full each point's own water stands, of which a hollow takes its floor's, the shallow ones less; `share` is that by hollow.
void relief_flood(std::span<const float> heights, std::span<const float> water, std::uint32_t side, std::vector<float>& level, std::vector<float>& depth, std::vector<float>& share);

// What of a patch the ground's heights are made of, hashed, and its pieces among the rects.
struct PatchPieces { std::uint64_t key = 0; std::uint32_t first = 0, count = 0; };
// The rects of the patches that came, went, changed or changed places with another, of the set before and of the one now.
void relief_changed(std::span<const PatchPieces> before, std::span<const TileRect> rects_before, std::span<const PatchPieces> now, std::span<const TileRect> rects, std::vector<TileRect>& out);

// The ground patches as the shaders read them, with the terrain nodes that hold one.
class ReliefPatches {
public:
    [[nodiscard]] bool build(renderer::Renderer& rnd, const scene::WorldTerrain& t, const scene::WorldGrid& g, std::span<const renderer::GroundPatchDraw> patches);
    void release(rhi::Device& dev);
    [[nodiscard]] bool any() const noexcept { return buffer.valid(); }
    [[nodiscard]] bool holds(std::uint32_t level, std::int32_t x, std::int32_t z) const noexcept;  // a node by its corner in its level's own steps of a patch
    rhi::BufferHandle buffer;
    std::uint32_t index = 0;        // the table index plus one
    float reach = 0, water = 0;     // the largest depth and the largest water of its own
    std::vector<TileRect> rects;    // the pieces' places in the world's samples
    std::vector<PatchPieces> laid;  // the patches in their order
    std::uint64_t bytes = 0;
private:
    std::array<std::vector<std::uint64_t>, kMaxLevels> nodes_;  // sorted keys
};

[[nodiscard]] shaders::CompileRequest relief_request(const rhi::Device& dev, const char* entry, bool cells);
// Neighbouring pixels read the maps of different patches, so the tables are read at an index that differs within a draw
[[nodiscard]] inline bool relief_capable(const rhi::Capabilities& c) noexcept { return c.binding != rhi::BindingModel::TextureSlots && c.non_uniform_textures; }
struct ReliefKernel {
    shaders::CompileResult result;
    std::vector<rhi::ShaderBinding> bindings;
    std::unique_ptr<rhi::ShaderObject> object;
    rhi::PipelineHandle pipeline;
    [[nodiscard]] bool build(rhi::Device& dev, const char* entry, bool cells, std::string& error);
};

// A ring's ground read back from the GPU: heights over the terrain's surface and the patches' water, toroidal as the texture.
struct ReliefMirror {
    std::uint32_t ring = 0;
    rhi::BufferHandle buffer;
    rhi::LateReadback read;
    std::uint64_t frame = 0;
    bool pending = false, dirty = true, stale = false;  // stale: the copy on its way is not wanted any more
    std::array<std::int32_t, 2> at{}, asked{};        // the window's first point: of `data`, of the copy on its way
    std::shared_ptr<const std::vector<std::uint16_t>> data;  // null before the first
};

// The field around one camera.
struct ReliefField {
    std::uint64_t camera = 0;
    std::uint32_t used = 0;
    ReliefPlan plan;
    rhi::TextureHandle ground, height, surface, water;
    std::uint32_t ground_index = 0, height_index = 0, surface_index = 0, water_index = 0;
    rhi::ResourceState state = rhi::ResourceState::Undefined, water_state = rhi::ResourceState::Undefined;
    std::array<std::array<std::int32_t, 2>, kReliefRings> at{};            // the window's first tile
    std::array<std::vector<std::array<std::int32_t, 2>>, kReliefRings> held;  // per place in the texture the tile it holds
    std::array<bool, kReliefRings> stale{};
    std::vector<std::uint32_t> compose, finish;  // this frame's tiles, four words each
    bool refinish = false;
    float share = 0;                             // the rain's share the drawn water stands for
    // the water: found on a job from a mirror, uploaded with the next frame
    ReliefMirror far_mirror, near_mirror;
    struct Flood {
        std::shared_ptr<const std::vector<std::uint16_t>> ground;
        std::array<std::int32_t, 2> at{};
        std::vector<std::shared_ptr<RenderTile>> tiles;  // the resident tiles under the window
        std::vector<float> texels;
        jobs::Counter done;
    };
    std::shared_ptr<Flood> flood;
    std::vector<float> upload;                   // the found levels, on their way to the texture
    std::array<std::int32_t, 2> water_at{};      // the window they were found in, first point
    bool water_ready = false, water_wanted = false;
    float water_weight = 0;
    std::uint64_t version = 0;                   // the relief's when its water was last asked for
    // the fine field: each level's window, the tile every place holds and whether its heights are the ground's of now
    DetailPlan fine;
    rhi::TextureHandle detail;
    std::uint32_t detail_index = 0, detail_first = kDetailLevels;  // the first level whose window is whole
    rhi::ResourceState detail_state = rhi::ResourceState::Undefined;
    std::array<std::array<std::int32_t, 2>, kDetailLevels> detail_at{};
    std::array<std::vector<std::array<std::int32_t, 2>>, kDetailLevels> detail_held;
    std::array<std::vector<std::uint8_t>, kDetailLevels> detail_old;
    std::array<bool, kDetailLevels> detail_open{};  // a place of it waits for its tile
    std::vector<std::uint32_t> detail_tiles;     // this frame's, four words each
    float detail_weight = 0;
    [[nodiscard]] bool raised() const noexcept { return plan.rings != 0 || fine.levels != 0; }  // it holds textures
};
// The tiles of the field's windows over these samples are to be composed anew; false: no window holds one of them.
bool relief_mark(ReliefField& f, const TileRect& samples);
// Which field a camera without one takes the place of: kReliefFree none, kReliefFull no place, so its ground lies flat. The frame's own camera always finds one.
inline constexpr std::size_t kReliefCameras = 2, kReliefFree = ~std::size_t{0}, kReliefFull = kReliefFree - 1;
[[nodiscard]] std::size_t relief_place(std::span<const std::unique_ptr<ReliefField>> fields, std::uint64_t camera, bool primary, std::uint32_t now) noexcept;

// What a terrain draws its relief with: the kernels, the fields of its cameras, the patches and the materials of the relief's form.
struct ReliefState {
    [[nodiscard]] float reach() const noexcept { return std::max(depth, patches.reach); }
    rhi::OffFrameBuild building;
    ReliefKernel compose, finish, detail;
    std::atomic<bool> failed{false};
    std::string error;                           // the build's, read once it is done
    bool reported = false;
    float depth = 0;                             // the layers' largest depth, metres
    float rise = 0, sink = 0;                    // how far they stand over and lie under the terrain's own surface at most
    ReliefPatches patches;
    std::uint64_t patch_state = 0;               // the patches' version and their materials' maps the buffer holds
    std::uint32_t mesh = 0;                      // kReliefQuads to a side
    struct Form { std::uint32_t solid = 0, holes = 0, plain_solid = 0, plain_holes = 0; bool made = false; } forms[2];  // materials: the field's form, the flat one
    std::vector<std::uint32_t> shown;            // of them, whose programs are made
    std::uint32_t albedo = 0, mask = 0;          // the layer arrays' global table entries
    bool aliases = false;
    std::vector<std::unique_ptr<ReliefField>> fields;
    std::vector<std::unique_ptr<ReliefField>> retired;  // of another plan: they go once no frame reads them
    ReliefField* current = nullptr;              // of the camera the last collect drew for
    ReliefNodes nodes;
    std::uint64_t version = 0;                   // the field's content beside the camera's place: part of what a shadow cache compares
    std::atomic<std::uint32_t> asked{0};         // the frame a height was last asked for on the CPU
    struct { std::shared_ptr<const std::vector<std::uint16_t>> near, far; std::array<std::int32_t, 2> near_at{}, far_at{}; ReliefPlan plan; float height = 0; double x = 0, z = 0; } cpu;  // under contact_mutex: the copies, the camera and its place in samples
    std::uint64_t bytes = 0, mesh_bytes = 0;
};

}  // namespace jage::terrain::detail
