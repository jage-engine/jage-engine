#pragma once
#include <cstdint>

namespace jage::player {

// Whether a frame of the player draws, and where its size comes from (manual 26, "Frame size").
enum class FrameSize : std::uint8_t {
    Skip,       // minimised, or no size and nothing to learn it from: no frame
    Known,      // the window's or the offscreen target's size
    FromImage,  // no size yet: the swapchain's image has the surface's (Vulkan), and the frame follows it
};

// `window`: a window the frame presents into itself (not under the splash); `image_sized`: its swapchain's images take the surface's size.
[[nodiscard]] constexpr FrameSize frame_size(bool minimized, std::uint32_t width, std::uint32_t height, bool window, bool image_sized) noexcept {
    if (minimized) return FrameSize::Skip;
    if (width != 0 && height != 0) return FrameSize::Known;
    return window && image_sized ? FrameSize::FromImage : FrameSize::Skip;
}

}  // namespace jage::player
