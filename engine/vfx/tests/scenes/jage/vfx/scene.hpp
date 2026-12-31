#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/vfx/preview.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::rhi { class Device; }

// The VFX test scene, the bench behind the measured costs and the determinism hash (manual 31, "Test scene and costs").
namespace jage::vfx {

struct SceneOptions {
    std::uint32_t width = 640, height = 360, frames = 120;
    float dt = 1.0f / 60.0f;
    std::string profile;  // empty: the process's default profile
};
// What state_hash mixes: integer words compared exactly, floats within bounds (layout in manual 31, "Measured cost").
struct StateValues {
    std::vector<std::uint32_t> words;
    std::vector<float> values;
};
struct SceneReport {
    std::uint32_t frames = 0, emitters = 0, gpu_emitters = 0, particles = 0, gpu_particles = 0, draws = 0, trail_points = 0;
    double cpu_ms = 0;      // the VFX system's update per frame in CPU time (the budget's measure), mean over the measured frames
    double collect_ms = 0;  // the particle source's per-camera work in CPU time, mean
    double cpu_wall_ms = 0, collect_wall_ms = 0;  // the same two in wall time: what the machine's other work stretches
    double gpu_ms = 0;      // the vfx passes' GPU time per frame, mean (0 without a device)
    double frame_gpu_ms = 0;  // every pass of the frame, mean: what the vfx passes are a share of
    std::vector<std::pair<std::string, double>> passes;  // the vfx passes by name, mean ms per frame
    Budget budget;
    bool within_budget = false;
    bool gpu_simulation = false;  // the renderer simulates GPU particles (vfx::gpu_simulates); without it gpu_emitters is 0 and the CPU holds every particle
    bool gpu_compacts = false;  // the renderer's compaction mode for GPU particles at the end of the run (vfx::gpu_compacts)
    std::uint64_t hash = 0;  // the particles after the last frame
    StateValues state;  // state_values after the last frame
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> rgba;  // the last frame, RGBA8 rows top-down (with a device)
};
// The VFX test scene (manual 31, "Measured cost"); a null `renderer` builds it without materials.
[[nodiscard]] bool build_scene(renderer::Renderer* renderer, ecs::World& world, std::string& error);
[[nodiscard]] bool run_scene(rhi::Device* device, const SceneOptions& options, SceneReport& out, std::string& error);

struct BenchReport {
    std::uint32_t particles = 0;
    double cpu_simulate_ns = 0;  // per 10 000 particles per frame: the CPU path's simulation
    double cpu_draw_ns = 0;      // per 10 000 particles per frame: the CPU path's records for the expansion
    double gpu_ns = 0;           // per 10 000 particles per frame: the GPU path's simulation and expansion (0 without gpu_simulation)
    bool gpu_simulation = false; // the device's renderer simulates GPU particles (vfx::gpu_simulates): the GPU path was measured
    double gpu_cpu_path_ns = 0;  // per 10 000 particles per frame: the expansion of CPU records on the GPU
};
[[nodiscard]] bool bench(rhi::Device* device, std::uint32_t particles, std::uint32_t frames, BenchReport& out, std::string& error);

// The collision decals' costs: placement by particle hits, then `count` decals in view of the test scene (manual 31, "Collision decals")
struct DecalBenchOptions {
    std::uint32_t count = 64, frames = 120, width = 1920, height = 1080;
    std::string profile;  // empty: the process's default profile
    bool off = false;     // the run-time switch off after the placement
};
struct DecalBenchReport {
    std::uint32_t placed = 0, queued = 0, drawn = 0, feature_passes = 0, max_decals = 0;
    bool pass = false;            // the frame had the decal-queued pass
    double place_us = 0;          // CPU per decal a particle hit placed (the hit's event, the hash, the frame, the pool), with the pool's ageing
    double age_us = 0;            // CPU per frame: the pool's ageing in the VFX update
    double queue_us = 0;          // CPU per frame: the particle source queueing the pool for the renderer
    double prepare_us = 0;        // CPU per frame: the renderer's culling, records and draws of the queue
    double pass_gpu_ms = 0;       // GPU per frame: the decal-queued pass
    double frame_gpu_ms = 0;      // GPU per frame: the passes' times summed, overlapping passes counted twice
    double frame_wall_ms = 0;     // wall time per frame with the device kept busy: the frame's throughput
    std::vector<std::pair<std::string, double>> passes;  // GPU per frame by pass, mean ms
};
[[nodiscard]] bool run_decal_bench(rhi::Device* device, const DecalBenchOptions& options, DecalBenchReport& out, std::string& error);

inline constexpr std::size_t kStateParticleFloats = 25, kStatePointFloats = 9, kStateFloats = 8;  // the last 4 of a particle and a point are colour x 255
void state_values(const ecs::World& world, StateValues& out);

}  // namespace jage::vfx

JAGE_FP_STRICT_END
