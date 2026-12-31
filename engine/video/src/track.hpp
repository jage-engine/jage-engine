#pragma once
#include "jage/video/video.hpp"
#include <cstddef>

namespace jage::video {
// The colour matrix a track names for its Y'CbCr pictures.
enum class Matrix : std::uint8_t { Unnamed, Bt709, Other };
// A track that names none follows its height: BT.709 from 720 lines on, BT.601 below.
[[nodiscard]] constexpr bool bt709(Matrix named, std::uint32_t height) noexcept { return named == Matrix::Bt709 || (named == Matrix::Unnamed && height >= 720); }

// An 8 bit 4:2:0 picture of limited range. A row is bytes from line to line, a step bytes from sample to sample.
struct Planes {
    const std::uint8_t* y = nullptr;
    const std::uint8_t* u = nullptr;
    const std::uint8_t* v = nullptr;
    std::ptrdiff_t y_row = 0, u_row = 0, v_row = 0;
    std::ptrdiff_t y_step = 1, u_step = 1, v_step = 1;
};
void to_rgba(const Planes& planes, std::uint32_t width, std::uint32_t height, bool hd, std::vector<std::uint8_t>& rgba);

// Room for `count` interleaved samples heard from `seconds` on, with silence before them; null past the longest movie.
// The first ones start exactly there. Later ones follow the samples before them unless they leave a gap of 0.1 s, more than a codec's priming.
[[nodiscard]] float* place_sound(jage::assets::AudioClip& pcm, double seconds, std::size_t count);
}  // namespace jage::video
