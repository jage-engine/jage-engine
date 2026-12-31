// Upscaler measurements on the temporal anti-aliasing scenes.
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/upscaler.hpp"

namespace jage::renderer {

struct UpscalerRun {
    AaSceneKind kind = AaSceneKind::Still;
    UpscalerBackend backend = UpscalerBackend::Fsr;
    UpscalerMode mode = UpscalerMode::Quality;
    std::uint32_t width = 320, height = 180;  // the display size
    std::uint32_t frames = 64;
    std::uint32_t cut = 0;  // a camera cut before this frame, 0 for none
    float scale = 0;        // FSR only, zero uses the mode
    float sharpness = 0;    // aa_sharpness: FSR's RCAS strength, 0 records no RCAS pass
};

// Last frame against 16 samples at display size. A missing measurement is -1.
struct UpscalerMeasure {
    UpscalerStatus status;                     // after the last frame
    double e = -1;                             // the upscaler's frame
    double e_bicubic = -1;                     // the bicubic upscale at the same render size, no anti-aliasing
    double e_native = -1;                      // the display size, no anti-aliasing
    double mssim = -1, mssim_bicubic = -1;     // mean SSIM of the luma against the ground truth
    std::vector<float> frame, bicubic, native;         // linear RGBA floats at the display size
    std::vector<double> truth;                 // levels, three a pixel
    std::vector<std::uint32_t> reset_frames;   // the frames whose upscaler read no history
};
[[nodiscard]] bool measure_upscaler_scene(rhi::Device& device, const UpscalerRun& run, UpscalerMeasure& out, std::string& error);

// upscaler-fsr.rgba or upscaler-xess.rgba with the device backend's suffix before the extension.
[[nodiscard]] std::string upscaler_reference_name(UpscalerBackend backend, rhi::Backend device_backend);

// `jage render upscaler`: the device's chain and mode table, and with --scene a measured run.
int cmd_render_upscaler(std::span<const std::string_view> args);
// The test-scene probe renderer/upscaler.
[[nodiscard]] bool probe_upscaler();

}  // namespace jage::renderer
