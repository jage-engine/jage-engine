// The most a gust front bends a plant, for what must hold it or its shadow: the bend of the vertex shader at its greatest (manual 48).
#pragma once
#include <algorithm>
#include <cmath>

#include "jage/renderer/environment.hpp"
#include "jage/vegetation/vegetation.hpp"
#include "jage/weather/gust_bounds.hpp"

namespace jage::vegetation {

// The angle of the tallest plant's top in rad, along the wind and back against it, and its change in rad/s; the tip's way is at most half
// the height times it.
struct FrontBend {
    float angle = 0, back = 0, rate = 0;
};
[[nodiscard]] inline FrontBend front_bend(const VegetationPlant& p, float gust_share, const weather::GustField& gusts, float exposure) {
    FrontBend out;
    if (!gusts.active || !(p.wind > 0)) return out;
    const float period = 0.85f * (p.sway_period > 0 ? p.sway_period : 0.9f * std::sqrt(std::max(p.max_height, 0.01f)));
    const weather::GustBounds most = weather::gust_bounds(gusts, {period, 0.15f}, exposure);
    const float pull = 0.032f * p.wind * std::min(static_cast<float>(gusts.speed), 20.0f), own = 0.6f * (1.0f - gust_share), turn = own * 6.2831853f * 1.39f / period;
    const float full = pull * (most.speed * most.speed * most.speed + own * most.speed);
    out.angle = full / std::sqrt(1.0f + 0.45f * full * full);
    out.back = pull * 0.385f * own * std::sqrt(own);
    for (int i = 0; i <= 16; ++i) {
        const float g = most.speed * static_cast<float>(i) / 16.0f, least = pull * std::max(g * g * g - own * g, 0.0f), soft = 1.0f + 0.45f * least * least;
        out.rate = std::max(out.rate, pull * ((3.0f * g * g + own) * most.rate + turn * g) / (soft * std::sqrt(soft)));
    }
    return out;
}
// The greatest exposure of the frame's ground
[[nodiscard]] inline float open_most(const renderer::FrameOverride::GustGround& ground) noexcept {
    return ground.present ? std::max(1.0f, static_cast<float>(*std::max_element(std::begin(ground.exposure), std::end(ground.exposure))) / 170.0f) : 1.0f;
}

}  // namespace jage::vegetation
