#pragma once
#include <cstdint>
#include <memory>
#include <string>

#include "jage/assets/image.hpp"
#include "jage/core/bench.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"

// Shared GPU bench helpers for rendering bench scenes and `jage hlod scene` (manual 15, "Bench scenes").
namespace jage::renderer {

struct BenchFrameHooks {
    void (*before_step)(void* user, std::uint64_t step) = nullptr;  // inside the measured step, before the frame: the step's content (camera, clocks)
    void (*after_step)(void* user, std::uint64_t step) = nullptr;   // after end_step and the helper's own reports: the scene's reports of that step
    void* user = nullptr;
    std::int64_t* render_end_ns = nullptr;  // time after the last device call, before profiler collection
};

// Creates the offscreen device for a bench scene, returns Unsupported on the null backend and records the backend on `session`.
[[nodiscard]] std::unique_ptr<rhi::Device> create_bench_device(core::BenchSession& session, core::BenchOutcome& outcome, std::string& error);
// Renders one idle load frame before session.loaded(), steps through one render graph with GPU timestamps, drains frames in flight and reports memory.
[[nodiscard]] core::BenchOutcome run_bench_frames(core::BenchSession& session, rhi::Device& device, Renderer& renderer, ecs::World& world,
                                                  RenderSettings& settings, const BenchFrameHooks& hooks, std::string& error);

// The bicubic controls use the selected backend's render size.
[[nodiscard]] bool apply_upscaler_bench_params(const core::BenchSession& session, RenderSettings& settings, std::string& error);

// The hashed 256 x 256 ground of stochastic sampling's bench scene renderer/stochastic-ground and its tests: earthy blotches of 32
// texels and a bright pebble in each, whose repeat is easy to see from above (manual 15, "Stochastic sampling")
[[nodiscard]] assets::Image stochastic_ground_texture();

}  // namespace jage::renderer
