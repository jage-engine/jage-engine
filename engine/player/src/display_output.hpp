#pragma once
#include "options.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::player::detail {
struct CaptureTarget {
    bool allocation_failed = false;

    static bool needed(const PictureAsk& ask) noexcept {
        return ask.capture || ask.script_capture || ask.screenshot_frame || ask.photo;
    }

    bool report_failure(bool allocated) noexcept {
        const bool report = !allocated && !allocation_failed;
        allocation_failed = !allocated;
        return report;
    }
};

struct DisplayOutput {
    static bool use_sdr(const PictureAsk& ask, bool recording) noexcept {
        return needs_picture(ask) || recording || ask.clip_active;
    }

    rhi::OutputMode requested = rhi::OutputMode::SDR;
    rhi::OutputMode opening_choice = rhi::OutputMode::SDR;
    rhi::SwapchainOutput current{};

    void opened(rhi::Device& device, rhi::SwapchainHandle chain, rhi::OutputMode mode) {
        requested = mode;
        current = device.swapchain_output(chain);
        opening_choice = current.display.choose(mode);
    }

    bool needs_reopen(rhi::Device& device, rhi::SwapchainHandle chain, rhi::OutputMode mode) const {
        if (requested != mode) return true;
        if (mode == rhi::OutputMode::SDR) return false;
        return device.swapchain_output(chain).display.choose(mode) != opening_choice;
    }

    void acquired(rhi::Device& device, rhi::SwapchainHandle chain) {
        if (requested == rhi::OutputMode::SDR) return;
        const auto now = device.swapchain_output(chain);
        current.active = now.active;
        current.display.min_nits = now.display.min_nits;
        current.display.max_nits = now.display.max_nits;
        current.display.full_frame_nits = now.display.full_frame_nits;
        current.display.headroom = now.display.headroom;
    }
};

struct AnnotationOutput {
    rhi::Format& format;
    float& headroom;
    rhi::Format saved_format;
    float saved_headroom;

    AnnotationOutput(rhi::Format& target, float& room)
        : format(target), headroom(room), saved_format(target), saved_headroom(room) {
        format = rhi::Format::BGRA8Unorm;
        headroom = 1.0f;
    }
    AnnotationOutput(const AnnotationOutput&) = delete;
    AnnotationOutput& operator=(const AnnotationOutput&) = delete;
    ~AnnotationOutput() {
        format = saved_format;
        headroom = saved_headroom;
    }
};
}  // namespace jage::player::detail
