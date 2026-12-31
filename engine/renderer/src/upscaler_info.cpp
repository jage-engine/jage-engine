// source: own, manual 15 "Upscalers"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>

#include "render_command.hpp"
#include "upscaler_info.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::renderer {

namespace r = rhi;

void describe_upscalers(const rhi::Capabilities& caps, UpscalerBackend backend, UpscalerMode mode,
                        std::uint32_t width, std::uint32_t height, bool json) {
    std::string reason;
    const UpscalerBackend runs = resolve_upscaler(caps, backend, reason);
    if (!json) {
        std::printf("upscalers on %s (%s), manual 15 \"Upscalers\"\n", std::string(r::backend_name(caps.backend)).c_str(), caps.device_name.c_str());
        for (const UpscalerBackend b : {UpscalerBackend::Xess, UpscalerBackend::Fsr}) {
            const std::string why = upscaler_refusal(caps, b);
            std::printf("  %-5s %s\n", std::string(upscaler_name(b)).c_str(), why.empty() ? "runs" : why.c_str());
        }
        std::printf("  asked %s, runs %s%s%s\n", std::string(upscaler_name(backend)).c_str(), std::string(upscaler_name(runs)).c_str(), reason.empty() ? "" : ": ", reason.c_str());
        std::printf("  %-18s %6s %6s %12s %12s\n", "mode", "fsr", "xess", "render, fsr", "render, xess");
        for (const UpscalerMode m : {UpscalerMode::NativeAa, UpscalerMode::Quality, UpscalerMode::Balanced, UpscalerMode::Performance, UpscalerMode::UltraPerformance}) {
            const std::string fsr = std::to_string(upscaler_render_side(width, UpscalerBackend::Fsr, m)) + "x" + std::to_string(upscaler_render_side(height, UpscalerBackend::Fsr, m));
            const std::string xess = std::to_string(upscaler_render_side(width, UpscalerBackend::Xess, m)) + "x" + std::to_string(upscaler_render_side(height, UpscalerBackend::Xess, m));
            std::printf("  %-18s %6.2f %6.2f %12s %12s\n", std::string(upscaler_mode_name(m)).c_str(), static_cast<double>(upscaler_ratio(UpscalerBackend::Fsr, m)),
                        static_cast<double>(upscaler_ratio(UpscalerBackend::Xess, m)), fsr.c_str(), xess.c_str());
        }
    }
    else {
        UpscalerStatus s;
        s.requested = backend; s.active = runs; s.mode = mode; s.ratio = upscaler_ratio(runs, mode); s.reason = reason;
        s.display_width = width; s.display_height = height;
        s.render_width = upscaler_render_side(width, runs, mode); s.render_height = upscaler_render_side(height, runs, mode);
        std::printf("%s\n", upscaler_status_json(s).c_str());
    }
}

int upscaler_info(std::span<const std::string_view> args) {
    UpscalerBackend backend = UpscalerBackend::Fsr;
    std::uint32_t width = 1280, height = 800;
    std::vector<UpscalerMode> modes;
    bool json = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (args[i] == "--backend" && has) {
            const std::optional<UpscalerBackend> b = parse_upscaler(next);
            if (!b) { std::printf("--backend takes none, fsr or xess\n"); return 2; }
            backend = *b; ++i;
        } else if (args[i] == "--mode" && has) {
            if (next == "all") modes = {UpscalerMode::Quality, UpscalerMode::Balanced, UpscalerMode::Performance, UpscalerMode::UltraPerformance, UpscalerMode::NativeAa};
            else if (const std::optional<UpscalerMode> m = parse_upscaler_mode(next)) modes = {*m};
            else { std::printf("--mode takes native_aa, quality, balanced, performance, ultra_performance or all\n"); return 2; }
            ++i;
        } else if (args[i] == "--size" && has) {
            unsigned w = 0, h = 0;
            if (std::sscanf(next.c_str(), "%ux%u", &w, &h) != 2 || w < 16 || h < 16 || w > 16384 || h > 16384) { std::printf("--size takes WxH from 16x16 to 16384x16384\n"); return 2; }
            width = w; height = h; ++i;
        } else if (args[i] == "--json") json = true;
        else { std::printf("unknown option %s\n", std::string(args[i]).c_str()); return 2; }
    }
    if (modes.empty()) modes = {UpscalerMode::Quality};
    r::DeviceDesc dd;
    dd.name = "jage-render-upscaler";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev) { std::printf("render upscaler: no device\n"); return 1; }
    const r::Capabilities& caps = dev->capabilities();
    describe_upscalers(caps, backend, modes.front(), width, height, json);
    return 0;
}

}  // namespace jage::renderer
