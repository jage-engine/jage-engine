#pragma once
// Ranges of one device memory block: the sub-allocation of the Vulkan device's own allocator (manual 08, "Vulkan memory").
#include <cstdint>
#include <map>
#include <vector>

namespace jage::rhi {

class BlockAllocator {
public:
    static constexpr std::uint64_t kNoRange = ~std::uint64_t{0};
    explicit BlockAllocator(std::uint64_t size = 0) { reset(size); }
    void reset(std::uint64_t size);
    // The lowest offset with `alignment` (a power of two) where `size` bytes fit; kNoRange when none does or size is 0.
    [[nodiscard]] std::uint64_t allocate(std::uint64_t size, std::uint64_t alignment);
    // Returns a range `allocate` gave; freed neighbours merge. False for an offset that names no live range.
    bool free(std::uint64_t offset);
    [[nodiscard]] std::uint64_t size() const noexcept { return size_; }
    [[nodiscard]] std::uint64_t used() const noexcept { return used_; }
    [[nodiscard]] std::size_t live_ranges() const noexcept { return live_.size(); }
    [[nodiscard]] std::size_t free_ranges() const noexcept { return free_.size(); }
    [[nodiscard]] std::uint64_t largest_free() const noexcept;

private:
    struct Range { std::uint64_t offset, size; };
    std::uint64_t size_ = 0, used_ = 0;
    std::vector<Range> free_;                       // sorted by offset, never two that touch
    std::map<std::uint64_t, std::uint64_t> live_;   // offset to size
};

}  // namespace jage::rhi
