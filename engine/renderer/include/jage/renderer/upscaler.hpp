#pragma once
// Temporal upscalers behind one interface (manual 15, "Upscalers").
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace jage::rhi {
struct Capabilities;
}

namespace jage::renderer {

enum class UpscalerBackend : std::uint8_t { None, Fsr, Xess };
enum class UpscalerMode : std::uint8_t { NativeAa, Quality, Balanced, Performance, UltraPerformance };

// The smallest render scale an upscaler mode sets (ultra performance, 1 / 3).
inline constexpr float kUpscalerScaleMin = 1.0f / 3.0f;

// Display size over render size for a backend's mode, from each vendor's table; 1 for none.
[[nodiscard]] float upscaler_ratio(UpscalerBackend backend, UpscalerMode mode) noexcept;
// The render scale the mode sets: 1 over the ratio.
[[nodiscard]] float upscaler_scale(UpscalerBackend backend, UpscalerMode mode) noexcept;
// The render size of a display size under a backend's mode, each side rounded, at least 1.
[[nodiscard]] std::uint32_t upscaler_render_side(std::uint32_t display, UpscalerBackend backend, UpscalerMode mode) noexcept;
// XeSS uses log2(render / display). FSR subtracts one more level.
[[nodiscard]] float upscaler_mip_bias(UpscalerBackend backend, std::uint32_t render_width, std::uint32_t display_width) noexcept;
// FSR rounds 8 * ratio squared down and XeSS rounds it up.
[[nodiscard]] std::uint32_t upscaler_jitter_phases(UpscalerBackend backend, std::uint32_t render_width, std::uint32_t display_width) noexcept;

[[nodiscard]] std::string_view upscaler_name(UpscalerBackend backend) noexcept;   // "none", "fsr", "xess"
[[nodiscard]] std::string_view upscaler_mode_name(UpscalerMode mode) noexcept;    // "native_aa", "quality", ...
[[nodiscard]] std::optional<UpscalerBackend> parse_upscaler(std::string_view name) noexcept;
[[nodiscard]] std::optional<UpscalerMode> parse_upscaler_mode(std::string_view name) noexcept;
inline constexpr std::string_view kUpscalerStates = "none|fsr|xess";
inline constexpr std::string_view kUpscalerModeStates = "ultra_performance|performance|balanced|quality|native_aa";

// An empty reason means the backend can run.
[[nodiscard]] std::string upscaler_refusal(const rhi::Capabilities& caps, UpscalerBackend backend);
// The backend that runs for a request: xess, then fsr, then none, each refusal kept in `reason`.
[[nodiscard]] UpscalerBackend resolve_upscaler(const rhi::Capabilities& caps, UpscalerBackend requested, std::string& reason);

// What the frame camera's last frame ran (manual 15, "Upscalers").
struct UpscalerStatus {
    UpscalerBackend requested = UpscalerBackend::None, active = UpscalerBackend::None;
    UpscalerMode mode = UpscalerMode::Quality;
    float ratio = 1;
    std::uint32_t render_width = 0, render_height = 0, display_width = 0, display_height = 0;
    std::uint32_t resets = 0;   // history resets of the active backend
    std::uint32_t jitter_phases = 0;  // the jitter sequence's length the backend was given
    bool reset = false;         // the last frame read no history
    std::uint64_t bytes = 0;    // the backend's own textures and buffers
    std::uint32_t calls_elsewhere = 0;  // XeSS: frames recorded on a thread other than the one that created its context
    std::string reason;         // why the active backend is not the requested one, empty when it is
    bool reference_scale = false;
    bool preparing = false;    // another draw can pick up the pending pipelines
};

// The JSON line of `jage render upscaler` and its MCP twin.
[[nodiscard]] std::string upscaler_status_json(const UpscalerStatus& status);

}  // namespace jage::renderer
