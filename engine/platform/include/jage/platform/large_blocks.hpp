#pragma once
#include <cstddef>
#include <cstdint>

namespace jage::platform {

// Blocks that go back to the system when they are freed, which macOS' own allocator does not do (manual 04, "Large blocks").
inline constexpr std::size_t kLargeBlock = std::size_t{1} << 20;

// Null below kLargeBlock and where the process has no addresses left for them: use the heap. Aligned to kLargeBlock, not zeroed.
[[nodiscard]] void* take_large_block(std::size_t bytes) noexcept;
// False for a pointer that is none of these. Unmaps nothing on the caller's thread.
[[nodiscard]] bool give_large_block(void* block) noexcept;

struct LargeBlocks {
    std::uint64_t live_bytes = 0, waiting_bytes = 0;  // waiting: freed within the last second and still mapped, for the next block that fits
    std::uint64_t taken = 0, reused = 0;              // blocks since the start
};
[[nodiscard]] LargeBlocks large_blocks() noexcept;

}  // namespace jage::platform
