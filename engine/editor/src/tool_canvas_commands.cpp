#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/saturate.hpp"
#include "jage/editor/tool_canvas.hpp"

namespace jage::editor {
namespace {
namespace r = jage::rhi;

struct CanvasBench {
    std::vector<std::uint32_t> sizes{2048, 4096, 8192}, tiles{1, 25};
    std::uint32_t runs = 60;
};
struct CanvasCost { double gpu_us = -1, cpu_us = 0; };  // medians of one draw; -1: the device tells no frame's GPU time

double median(std::vector<double>& v) {
    if (v.empty()) return -1;
    std::ranges::sort(v);
    return v[v.size() / 2];
}

// A block of touched tiles in the middle of the map; the tool's pass draws nothing, so the rest is what the canvas itself costs.
bool measure(r::Device& device, ToolCanvas& canvas, std::uint32_t count, std::uint32_t runs, std::uint32_t& touched, CanvasCost& cost, std::string& error) {
    const auto side = core::saturate_cast<std::uint32_t>(std::ceil(std::sqrt(static_cast<double>(count)))) * ToolCanvas::kTile;
    const auto from = [&](std::uint32_t whole) { return static_cast<std::int32_t>(whole > side ? (whole - side) / 2 / ToolCanvas::kTile * ToolCanvas::kTile : 0); };
    std::vector<ToolCanvas::Tile> tiles = canvas.tiles({from(canvas.width()), from(canvas.height()), side, side});
    if (tiles.size() > count) tiles.resize(count);
    touched = static_cast<std::uint32_t>(tiles.size());
    const ToolCanvas::Pass pass = [&](r::CommandList& list, std::span<const ToolCanvas::Tile>) {
        r::RenderPassDesc desc;
        desc.name = "canvas-bench";
        desc.color_count = 1;
        desc.colors[0].texture = canvas.texture(0);
        desc.colors[0].load = r::LoadOp::Load;
        list.begin_render_pass(desc);
        list.end_render_pass();
    };
    const r::FrameGpuSpanScope timed(device);
    std::vector<double> gpu, cpu;
    for (std::uint32_t run = 0; run <= runs; ++run) {
        device.begin_frame();
        const std::uint64_t frame = device.frame_index();
        const auto began = std::chrono::steady_clock::now();
        const bool drawn = canvas.draw(tiles, pass, error);
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - began).count();
        device.end_frame();
        device.wait_idle();
        if (!drawn) return false;
        std::uint64_t ns = 0;
        const bool told = device.frame_gpu_span(frame, ns);
        if (run == 0) continue;  // the first makes what the others find
        cpu.push_back(us);
        if (told) gpu.push_back(static_cast<double>(ns) / 1000.0);
    }
    cost = {median(gpu), median(cpu)};
    if (const std::string lost = r::gpu_error_text(device); !lost.empty()) { error = lost; return false; }
    return true;
}

int cmd_canvas_bench(std::span<const std::string_view> args) {
    r::DeviceDesc dd;
    dd.name = "canvas-bench";
    CanvasBench bench;
    for (std::size_t i = 0; i < args.size(); i += 2) {
        const std::string next = i + 1 < args.size() ? std::string(args[i + 1]) : std::string();
        const auto number = static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10));
        if (args[i] == "--backend" && !next.empty()) { dd.prefer_native = false; if (!r::parse_backend(next, dd.backend)) { std::printf("unknown backend %s\n", next.c_str()); return 2; } }
        else if (args[i] == "--size" && number > 0) bench.sizes = {number};
        else if (args[i] == "--tiles" && number > 0) bench.tiles = {number};
        else if (args[i] == "--runs" && number > 0) bench.runs = number;
        else { std::printf("unknown argument %s\n", std::string(args[i]).c_str()); return 2; }
    }
    const std::unique_ptr<r::Device> device = r::create_device(dd);
    if (device == nullptr || device->capabilities().backend == r::Backend::Null) { std::printf("no native GPU backend\n"); return 1; }
    std::printf("%s, %s: one colour map in tiles of %u texels, medians of %u draws\n", std::string(r::backend_name(device->capabilities().backend)).c_str(), device->capabilities().device_name.c_str(), ToolCanvas::kTile, bench.runs);
    std::printf("  size  tiles   GPU us  a tile   CPU us  a tile  on the card\n");
    int code = 0;
    for (const std::uint32_t size : bench.sizes) {
        std::string error;
        ToolCanvas::Desc desc;
        desc.width = desc.height = size;
        desc.maps.resize(1);
        const std::unique_ptr<ToolCanvas> canvas = ToolCanvas::create(*device, std::move(desc), error);
        for (const std::uint32_t count : bench.tiles) {
            CanvasCost cost;
            std::uint32_t touched = 0;
            if (canvas == nullptr || !measure(*device, *canvas, count, bench.runs, touched, cost, error)) { std::printf("%6u  %s\n", size, error.c_str()); code = 1; break; }
            std::printf("%6u %6u %8.1f %7.2f %8.1f %7.2f  %7.1f MiB\n", size, touched, cost.gpu_us, cost.gpu_us / touched, cost.cpu_us, cost.cpu_us / touched, static_cast<double>(canvas->bytes()) / (1 << 20));
        }
    }
    return code;
}

}  // namespace
}  // namespace jage::editor

JAGE_COMMAND("canvas-bench", "editor", "time what a touched tile of a tool's canvas costs on the card and on the calling thread, at 2048, 4096 and 8192 texels a side", "[--size N] [--tiles N] [--runs N] [--backend <b>]", &jage::editor::cmd_canvas_bench, None,
             {.values = "size tiles runs backend"});
