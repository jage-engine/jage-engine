#pragma once
#include "jage/water/acceptance.hpp"
#include "jage/water/render.hpp"

namespace jage::water {

void link_world_stage() noexcept;

namespace detail {
int wake_command(std::span<const std::string_view> rest);
}  // namespace detail

// The wake stills and their cost (manual 37, "Wakes"; `jage ocean wake`): three vessels or twelve on a lake under a low sun, before,
// after and `sequence` frames at 60 Hz per camera; `timing_frames` frames with and without the tracks, in blocks, for the cost.
struct WakeCaptureOptions {
    std::string out_dir;                 // the PNGs (none: the cost alone)
    OceanTier tier = OceanTier::High;
    std::uint32_t width = 1920, height = 1080;
    std::uint32_t tracks = 3;            // 3 or 12
    std::uint32_t sequence = 5;
    std::uint32_t timing_frames = 0;
    std::vector<std::string> cameras;    // empty: every camera
    float wake_slope = 1, wake_foam = 1;  // the lake's Water.wake_slope and wake_foam
};
// the medians (and tenth percentiles, p10) of the GPU's frame, the wake passes (water-wake-*), the water passes and the transparent
// forward pass (the water's shading) with the tracks, and without them
struct WakeShot {
    std::string camera, path;
    std::uint32_t tracks = 0, frames = 0;
    double gpu_ms = 0, before_gpu_ms = 0, wake_gpu_ms = 0, water_gpu_ms = 0, before_water_gpu_ms = 0, shading_gpu_ms = 0, before_shading_gpu_ms = 0;
    double wall_ms = 0, before_wall_ms = 0;  // a frame's wall time to the GPU's end (each frame waited for), with and without
    double gpu_ms_p10 = 0, before_gpu_ms_p10 = 0, wake_gpu_ms_p10 = 0, shading_gpu_ms_p10 = 0, before_shading_gpu_ms_p10 = 0;
};
[[nodiscard]] bool capture_wakes(const WakeCaptureOptions& options, std::vector<WakeShot>& shots, std::string& error);

// The captures (manual 37, "Captures"): the open sea in each weather from the same camera, or the canal city or the coast in their
// own weather, one PNG each, with the CPU and GPU cost of the frame and of the water per frame.
struct CaptureOptions {
    std::string out_dir;                 // the PNGs: <scene>-<weather>-<tier>.png
    AcceptanceScene scene = AcceptanceScene::OpenSea;
    std::vector<std::uint32_t> weathers{0, 1, 2};  // the open sea's: 0 calm, 1 medium, 2 rough
    OceanTier tier = OceanTier::High;
    std::uint32_t width = 1280, height = 720;
    double seconds = 20;                 // the presentation time of the still
    std::uint32_t timing_frames = 30;    // frames rendered to measure the cost
    // look overrides for side-by-side stills on every water surface (negative: as authored), the tag appended to the file names
    float foam = -1, roughness = -1, clarity = -1;
    bool deep = false;
    schema::Color deep_color{};
    std::string tag;
    std::uint32_t lights = 0;            // unshadowed Point lights 6 m over the camera's target, 12 m apart, reaching the near sea
    std::vector<float> zone_winds;       // a weather zone of each wind side by side over the right half of the view (manual 37, "The sea in weather zones")
    // shore surf overrides, negative the scene's; the water clock's seconds; on the coast the surf on a Lake (manual 37, "Shore surf")
    float surf_height = -1, surf_wavelength = -1, surf_speed = -1, surf_band = -1, surf_reach = -1, surf_foam = -1;
    float surf_variation = -1, surf_breakup = -1, surf_channels = -1, surf_drying = -1;
    double surf_time = -1;
    float caustics = -1, shafts = -1, distortion = -1;  // underwater overrides (manual 37, "Underwater"), negative as authored
    float clear_hour = -1;                              // a clear sky at this hour in place of the scene's weather; negative as authored
    bool surf_lake = false;
    // another view than the scene's: the eye and the point it looks at
    bool view = false;
    float eye[3] = {0, 0, 0}, target[3] = {0, 0, 0};
};
// The coast's surf: height, wavelength, speed, band, reach and foam
inline constexpr float kCoastSurf[6] = {1.1f, 22.0f, 5.5f, 18.0f, 9.0f, 1.0f};
// A pass of the timing frames by its graph name: its GPU time's median and the tenth and ninetieth of a hundred (a pass with two speeds shows there)
struct PassCost { std::string name; double gpu_ms = 0, gpu_ms_p10 = 0, gpu_ms_p90 = 0; };
// shading_gpu_ms: the transparent forward pass, where the water shades with the sun and its cluster's lights; zone_gpu_ms: the zones' seas'
// passes (water-zone-*, part of water_gpu_ms); zone_seas: the zone seas the frames evolved; passes: every pass that took GPU time
struct CaptureShot { std::uint32_t weather = 0; std::string path; double cpu_ms = 0, gpu_ms = 0, water_gpu_ms = 0, shading_gpu_ms = 0, zone_gpu_ms = 0; float significant_wave_height = 0; std::uint32_t zone_seas = 0; renderer::WaterLens lens = renderer::WaterLens::Air; float lens_height = 0; std::vector<PassCost> passes; };
[[nodiscard]] bool capture_open_sea(const CaptureOptions& options, std::vector<CaptureShot>& shots, std::string& error);

}  // namespace jage::water
