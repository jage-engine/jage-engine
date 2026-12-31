#include "jage/rhi/staging_pages.hpp"

#include <algorithm>

namespace jage::rhi {

namespace {
constexpr std::uint64_t aligned(std::uint64_t n) noexcept { return (n + StagingPages::kPageAlign - 1) & ~(StagingPages::kPageAlign - 1); }
}  // namespace

std::uint64_t StagingPages::next(std::uint64_t size) const { return aligned(std::max(size, held_)); }

std::uint64_t StagingPages::next_page(std::uint64_t size) const {
    const std::lock_guard lock(mutex_);
    return next(size);
}

StagingPages::Range StagingPages::take(Device& device, std::uint64_t size, std::string_view name, std::uint64_t grow) {
    const std::lock_guard lock(mutex_);
    const std::uint64_t now = device.frame_index();
    std::size_t at = pages_.size();
    for (std::size_t i = 0; i < pages_.size(); ++i) {
        Page& p = *pages_[i];
        if (p.users.load(std::memory_order_acquire) == 0) p.used = 0;
        if (at == pages_.size() && p.used + size <= p.size) at = i;
    }
    if (at == pages_.size()) {
        if (grow == kNone) return {};
        const std::uint64_t bytes = grow == kAuto ? next(size) : aligned(std::max(size, grow));
        const BufferHandle b = device.create_buffer({bytes, BufferUsage::CopySource, MemoryKind::Upload, name});
        auto* mapped = b.valid() ? static_cast<std::uint8_t*>(device.map(b)) : nullptr;
        if (mapped == nullptr) { if (b.valid()) device.destroy(b); return {}; }
        auto p = std::make_unique<Page>();
        p->buffer = b; p->mapped = mapped; p->size = bytes; p->first = now;
        held_ += bytes;
        pages_.push_back(std::move(p));
    }
    Page& p = *pages_[at];
    Range r;
    r.buffer = p.buffer;
    r.offset = p.used;
    r.to = p.mapped + p.used;
    p.users.fetch_add(1, std::memory_order_relaxed);
    r.lease = std::shared_ptr<void>(&p, [](void* page) { static_cast<Page*>(page)->users.fetch_sub(1, std::memory_order_release); });
    p.used += aligned(size);
    p.last = now;
    return r;
}

void StagingPages::trim(Device& device) {
    const std::lock_guard lock(mutex_);
    const std::uint64_t now = device.frame_index();
    std::erase_if(pages_, [&](const std::unique_ptr<Page>& p) {
        if (p->users.load(std::memory_order_acquire) != 0) { p->last = now; return false; }
        if (now - p->last <= p->last - p->first) return false;
        held_ -= p->size;
        device.destroy(p->buffer);
        return true;
    });
}

void StagingPages::drop_idle(Device& device) {
    const std::lock_guard lock(mutex_);
    std::erase_if(pages_, [&](const std::unique_ptr<Page>& p) {
        if (p->users.load(std::memory_order_acquire) != 0) return false;
        held_ -= p->size;
        device.destroy(p->buffer);
        return true;
    });
}

void StagingPages::clear(Device& device) {
    const std::lock_guard lock(mutex_);
    for (const std::unique_ptr<Page>& p : pages_) device.destroy(p->buffer);
    pages_.clear();
    held_ = 0;
}

std::uint64_t StagingPages::bytes() const {
    const std::lock_guard lock(mutex_);
    return held_;
}

}  // namespace jage::rhi
