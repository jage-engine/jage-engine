#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "jage/renderer/renderer.hpp"
#include "jage/renderer/water_material.hpp"
#include "jage/water/water.hpp"

namespace jage::renderer { class Renderer; }
namespace jage::rhi { class Device; }

// The water renderer (manual 37, "Rendering"): every renderer draws the ocean, lakes and rivers once it is ready; hosts that make
// a renderer outside the extension list attach it themselves.
namespace jage::water {

void attach_renderer(renderer::Renderer& r);
void detach_renderer(renderer::Renderer& r);

// What the water source drew in the last frame of a renderer.
struct RenderStats {
    std::uint32_t surfaces = 0;     // ocean grid, lakes and rivers drawn by the last camera
    std::uint32_t table_size = 0;   // the two large cascades' table size (256 with an ocean, 64 for lakes and rivers alone), 0 none
    std::uint32_t small_table_size = 0;  // the smallest cascade's (the tier: 64, 128 or 256)
    // the world sea's sets: their own buffers and textures and CPU spectra, without an epoch's staged upload and a next stair's build
    std::uint64_t table_gpu_bytes = 0, table_cpu_bytes = 0;
    bool pipelines = false;         // the shaders and pipelines exist: built by the first frame with water, never before
    bool zone_sea = false;          // a weather zone's sea evolved in its own table sets (manual 37, "The sea in weather zones")
    std::uint32_t zone_seas = 0;       // the zone seas evolved: a set for every distinct sea state within the drawn range and its pre-roll
    std::uint32_t zone_sea_zones = 0;  // the zones whose records mixed them per vertex and fragment
    std::uint32_t zone_sea_builds = 0; // zone sea sets made or given a new sea state since attaching
    std::uint32_t zone_sea_jobs = 0;   // of them made on a job while no zone of the sea reached into the drawn range
    std::uint32_t sea_stairs = 0;      // the world sea given a new sea state after its first since attaching (manual 37, "The world sea's next stair")
    std::uint32_t sea_stairs_ahead = 0;  // of them made ahead on a job, so the stair's frame made no spectrum
    std::uint32_t epoch_uploads = 0;        // table sets uploaded at an epoch since attaching (manual 37, "The epoch's cost")
    std::uint32_t epoch_uploads_ahead = 0;  // of them with the spectrum turned off the frame: ahead of the epoch or by a zone sea's job
    // the water and weather tier and the reflection it drew (manual 37, "Reflection per tier"): 0 the probe, 1 screen-space at half, 2 at full resolution
    std::uint8_t tier = 3, reflection = 0;
    std::uint8_t surface_detail = 2;   // the surface detail drawn (manual 37, "Surface detail"): 1 low, 2 full
    bool front_low = false;            // the last depth and normal pre-pass drew at low surface detail (the flow read at the vertices)
    std::uint32_t reflection_width = 0, reflection_height = 0, reflection_steps = 0;  // the screen-space reflection's target and march, 0 without
    std::uint32_t reflection_passes = 0;  // screen-space reflection passes recorded since attaching
    std::uint32_t flow_fields = 0;     // flow field textures the last frame bound (manual 37, "Flow fields"), 0 without one
    std::uint32_t flow_uploads = 0;    // flow field textures uploaded since attaching: one per new field
    std::uint32_t ripple_maps = 0;     // lakes' distance maps to the rivers inside them made since attaching
    std::uint64_t ripple_probes = 0;   // points asked beside lakes with their own ripples since attaching: none while no body near one changes
    bool surface_time = false;         // the last frame ran lakes and rivers on the game's water clock
    // the wake field (manual 37, "Wakes"): tracks drawn, fine texels a side (0: no field), textures made, passes since attaching
    std::uint32_t wake_tracks = 0, wake_texels = 0;
    bool wake_textures = false;
    std::uint32_t wake_passes = 0;
    std::uint32_t wake_levels = 0;     // the levels the last frame bound: 2, 1 at Low, 0 without a field (none in view included)
    double wake_build_ms = 0;          // the CPU's ribbons and their upload in the last frame (zone water.render.wake)
    std::uint32_t shore_fields = 0;    // shore fields made since attaching (manual 37, "Shore surf"), none where the device cannot read one
    std::uint32_t dry_volumes = 0;     // the world's dry volumes while the last camera saw one, else 0 (manual 37, "Dry volumes")
    std::uint64_t dry_bytes = 0;       // their index and fields on the GPU
    std::uint32_t dry_uploads = 0;     // uploads of both since attaching
    std::uint32_t falls = 0, fall_draws = 0;  // the last camera's waterfalls and their draws (manual 37)
    renderer::WaterLens lens = renderer::WaterLens::Air;  // where the last camera was (manual 37, "Underwater"); `lens_height` the surface over it, 0 in the air
    float lens_height = 0;
    std::uint32_t early_frames = 0;    // frames since attaching a camera in the water drew as from the air: its views were not made yet
    std::uint32_t views_made = 0;      // materials of the views inside made since attaching, three a body
    std::uint32_t under_draws = 0, lens_passes = 0, lens_bytes = 0;  // the last camera's draws and passes of the view inside, and its lens map
    std::vector<std::uint64_t> wake_buffers;  // the ribbons' vertex buffers the last frame's views wrote, in view order (handle index and generation)
    std::uint32_t wake_ring_buffers = 0;      // the ribbons' upload buffers the field holds, vertices and indices of every view's ring
    std::uint32_t wake_patch_builds = 0;  // patch meshes made since attaching, one a tier for all lakes and cameras
    std::uint32_t wake_patches = 0, wake_patch_vertices = 0;  // lakes the last view drew with one, their vertices that take the wake's height
};
[[nodiscard]] RenderStats render_stats(const renderer::Renderer& r);
// A still of a camera that starts in the water, after its first frame: draws until its views are made, then starts the history (the exposure) anew
[[nodiscard]] bool past_early_frames(renderer::Renderer& r, ecs::World& world, const renderer::RenderSettings& settings, std::vector<std::uint8_t>& pixels, std::string& error);
// The last camera's water normal and perceptual roughness from the pre-pass at Medium and High (RGBA per pixel, row 0 at the top): false at Low
[[nodiscard]] bool read_front_normal(renderer::Renderer& r, std::vector<float>& rgba, std::uint32_t& width, std::uint32_t& height);
// The screen-space reflection at Medium and High (true, the default) or the probe alone at every tier: the cost's reference and the tests'
void set_screen_reflection(renderer::Renderer& r, bool on);
// Which parts of every waterfall are drawn, one bit per renderer::WaterFallPart; all of them unless set: the stills' way to show one alone
void set_fall_parts(renderer::Renderer& r, std::uint32_t parts);
// The last camera's screen-space reflection, RGBA per texel (rgb the hit's colour times a, a its weight, 0 where the ray missed), row 0 at the top
[[nodiscard]] bool read_reflection(renderer::Renderer& r, std::vector<float>& rgba, std::uint32_t& width, std::uint32_t& height);
// The shore field of a camera, RGBA per cell. Ground selects the field used by the ground and vertices, otherwise the water's.
[[nodiscard]] bool read_shore_field(renderer::Renderer& r, std::uint64_t camera, bool ground, renderer::ShoreSurfFrame::Field& area, std::vector<float>& rgba);
// A tier's ocean grid (manual 37, "The ocean grid and lakes"): a centre vertex and `rings` rings of `segments` vertices whose radius
// grows geometrically from `spacing` to the render distance; the draw centres it on the camera snapped to `spacing`.
struct OceanGridShape { float spacing = 0; std::uint32_t rings = 0, segments = 0; double growth = 0; };
[[nodiscard]] OceanGridShape ocean_grid_shape(OceanTier tier, float render_distance);
[[nodiscard]] double ocean_grid_ring_radius(const OceanGridShape& g, std::uint32_t ring);
// The cascades' mip 0 as the last frame left them (RGBA half floats per texel, a table per cascade of `sizes` texels a side): tests
// compare them to the CPU. `sea` k: the zone sea slot k's (the slots fill from 1 in the order the seas reach the drawn range).
[[nodiscard]] bool read_cascades(renderer::Renderer& r, std::vector<std::vector<std::uint16_t>>& displacement, std::vector<std::uint32_t>& sizes, std::uint32_t sea = 0);
// The large cascades' mip 0 by the fragment form, the sampler's modes of `state` at `seconds` summed per texel, read back for renderer.floor:
// per cascade `n` x `n` texels (row j along z) of (chop dx, height, chop dz, 0) (manual 37, "The cascades without compute").
[[nodiscard]] bool run_mode_sum_probe(rhi::Device& device, const SeaState& state, double seconds, std::uint32_t n, std::vector<std::vector<float>>& displacement, std::string& error);
// The water depth pre-pass of the last frame's camera: the nearest water surface's linear view depth per pixel, seen from above or below (1e30 where none),
// `width` by `height`, row 0 at the top. Tests read the drawn sea's heights through it. `sided`: below 0 where it is seen from below, for a camera in the water.
[[nodiscard]] bool read_front_depth(renderer::Renderer& r, std::vector<float>& depth, std::uint32_t& width, std::uint32_t& height, bool sided = false);
// One GPU buffer of a table set in the last frame as 32-bit floats (the spectrum, the two FFT tables, the displacement textures' mip chains): set 0
// holds the first cascade, set 1 the smallest when its size differs. A backend's stages compared with the CPU's. `sea` k: the zone sea slot k's.
enum class OceanBuffer : std::uint8_t { Spectrum, FftA, FftB, DisplacementChain };
[[nodiscard]] bool read_ocean_buffer(renderer::Renderer& r, OceanBuffer which, std::vector<float>& out, std::uint32_t set = 0, std::uint32_t sea = 0);
// The next frames run only the first `stages` of the 2 log2(n) inverse-FFT stages (rows, then columns): the table is in FftA after
// any count. The stage report compares every stage with the CPU's.
inline constexpr std::uint32_t kAllOceanFftStages = 0xFFFFFFFFu;
void set_ocean_fft_stages(renderer::Renderer& r, std::uint32_t stages);

// The wake field's levels per tier (manual 37, "Wakes"): the fine and the coarse level's extent in metres and texels a side.
struct WakeLevelShape { float extent = 0; std::uint32_t texels = 0; };
// patch: the metres on each of a lake's axes about the camera within which its 0.5 m cells take the wake's height (manual 37, "Wakes")
struct WakeShape { WakeLevelShape fine, coarse; float patch = 0; };
[[nodiscard]] WakeShape wake_shape(OceanTier tier);
// The last frame's wake level (0 fine, 1 coarse) at a mip: per texel slope x, slope z, foam, turbulence, row 0 at the level's +z edge,
// column 0 at its -x edge, around its centre's world x and z; level 2 the fine level's height (metres), one value a texel.
struct WakeLevelRead { std::vector<float> rgba; std::uint32_t texels = 0; double centre_x = 0, centre_z = 0; float extent = 0; };
[[nodiscard]] bool read_wake(renderer::Renderer& r, std::uint32_t level, WakeLevelRead& out, std::uint32_t mip = 0);

}  // namespace jage::water
