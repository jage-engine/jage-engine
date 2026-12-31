#include "block_allocator.hpp"

#include <algorithm>

namespace jage::rhi {

void BlockAllocator::reset(std::uint64_t size) {
    size_ = size;
    used_ = 0;
    free_.clear();
    live_.clear();
    if (size > 0) free_.push_back(Range{0, size});
}

std::uint64_t BlockAllocator::allocate(std::uint64_t size, std::uint64_t alignment) {
    if (size == 0 || alignment == 0 || (alignment & (alignment - 1)) != 0) return kNoRange;
    for (std::size_t i = 0; i < free_.size(); ++i) {
        const Range r = free_[i];
        const std::uint64_t at = (r.offset + alignment - 1) & ~(alignment - 1);
        if (at < r.offset || at - r.offset > r.size || r.size - (at - r.offset) < size) continue;
        const std::uint64_t end = at + size, r_end = r.offset + r.size;
        free_.erase(free_.begin() + static_cast<std::ptrdiff_t>(i));
        std::size_t insert = i;
        if (at > r.offset) free_.insert(free_.begin() + static_cast<std::ptrdiff_t>(insert++), Range{r.offset, at - r.offset});
        if (r_end > end) free_.insert(free_.begin() + static_cast<std::ptrdiff_t>(insert), Range{end, r_end - end});
        live_.emplace(at, size);
        used_ += size;
        return at;
    }
    return kNoRange;
}

bool BlockAllocator::free(std::uint64_t offset) {
    const auto it = live_.find(offset);
    if (it == live_.end()) return false;
    Range r{offset, it->second};
    used_ -= r.size;
    live_.erase(it);
    auto pos = std::lower_bound(free_.begin(), free_.end(), r.offset, [](const Range& a, std::uint64_t o) { return a.offset < o; });
    if (pos != free_.end() && r.offset + r.size == pos->offset) { r.size += pos->size; pos = free_.erase(pos); }
    if (pos != free_.begin()) {
        Range& prev = *(pos - 1);
        if (prev.offset + prev.size == r.offset) { prev.size += r.size; return true; }
    }
    free_.insert(pos, r);
    return true;
}

std::uint64_t BlockAllocator::largest_free() const noexcept {
    std::uint64_t best = 0;
    for (const Range& r : free_) best = std::max(best, r.size);
    return best;
}

}  // namespace jage::rhi
