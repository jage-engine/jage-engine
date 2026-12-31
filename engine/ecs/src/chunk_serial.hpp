#pragma once
// Internal to engine/ecs: the process-wide chunk allocation serial (ChunkView::chunk_serial).
#include <cstdint>

namespace jage::ecs::detail {
[[nodiscard]] std::uint64_t next_chunk_serial() noexcept;
}  // namespace jage::ecs::detail
