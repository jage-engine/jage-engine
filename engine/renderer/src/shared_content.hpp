// source: own, manual 15 "One copy for several renderers"
#pragma once
// What several renderers of one device hold together: geometry blocks and immutable textures by content (manual 15, "One copy for several renderers").
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <unordered_map>
#include <mutex>
#include <utility>
#include <vector>

#include "jage/renderer/gpu.hpp"
#include "jage/renderer/load_uploads.hpp"

namespace jage::renderer {

// The pages the mesh stores place their levels in (manual 15, "Geometry pool"). Every call from any thread, but place, publish and collect: the frame's.
class GeometryPool {
public:
    static constexpr std::uint32_t kMaxPages = 1024;
    // `shares`: a level whose bytes a block already holds takes that block.
    GeometryPool(rhi::Device& device, bool shares) : device_(device), shares_(shares) {}
    ~GeometryPool();
    GeometryPool(const GeometryPool&) = delete;
    GeometryPool& operator=(const GeometryPool&) = delete;

    using Content = PoolContent;
    using Reserved = PoolBlock;
    [[nodiscard]] bool shares() const noexcept { return shares_; }
    [[nodiscard]] static Content content_of(std::span<const std::uint8_t> vertices, std::span<const std::uint8_t> indices, std::span<const std::uint8_t> extra, rhi::IndexType type) noexcept;
    // One more holder of the published block with that content; false when there is none.
    [[nodiscard]] bool take(const Content& content, GpuLod& g);

    // A level's vertices and indices in one block, filled through the device's own batch: the block that holds its bytes already, or a new one.
    [[nodiscard]] bool place(std::span<const std::uint8_t> vertices, std::span<const std::uint8_t> indices, std::span<const std::uint8_t> extra, GpuLod& g);

    // The same in steps. A reserved block is the caller's alone until publish or give_back, and neither goes before `ticket` ended.
    // First fit over the pages in order, a new page when none has room: made outside the lock, by one loader at a time. `frame`: waits for no loader's page.
    [[nodiscard]] Reserved reserve(std::uint64_t vertex_bytes, std::uint64_t index_bytes, rhi::IndexType type, bool frame = false);
    [[nodiscard]] bool publish(const Reserved& r, const Content& content, GpuLod& g);  // false while the copy is on its way or when it failed
    void give_back(const Reserved& r);                                                  // a block no level took
    void drop(rhi::BufferHandle buffer, const LoadUploads::Ticket& ticket);             // a buffer of its own a given up load made
    void release(GpuLod& g);
    void collect();  // once a frame: blocks whose copy ended and whose frames in flight are over return, empty pages past the first of each index type go

    // What goes with a shared block beside its bytes: the second vertex stream it then owns, and the CPU copy the clipmap reads.
    [[nodiscard]] rhi::BufferHandle extra(const GpuLod& g) const;
    [[nodiscard]] bool keep_extra(const GpuLod& g, rhi::BufferHandle extra);
    [[nodiscard]] std::shared_ptr<const MeshGeometry> geometry(const GpuLod& g) const;
    void keep_geometry(const GpuLod& g, const std::shared_ptr<const MeshGeometry>& geometry);
    [[nodiscard]] rhi::BufferHandle page(std::uint32_t index) const noexcept { return index < kMaxPages ? handles_[index].load(std::memory_order_acquire) : rhi::BufferHandle{}; }  // no lock: the recording's
    [[nodiscard]] std::vector<rhi::BufferHandle> pages() const;
    [[nodiscard]] const std::uint8_t* mapped(std::uint32_t page) const noexcept;  // null for a page in the device's memory
    [[nodiscard]] std::uint64_t bytes() const noexcept;
    [[nodiscard]] std::uint64_t used() const noexcept;

private:
    using Ranges = std::vector<std::array<std::uint64_t, 2>>;
    struct Page { rhi::BufferHandle buffer; std::uint64_t size = 0; std::uint8_t* mapped = nullptr; rhi::IndexType index_type = rhi::IndexType::UInt32; Ranges free; };  // free: offset, size, in order
    struct Retired { std::uint32_t page = 0; std::uint64_t offset = 0, size = 0, frame = 0; LoadUploads::Ticket ticket; };
    using Place = std::pair<std::uint32_t, std::uint64_t>;  // page, offset
    struct Block {
        Content content;
        std::uint64_t index_offset = 0;
        std::uint32_t holders = 0;
        rhi::BufferHandle extra;
        std::weak_ptr<const MeshGeometry> geometry;
    };
    // under mutex_
    [[nodiscard]] Block* block_of(const GpuLod& g);
    [[nodiscard]] bool take_locked(const Content& content, GpuLod& g);
    void publish_locked(const Reserved& r, const Content& content, GpuLod& g);
    [[nodiscard]] bool fit(std::uint64_t size, rhi::IndexType type, Reserved& r);
    [[nodiscard]] Page make_page(std::uint64_t size, std::uint64_t least, rhi::IndexType type);  // outside it: a smaller one, then one in mapped memory, when the device's is full
    void free_page(Page& p);

    rhi::Device& device_;
    const bool shares_;
    mutable std::mutex mutex_;
    std::condition_variable made_;
    bool making_[2] = {false, false};  // a loader makes a page of 16-bit, of 32-bit indices
    std::vector<Page> pages_;
    std::vector<Retired> retired_;
    std::vector<std::pair<rhi::BufferHandle, LoadUploads::Ticket>> dropped_;
    std::map<Place, Block> blocks_;  // shares_ only
    std::unordered_map<std::uint64_t, Place> by_content_;
    std::array<std::atomic<rhi::BufferHandle>, kMaxPages> handles_{};
};

// One per device while a renderer shares (Renderer::share_content), used by the frame's thread; `holds` on any.
class SharedContent {
public:
    [[nodiscard]] static std::shared_ptr<SharedContent> of(rhi::Device& device);
    explicit SharedContent(rhi::Device& device) : pool(std::make_shared<GeometryPool>(device, true)), device_(device) {}
    ~SharedContent();
    SharedContent(const SharedContent&) = delete;
    SharedContent& operator=(const SharedContent&) = delete;

    [[nodiscard]] static std::uint64_t content_of(std::uint64_t seed, std::span<const std::uint8_t> bytes) noexcept;
    // Whether `holder` can take it: another renderer holds that content, this one has it under no other key.
    [[nodiscard]] bool holds(std::uint64_t content, const void* holder) const;
    // An index of its own for `holder` onto the texture of that content; kInvalidBindless when there is none or the holder has it already.
    [[nodiscard]] std::uint32_t take(std::uint64_t content, const rhi::TextureDesc& desc, const void* holder, rhi::TextureHandle& t);
    // A new texture, its copies submitted under `submit` and ending shader readable, from now on found by its content; the maker's index, kInvalidBindless when the device gives none.
    [[nodiscard]] std::uint32_t keep(std::uint64_t content, const rhi::TextureDesc& desc, const void* holder, rhi::TextureHandle t, std::uint64_t submit);
    void submitted(rhi::TextureHandle t, std::uint64_t submit);  // of one kept before the list was submitted that makes it readable
    // The holder is about to write into it: true when nobody else holds it, and it is no longer found by its content.
    [[nodiscard]] bool make_private(rhi::TextureHandle t);
    // The holder lets go; `moved`: its index was bound to another texture. True when the caller destroys the texture: it was the last, or it is none of these.
    [[nodiscard]] bool leave(rhi::TextureHandle t, const void* holder, bool moved = false);

    const std::shared_ptr<GeometryPool> pool;
private:
    struct Entry {
        std::uint64_t content = 0;
        rhi::TextureHandle texture;
        rhi::TextureDesc desc;
        bool found = true;  // by its content
        std::uint64_t submit = 0;  // the graphics queue's value of its copies
        std::vector<std::pair<const void*, std::uint32_t>> holders;  // and the index each reads it under
    };
    [[nodiscard]] static std::uint64_t id(rhi::TextureHandle t) noexcept { return static_cast<std::uint64_t>(t.generation) << 32 | t.index; }
    void collect();
    rhi::Device& device_;
    std::unordered_map<std::uint64_t, Entry> entries_;             // by handle; the frame's thread writes both maps, under
    std::unordered_map<std::uint64_t, std::uint64_t> by_content_;  // the entry's key
    mutable std::mutex found_mutex_;
    std::vector<std::pair<std::uint32_t, std::uint64_t>> retired_;  // indices a frame in flight may read, and the frame they were left in
};

}  // namespace jage::renderer
