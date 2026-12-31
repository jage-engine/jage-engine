#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <span>
#include <vector>

#include "jage/renderer/components.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/math.hpp"

// Reflection probes on the CPU: the atlas, culling, records and the shading reference (manual 15, "Reflection probes").
namespace jage::renderer {

// Quadtree buddy allocator with one free bit per square.
struct BuddyAllocation { int level = 0; int index = 0; };
class BuddyAllocator {
public:
    BuddyAllocator(int level_count, int branching_order);
    [[nodiscard]] bool try_allocate(int requested_level, BuddyAllocation& out);
    [[nodiscard]] bool try_reserve(BuddyAllocation allocation);
    void free(BuddyAllocation allocation);
    [[nodiscard]] int level_count() const noexcept { return static_cast<int>(tiers_.size()); }
private:
    struct Tier {
        std::vector<std::uint64_t> words;    // bit i: block i of this tier is free
        std::vector<std::int32_t> stocked;   // words holding a free bit, the newest last
        std::vector<std::int32_t> place;     // each word's position in `stocked`, -1 when absent
    };
    static void mark_free(Tier& tier, std::uint32_t first, std::uint32_t count);
    static void mark_used(Tier& tier, std::uint32_t first, std::uint32_t count);
    std::vector<Tier> tiers_;
    std::uint32_t shift_ = 2;
};

// 2D Morton order by bit interleaving (Giesen 2009): x in the even bits, y in the odd.
[[nodiscard]] std::array<std::uint32_t, 2> decode_morton2d(std::uint32_t code) noexcept;
[[nodiscard]] std::uint32_t encode_morton2d(std::uint32_t x, std::uint32_t y) noexcept;

constexpr std::uint32_t kMaxVisibleReflectionProbes = 64;  // common.slang kMaxProbesPerCluster
constexpr std::uint32_t kReflectionProbeMips = 7;  // the environment bake's levels 0 through 6
constexpr float kProbeCovered = 255.0f / 256.0f;

// Padded octahedral squares in one row.
struct ProbeChainLayout {
    std::uint32_t face_size = 0, mips = 0, width = 0, height = 0;
    std::uint32_t size[kReflectionProbeMips] = {};   // padded square per mip
    std::uint32_t offset[kReflectionProbeMips] = {}; // x of each square
};
[[nodiscard]] ProbeChainLayout probe_chain_layout(std::uint32_t face_size) noexcept;
[[nodiscard]] std::uint32_t ceil_log2(std::uint32_t v) noexcept;
// Box-filters a baked probe's 6 x 1 strip of `source_face` squares to `face` per face; returns row-major RGBA floats.
[[nodiscard]] std::vector<float> downsample_probe_strip(std::uint32_t source_face, std::uint32_t face, const std::function<float(std::uint32_t x, std::uint32_t y, int channel)>& texel);

// A texture and its revision identify one complete capture, even for sliced updates.
struct ProbeAtlasInput {
    std::uint64_t id = 0;
    bool has_texture = false;
    std::uint64_t texture = 0;
    std::uint32_t size = 0;          // cube face side
    std::uint32_t update_count = 0;
    float intensity = 1;             // multiplied into the texels
    bool every_frame = false;        // capture cadence only, independent of atlas placement
};
struct ProbeAtlasBlit {
    std::uint64_t id = 0;
    std::uint32_t mip = 0;
    std::uint32_t x = 0, y = 0, size = 0;  // the padded square in atlas texels
    float intensity = 1;
};
struct ProbeAtlasRecord {
    std::uint64_t id = 0;
    std::uint32_t input = 0;      // index into the visible list
    std::uint32_t mip_count = 0;
    float mip_scale_offset[kReflectionProbeMips][4] = {};  // uv scale xy and offset zw inside the border
};
struct ProbeAtlasFrame {
    std::vector<ProbeAtlasRecord> records;  // the shader's probe array, in visible order
    std::vector<ProbeAtlasBlit> blits;      // squares to fill from the probes' chains, per probe mip 0 first
    bool grew = false;
    std::uint32_t old_width = 1, old_height = 1, width = 1, height = 1;
    bool full_warning = false;              // a probe did not fit this frame
    std::vector<std::uint64_t> evicted;     // probes evicted this frame
};

// The atlas keeps squares for probes in `current` until a visible chain needs the space.
class ProbeAtlas {
public:
    explicit ProbeAtlas(std::uint32_t max_texture_size);  // floor(log2(max)) - 2 quadtree levels, a 1 x 1 atlas
    [[nodiscard]] ProbeAtlasFrame update(std::span<const ProbeAtlasInput> visible, std::uint32_t max_probes, const std::map<std::uint64_t, ProbeAtlasInput>& current, std::int64_t frame_index);
    void retry_blits(std::span<const ProbeAtlasBlit> missed);
    // A block's uv rectangle: scale xy, offset zw; without padding the one-texel border is left out
    [[nodiscard]] std::array<float, 4> scale_offset(int level, int index, bool include_padding, bool yflip) const noexcept;
    [[nodiscard]] std::uint32_t width() const noexcept { return width_; }
    [[nodiscard]] std::uint32_t height() const noexcept { return height_; }
    [[nodiscard]] int level_count() const noexcept { return allocator_.level_count(); }
    [[nodiscard]] std::size_t cached() const noexcept { return cache_.size(); }
private:
    struct Resident {
        std::uint64_t texture = 0;
        std::uint32_t face = 0, revision = 0, mips = 0;
        float intensity = 1;
        std::int64_t seen = 0;
        bool dirty = false;
        BuddyAllocation block[kReflectionProbeMips] = {};
    };
    [[nodiscard]] bool place(const ProbeAtlasInput& in, Resident& out, std::int64_t frame_index, ProbeAtlasFrame& frame);
    void release(const Resident& r);
    [[nodiscard]] std::uint32_t block_side(int level) const noexcept;
    BuddyAllocator allocator_;
    std::map<std::uint64_t, Resident> cache_;
    std::set<std::uint64_t> warned_;
    std::uint32_t width_ = 1, height_ = 1;
};

// Probes whose box intersects the frustum: importance (high first), box volume (small first), entity id; up to `max`.
[[nodiscard]] std::vector<std::uint32_t> visible_reflection_probes(std::span<const ExtractedReflectionProbe> probes, const Frustum& frustum, bool rotation, std::uint32_t max);
// The world-space axis-aligned bounds of a probe's (turned) box
void probe_world_bounds(const ExtractedReflectionProbe& p, bool rotation, schema::Vec3& lo, schema::Vec3& hi) noexcept;

// CPU side of ProbeData in common.slang.
struct GpuReflectionProbe {
    float box_max[4];        // xyz, w blend distance
    float box_min[4];        // xyz, w importance
    float position[4];       // xyz probe position, w (box projection ? 1 : -1) * mip count, plus half the sky's share while it takes over from the sky
    float rotation[4];       // the inverse of the probe's rotation (x, y, z, w)
    float mip_scale_offset[kReflectionProbeMips][4];
};
static_assert(sizeof(GpuReflectionProbe) == 176, "GpuReflectionProbe mirrors ProbeData in common.slang");
[[nodiscard]] GpuReflectionProbe gpu_reflection_probe(const ExtractedReflectionProbe& p, const ProbeAtlasRecord& r) noexcept;

// CPU reference for the shader's box weight and parallax correction.
[[nodiscard]] float probe_weight(const schema::Vec3& position, const GpuReflectionProbe& p) noexcept;
[[nodiscard]] schema::Vec3 box_projected_direction(const schema::Vec3& reflection, const schema::Vec3& position, const GpuReflectionProbe& p) noexcept;
[[nodiscard]] schema::Vec3 box_projected_direction_rotated(const schema::Vec3& reflection, const schema::Vec3& position, const GpuReflectionProbe& p) noexcept;
[[nodiscard]] schema::Vec3 probe_local_position(const schema::Vec3& position, const GpuReflectionProbe& p) noexcept;  // in the box frame about its centre
// Each box takes at most the remaining weight. Below kProbeCovered the sky fills the rest.
struct ProbeBlend { std::vector<float> weights; float environment = 1; };
[[nodiscard]] ProbeBlend blend_reflection_probes(const schema::Vec3& position, std::span<const GpuReflectionProbe> probes, bool rotation) noexcept;

// The per-object probe (blending off): importance, smaller box, larger share of bounds inside, lower index; -1: none.
[[nodiscard]] int renderer_reflection_probe(const schema::Vec3& lo, const schema::Vec3& hi, std::span<const GpuReflectionProbe> probes, bool rotation) noexcept;

}  // namespace jage::renderer
