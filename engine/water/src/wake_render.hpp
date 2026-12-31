#pragma once
// The wake field's pass (manual 37, "Wakes"): the tracks of the frame drawn as ribbons into two camera-centred levels.
#include <cstdint>
#include <span>
#include <string_view>
#include <string>
#include <vector>

#include "jage/renderer/gpu.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/scene/components.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/water/render.hpp"
#include "jage/water/water.hpp"

namespace jage::water::detail {

// the ribbon's vertex: x and z relative to the frame's anchor; s, y, age, speed; the water's moment, half width, the astern direction;
// the propeller's load
struct WakeVertex { float x, z, s, y, age, speed, moment, half_width, astern_x, astern_z, load; };
static_assert(sizeof(WakeVertex) == 44, "WakeVertex mirrors wake.slang's WakeIn");
struct WakeRibbon { std::vector<WakeVertex> vertices; std::vector<std::uint32_t> indices; float oldest = 0, cap = 0; double lo[2] = {0, 0}, hi[2] = {0, 0}; };
// A track's ribbon around `anchor` (world x, z); `coarse_texel` widens its margin so every term fades within it.
[[nodiscard]] WakeRibbon wake_ribbon(const WakeTrack& track, const double (&anchor)[2], float coarse_texel);

class WakeField {
public:
    explicit WakeField(renderer::Renderer& r) : renderer_(r) {}
    ~WakeField();
    WakeField(const WakeField&) = delete;
    WakeField& operator=(const WakeField&) = delete;
    // The frame's tracks around where the camera looks at the water (the plane at `water_y`; its forward x, y, z) at a tier: the ribbons
    // and the frame's fields (`frame.wake`); without tracks nothing is made.
    void collect(const std::vector<WakeTrack>& tracks, const double (&camera)[3], const double (&forward)[3], double water_y, const renderer::Mat4& view_projection,
                 const core::Vec3d& origin, renderer::WaterWeatherTier tier, renderer::WaterFrame& frame);
    // the levels this frame binds: 2, 1 at Low, 0 without a field
    [[nodiscard]] std::uint32_t levels() const noexcept { return active_ ? (shape_.coarse.texels > 0 ? 2u : 1u) : 0u; }
    // The levels' passes (before the depth pre-pass) and the textures the water reads.
    void record(rendergraph::Graph& g, std::vector<rendergraph::ResourceUse>& reads);
    [[nodiscard]] bool active() const noexcept { return active_; }
    [[nodiscard]] bool built() const noexcept { return fine_.texture.valid(); }
    [[nodiscard]] std::uint32_t tracks() const noexcept { return active_ ? tracks_ : 0u; }
    [[nodiscard]] std::uint32_t texels() const noexcept { return active_ ? shape_.fine.texels : 0u; }
    [[nodiscard]] std::uint32_t passes() const noexcept { return passes_; }
    // the ribbons' vertex buffers the views of the current device frame wrote, in view order (index and generation of each handle)
    [[nodiscard]] const std::vector<std::uint64_t>& frame_buffers() const noexcept { return frame_buffers_; }
    // the upload buffers the views' rings hold
    [[nodiscard]] std::uint32_t ring_buffers() const noexcept;
    // the levels in this frame's graph (empty without a field): the depth pre-pass reads them too
    [[nodiscard]] const std::vector<rendergraph::TextureId>& ids() const noexcept { return ids_; }
    [[nodiscard]] double build_ms() const noexcept { return active_ ? build_ms_ : 0.0; }
    bool ensure_ready();
    [[nodiscard]] bool heights() const noexcept { return ready_ && heights_; }  // the fine level carries the wake's height
    bool read(std::uint32_t level, WakeLevelRead& out, std::uint32_t mip = 0);

private:
    struct Level { rhi::TextureHandle texture; rhi::ResourceState state = rhi::ResourceState::Common; std::uint32_t index = 0, mips = 0; };
    struct Draw { std::uint32_t first = 0, count = 0; std::int32_t base = 0; float hull[4] = {}, oldest = 0, cap = 0; double lo[2] = {}, hi[2] = {}; };
    void ensure_targets();
    void release_targets();
    void record_level(rendergraph::Graph& g, std::uint32_t level, std::vector<rendergraph::ResourceUse>& reads);

    renderer::Renderer& renderer_;
    bool tried_ = false, ready_ = false, active_ = false;
    // the compile result holds the names the bindings view
    struct Program { shaders::CompileResult result; std::vector<rhi::ShaderBinding> bindings; std::unique_ptr<rhi::ShaderObject> object; [[nodiscard]] std::uint32_t slot(std::string_view n) const; };
    Program vs_, fs_, fs_height_, mips_, box_vs_;  // mips_: csWakeMips, or box_mips.slang's fsBox after box_vs_ where compute writes no texture
    bool fragment_mips_ = false, heights_ = false;  // heights_: a bindless device that blends into R16F: the fine level carries a height
    rhi::PipelineHandle pipeline_, height_pipeline_, mips_pipeline_;
    rhi::SamplerHandle sampler_, sampler_low_;
    WakeShape shape_{};
    Level fine_, coarse_, height_;  // height_: the fine level's height (R16F, no mips), which a lake's vertices take
    std::uint32_t tracks_ = 0, passes_ = 0, idle_ = 0;  // idle_: device frames since one had tracks
    bool busy_ = false;  // a view of the current device frame had tracks
    double build_ms_ = 0;
    double anchor_[2] = {0, 0}, centre_[2][2] = {};
    std::vector<Draw> draws_;
    // the ribbons' vertices and indices: persistent upload buffers, per view of a device frame one pair per frame in flight plus one
    struct Ring { rhi::BufferHandle vb, ib; std::uint64_t vertex_bytes = 0, index_bytes = 0; };
    std::vector<std::vector<Ring>> rings_;
    std::uint64_t ring_frame_ = ~std::uint64_t{0};  // the device frame the views are counted in
    std::uint32_t ring_views_ = 0, peak_views_ = 0, trim_frames_ = 0;  // views this device frame, the most of one since the last trim
    void release_rings(std::size_t keep);
    std::vector<std::uint64_t> frame_buffers_;
    rhi::BufferHandle vb_, ib_;
    std::vector<rendergraph::TextureId> ids_;
    std::vector<WakeVertex> vertices_;
    std::vector<std::uint32_t> indices_;
};

// a lake's top face: its centre, its normal, and its x and z axes with their lengths (metres per unit of the box)
struct LakeFrame { schema::Vec3 o, up, ax, az; float ul = 0, al = 0, zl = 0; };
[[nodiscard]] LakeFrame lake_frame(const scene::Mat4& m);

// Where the tier's patch mesh lies on a lake for a camera (manual 37, "Wakes"), in world space and metres: unit axes, the lake's sides from
// the centre (least x, largest x, least z, largest z), its uv there and a metre's; vertices within `radius` take the wake's height
struct LakePatch { schema::Vec3 x{}, z{}, up{}, centre{}; float sides[4] = {0, 0, 0, 0}, uv[4] = {0, 0, 0, 0}, radius = 0; };
// the patch about the world point (x, z), its centre in 4 m steps from the lake's; false where it misses the lake's top face or the radius is 0
[[nodiscard]] bool lake_patch(const scene::Transform& t, const Water& w, double x, double z, float radius, LakePatch& out);
struct LakeMesh { std::vector<renderer::GpuVertex> vertices; std::vector<std::uint32_t> indices; };
// a radius's patch mesh: its vertices are metres along a lake's axes from the patch's centre; the first `indices` cover all within `half`
struct LakePatchReach { float half = 0; std::uint32_t indices = 0; };
struct LakePatchMesh { LakeMesh mesh; std::vector<LakePatchReach> levels; std::uint32_t patch_vertices = 0; };
[[nodiscard]] LakePatchMesh lake_patch_mesh(float radius);
// the indices a lake needs: up to the level that reaches its farthest side
[[nodiscard]] std::uint32_t lake_patch_indices(std::span<const LakePatchReach> levels, const LakePatch& patch);
}  // namespace jage::water::detail
