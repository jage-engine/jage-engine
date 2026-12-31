// A renderer's background threads at rest: what its frames asked for is made and taken.
#pragma once

#include <cstdint>
#include <utility>

#include "jage/renderer/renderer.hpp"
#include "jage/test/timing.hpp"

namespace jage::water::tests {
// Draws until a frame asked for nothing, nothing is in the making and the water's first surface is there; false when a frame failed or the time ran out.
[[nodiscard]] bool draws_until_rest(renderer::Renderer& renderer, const auto& draw) {
    std::uint64_t asked = ~std::uint64_t{0};
    for (const test::HangDeadline limit(120.0); limit.open();) {
        if (!draw()) return false;
        (void)renderer.step_threaded_pipelines();
        const std::uint64_t now = renderer.threaded_jobs_asked();
        if (std::exchange(asked, now) == now && renderer.threaded_jobs_unfinished() == 0 && !renderer.plain_water_comes()) return true;
    }
    return false;
}
}  // namespace jage::water::tests
