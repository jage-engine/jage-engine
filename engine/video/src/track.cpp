#include "track.hpp"
#include "jage/core/saturate.hpp"
#include <algorithm>
#include <cmath>

namespace jage::video {
namespace {
std::uint8_t level(int value) { return static_cast<std::uint8_t>(std::clamp((value + 128) >> 8, 0, 255)); }
}
void to_rgba(const Planes& p, std::uint32_t width, std::uint32_t height, bool hd, std::vector<std::uint8_t>& rgba) {
    rgba.resize(std::size_t{width} * height * 4);
    auto* out = rgba.data();
    const int red = hd ? 459 : 409, green_u = hd ? 55 : 100, green_v = hd ? 136 : 208, blue = hd ? 541 : 516;
    for (std::ptrdiff_t j = 0; j < static_cast<std::ptrdiff_t>(height); ++j) {
        const auto* luma = p.y + p.y_row * j;
        const auto* u = p.u + p.u_row * (j / 2);
        const auto* v = p.v + p.v_row * (j / 2);
        for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(width); ++i) {
            const int c = 298 * (luma[i * p.y_step] - 16), d = u[i / 2 * p.u_step] - 128, e = v[i / 2 * p.v_step] - 128;
            *out++ = level(c + red * e);
            *out++ = level(c - green_u * d - green_v * e);
            *out++ = level(c + blue * d);
            *out++ = 255;
        }
    }
}
float* place_sound(jage::assets::AudioClip& pcm, double seconds, std::size_t count) {
    constexpr std::size_t kMost = std::size_t{601} * 96000 * 2;
    if (!std::isfinite(seconds) || seconds > 601 || pcm.channels == 0 || count > kMost) return nullptr;
    const auto at = jage::core::saturate_cast<std::size_t>(std::round(std::max(0.0, seconds) * pcm.sample_rate)) * pcm.channels;
    const std::size_t end = pcm.samples.size(), gap = pcm.sample_rate / 10 * std::size_t{pcm.channels};
    const std::size_t start = end == 0 || at > end + gap ? at : end;
    if (start > kMost - count) return nullptr;
    pcm.samples.resize(start + count);
    return pcm.samples.data() + start;
}
}  // namespace jage::video
