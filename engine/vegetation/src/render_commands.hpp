#pragma once
#include "project_view.hpp"
#include "jage/core/command_part.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::vegetation::view {
namespace rn = renderer;
using Args = std::span<const std::string_view>;
using Positions = std::vector<std::string>;

std::string option(Args args, std::string_view name, std::string_view fallback);
bool flag(Args args, std::string_view name);
std::uint32_t number(Args args, std::string_view name, std::uint32_t fallback);
bool vec3(const std::string& text, schema::Vec3& out);
std::unique_ptr<rhi::Device> device(std::string& error);
core::json::Value whole(std::uint64_t v);
double median(std::vector<double> v);
int report(rn::Renderer& r, ecs::World& world, VegetationRenderer& cells, const rn::RenderSettings& s, std::uint32_t frames, bool json, const std::string& out);

// A run's frames through one graph with GPU timestamps: per pass and the whole frame on the GPU, the source's CPU times
struct Timed {
    std::map<std::string, std::vector<double>> pass_ms;
    std::vector<double> frame_gpu, frame_cpu, collect, grow, cull;
    std::uint32_t active = 0, paused = 0;
};
bool timed_frames(rhi::Device& dev, rn::Renderer& r, ecs::World& w, const rn::RenderSettings& s, VegetationRenderer& cells, std::uint32_t frames, std::uint32_t first,
                  const std::function<void(std::uint32_t)>& move, double frame_seconds, Timed& out, std::string& error, bool span = false);

struct BenchView {
    scene_detail::Stage* stage = nullptr;
    VegetationRenderer* cells = nullptr;
    schema::Vec3 eye{}, target{};
    float plant_reach = 0;
    std::shared_ptr<void> resources;  // A generated view owns its cells until its last timed frame.
};
struct BenchSource {
    std::string name;
    std::function<bool(rn::Renderer&, bool, float, bool, BenchView&, std::string&)> prepare;
    std::function<int(rhi::Device&, rn::Renderer&, std::uint32_t, std::uint32_t, std::uint32_t, bool)> measure;
};
int bench_command(Args args, const Positions& pos, const BenchSource* source);
using Draw = int (*)(Args, rn::Renderer&, rn::RenderSettings&, StageMode, float, std::uint32_t, bool, const std::string&);
int render_cells(Args args, const Positions& pos, Draw draw);

}  // namespace jage::vegetation::view
