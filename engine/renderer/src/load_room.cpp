// source: own, manual 15 "What loading holds"
#include "jage/renderer/load_room.hpp"

#include <algorithm>

#include "jage/platform/application.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::renderer {
LoadRoom::Free free_beside(const rhi::Device& device) {
    return [&device]() -> std::optional<std::uint64_t> {
        const std::optional<std::uint64_t> system = platform::free_memory_bytes(), card = device.free_upload_memory();
        return system && card ? std::optional(std::min(*system, *card)) : system ? system : card;
    };
}
}  // namespace jage::renderer
