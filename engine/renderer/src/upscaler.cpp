// source: own, manual 15 "Upscalers"

// The upscaler interface: modes, the fallback chain and the status (manual 15, "Upscalers").
#include "jage/renderer/upscaler.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/rhi/rhi.hpp"
#include "upscaler_internal.hpp"

namespace jage::renderer {

float upscaler_ratio(UpscalerBackend backend, UpscalerMode mode) noexcept {
    if (backend == UpscalerBackend::None) return 1.0f;
    // FSR 3.1: 1.5, 1.7, 2.0, 3.0; XeSS 3: 1.7, 2.0, 2.3, 3.0; both 1.0 for native anti-aliasing
    const bool xess = backend == UpscalerBackend::Xess;
    switch (mode) {
        case UpscalerMode::NativeAa: return 1.0f;
        case UpscalerMode::Quality: return xess ? 1.7f : 1.5f;
        case UpscalerMode::Balanced: return xess ? 2.0f : 1.7f;
        case UpscalerMode::Performance: return xess ? 2.3f : 2.0f;
        case UpscalerMode::UltraPerformance: return 3.0f;
    }
    return 1.0f;
}

float upscaler_scale(UpscalerBackend backend, UpscalerMode mode) noexcept { return 1.0f / upscaler_ratio(backend, mode); }

std::uint32_t upscaler_render_side(std::uint32_t display, UpscalerBackend backend, UpscalerMode mode) noexcept {
    const double exact = static_cast<double>(display) / static_cast<double>(upscaler_ratio(backend, mode));
    const double side = backend == UpscalerBackend::Xess ? std::ceil(exact - 1e-6) : std::round(exact);  // XeSS's smallest input is the side rounded up
    return std::max(1u, core::saturate_cast<std::uint32_t>(side));
}

float upscaler_mip_bias(UpscalerBackend backend, std::uint32_t render_width, std::uint32_t display_width) noexcept {
    if (backend == UpscalerBackend::None || render_width == 0 || display_width == 0) return 0.0f;
    const double ratio = std::min(1.0, static_cast<double>(render_width) / static_cast<double>(display_width));
    return static_cast<float>(std::log2(ratio) - (backend == UpscalerBackend::Fsr ? 1.0 : 0.0));
}

std::uint32_t upscaler_jitter_phases(UpscalerBackend backend, std::uint32_t render_width, std::uint32_t display_width) noexcept {
    const double ratio = static_cast<double>(std::max(1u, display_width)) / static_cast<double>(std::max(1u, render_width));
    const double phases = 8.0 * ratio * ratio;
    const double whole = backend == UpscalerBackend::Xess ? std::ceil(phases - 1e-9) : std::floor(phases);
    return std::max(1u, core::saturate_cast<std::uint32_t>(whole));
}

std::string_view upscaler_name(UpscalerBackend backend) noexcept {
    switch (backend) {
        case UpscalerBackend::Fsr: return "fsr";
        case UpscalerBackend::Xess: return "xess";
        case UpscalerBackend::None: break;
    }
    return "none";
}

std::string_view upscaler_mode_name(UpscalerMode mode) noexcept {
    switch (mode) {
        case UpscalerMode::NativeAa: return "native_aa";
        case UpscalerMode::Quality: return "quality";
        case UpscalerMode::Balanced: return "balanced";
        case UpscalerMode::Performance: return "performance";
        case UpscalerMode::UltraPerformance: return "ultra_performance";
    }
    return "quality";
}

std::optional<UpscalerBackend> parse_upscaler(std::string_view name) noexcept {
    for (const UpscalerBackend b : {UpscalerBackend::None, UpscalerBackend::Fsr, UpscalerBackend::Xess})
        if (name == upscaler_name(b)) return b;
    return std::nullopt;
}

std::optional<UpscalerMode> parse_upscaler_mode(std::string_view name) noexcept {
    for (const UpscalerMode m : {UpscalerMode::NativeAa, UpscalerMode::Quality, UpscalerMode::Balanced, UpscalerMode::Performance, UpscalerMode::UltraPerformance})
        if (name == upscaler_mode_name(m)) return m;
    return std::nullopt;
}

std::string upscaler_refusal(const rhi::Capabilities& caps, UpscalerBackend backend) {
    if (backend == UpscalerBackend::None) return {};
    if (backend == UpscalerBackend::Xess) {
        if (caps.backend != rhi::Backend::D3D12) return "XeSS runs on D3D12 on Windows only, this device is " + std::string(rhi::backend_name(caps.backend));
        return xess_library_refusal();
    }
    if (caps.backend == rhi::Backend::WebGpu) return "FSR needs a depth minimum across compute groups that its WebGPU shaders cannot write";
    if (caps.backend == rhi::Backend::Gles) return "FSR has no form on the GL path";
    if (!caps.compute) return "FSR needs compute shaders, this device has none";
    if (!caps.storage_textures) return "FSR needs storage textures, this device writes none";
    if (!caps.hdr_targets) return "FSR needs RGBA16Float targets for its histories";
    if (caps.max_compute_invocations < 256 || caps.max_compute_shared_bytes < 4096) return "FSR's pyramid needs compute groups of 256 threads and 4096 bytes of shared memory";
    return {};
}

UpscalerBackend resolve_upscaler(const rhi::Capabilities& caps, UpscalerBackend requested, std::string& reason) {
    reason.clear();
    UpscalerBackend b = requested;
    while (b != UpscalerBackend::None) {
        const std::string why = upscaler_refusal(caps, b);
        if (why.empty()) return b;
        reason += (reason.empty() ? "" : "; ") + why;
        b = b == UpscalerBackend::Xess ? UpscalerBackend::Fsr : UpscalerBackend::None;
    }
    return b;
}

std::string upscaler_status_json(const UpscalerStatus& s) {
    using core::json::Value;
    core::json::Object o;
    o.emplace_back("requested", Value(upscaler_name(s.requested)));
    o.emplace_back("active", Value(upscaler_name(s.active)));
    o.emplace_back("mode", Value(s.reference_scale ? std::string_view("custom") : upscaler_mode_name(s.mode)));
    o.emplace_back("ratio", Value(static_cast<double>(s.ratio)));
    o.emplace_back("render_width", Value(static_cast<std::int64_t>(s.render_width)));
    o.emplace_back("render_height", Value(static_cast<std::int64_t>(s.render_height)));
    o.emplace_back("display_width", Value(static_cast<std::int64_t>(s.display_width)));
    o.emplace_back("display_height", Value(static_cast<std::int64_t>(s.display_height)));
    o.emplace_back("resets", Value(static_cast<std::int64_t>(s.resets)));
    o.emplace_back("reset", Value(s.reset));
    o.emplace_back("bytes", Value(static_cast<std::int64_t>(s.bytes)));
    o.emplace_back("jitter_phases", Value(static_cast<std::int64_t>(s.jitter_phases)));
    o.emplace_back("calls_elsewhere", Value(static_cast<std::int64_t>(s.calls_elsewhere)));
    o.emplace_back("reason", Value(s.reason));
    return core::json::write(Value(std::move(o)));
}

}  // namespace jage::renderer
