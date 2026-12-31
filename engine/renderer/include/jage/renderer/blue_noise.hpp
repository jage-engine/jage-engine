#pragma once
#include <cstdint>
#include <vector>

namespace jage::renderer {

// A tileable blue noise of size x size (void and cluster, Gaussian energy sigma 1.9), values 0..255, deterministic.
[[nodiscard]] std::vector<std::uint8_t> blue_noise(std::uint32_t size);

}  // namespace jage::renderer
