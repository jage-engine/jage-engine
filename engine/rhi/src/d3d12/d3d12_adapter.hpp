// Which DXGI adapter the D3D12 backend counts as a software rasteriser.
#pragma once

#include <cstdint>

namespace jage::rhi {

// The adapter DXGI flags as software, or the Microsoft Basic Render Driver by its ids (vendor 0x1414, device 0x8C) however it is enumerated.
[[nodiscard]] bool d3d12_software_adapter(std::uint32_t flags, std::uint32_t vendor_id, std::uint32_t device_id) noexcept;

}  // namespace jage::rhi
