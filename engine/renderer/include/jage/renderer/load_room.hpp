#pragma once
// The loading of the renderer under one answer (jobs/load_room.hpp): what the system and the device say is free.
#include "jage/jobs/load_room.hpp"

namespace jage::rhi { class Device; }

namespace jage::renderer {
using jobs::LoadRoom;
using jobs::RoomedWork;
using jobs::run_in_room;
// The smaller word of the system and the device; the system's alone where the device gives none. The device outlives what asks.
[[nodiscard]] LoadRoom::Free free_beside(const rhi::Device& device);
}  // namespace jage::renderer
