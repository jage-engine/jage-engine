// The skip of a case whose feature the device refuses (manual 15, "Features a device refuses").
#pragma once

#include <cstdio>
#include <string>
#include <string_view>

#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::renderer::refusal_test {

// The renderer's refusal line for `key` with ": skipped", and true, where the device refuses the feature the case needs.
inline bool skips(const rhi::Device& dev, std::string_view key) {
    const std::string why = feature_refusal(dev.capabilities(), key);
    if (!why.empty()) std::printf("    %s: skipped\n", why.c_str());
    return !why.empty();
}

}  // namespace jage::renderer::refusal_test
