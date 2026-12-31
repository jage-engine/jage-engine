// source: own, manual 15 "One copy for several renderers"
#include "shared_content.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <mutex>
#include <optional>

#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"

namespace jage::renderer {

namespace {
constexpr std::uint64_t kPoolAlign = 256;
std::uint64_t pool_align(std::uint64_t n) noexcept { return (n + kPoolAlign - 1) & ~(kPoolAlign - 1); }
// A free range back into its page's list, joined with its neighbours
void merge_free(std::vector<std::array<std::uint64_t, 2>>& free, std::uint64_t offset, std::uint64_t size) {
    auto it = std::lower_bound(free.begin(), free.end(), std::array<std::uint64_t, 2>{offset, 0});
    it = free.insert(it, {offset, size});
    if (std::next(it) != free.end() && (*it)[0] + (*it)[1] == (*std::next(it))[0]) { (*it)[1] += (*std::next(it))[1]; free.erase(std::next(it)); }
    if (it != free.begin() && (*std::prev(it))[0] + (*std::prev(it))[1] == (*it)[0]) { (*std::prev(it))[1] += (*it)[1]; free.erase(it); }
}
bool same_texture(const rhi::TextureDesc& a, const rhi::TextureDesc& b) noexcept {
    return a.type == b.type && a.width == b.width && a.height == b.height && a.depth == b.depth && a.mips == b.mips && a.layers == b.layers && a.samples == b.samples && a.format == b.format &&
           a.usage == b.usage && a.premultiplied == b.premultiplied;
}
}  // namespace

// ---- the geometry pool

GeometryPool::~GeometryPool() {
    for (const auto& [place, b] : blocks_) if (b.extra.valid()) device_.destroy(b.extra);
    for (const auto& [buffer, ticket] : dropped_) device_.destroy(buffer);
    for (Page& p : pages_) free_page(p);
}

void GeometryPool::free_page(Page& p) {
    if (!p.buffer.valid()) return;
    if (p.mapped != nullptr) device_.unmap(p.buffer);
    device_.destroy(p.buffer);
    p = Page{};
}

std::uint64_t GeometryPool::bytes() const noexcept { const std::lock_guard lock(mutex_); std::uint64_t n = 0; for (const Page& p : pages_) n += p.size; return n; }
std::uint64_t GeometryPool::used() const noexcept {
    const std::lock_guard lock(mutex_);
    std::uint64_t n = 0;
    for (const Page& p : pages_) { n += p.size; for (const auto& f : p.free) n -= f[1]; }
    for (const Retired& r : retired_) n -= r.size;
    return n;
}
const std::uint8_t* GeometryPool::mapped(std::uint32_t page) const noexcept { const std::lock_guard lock(mutex_); return page < pages_.size() ? pages_[page].mapped : nullptr; }
std::vector<rhi::BufferHandle> GeometryPool::pages() const {
    const std::lock_guard lock(mutex_);
    std::vector<rhi::BufferHandle> out;
    for (const Page& p : pages_) out.push_back(p.buffer);
    return out;
}

void GeometryPool::collect() {
    const std::lock_guard lock(mutex_);
    // a frame in flight may still read a released range, and a load given up may still be copied into it
    const std::uint64_t now = device_.frame_index(), wait = static_cast<std::uint64_t>(device_.frames_in_flight()) + 1;
    std::erase_if(retired_, [&](const Retired& r) {
        if (now < r.frame + wait || !r.ticket.ended()) return false;
        merge_free(pages_[r.page].free, r.offset, r.size);
        return true;
    });
    std::erase_if(dropped_, [&](const auto& d) { if (!d.second.ended()) return false; device_.destroy(d.first); return true; });
    bool kept[2] = {false, false};  // the first page of each index type stays, else each last level released makes it anew
    for (std::size_t p = 0; p < pages_.size(); ++p) {
        Page& pg = pages_[p];
        if (!pg.buffer.valid()) continue;
        if (bool& first = kept[pg.index_type == rhi::IndexType::UInt16 ? 0 : 1]; !first) { first = true; continue; }
        if (pg.free.size() != 1 || pg.free[0][0] != 0 || pg.free[0][1] != pg.size) continue;
        handles_[p].store({}, std::memory_order_release);
        free_page(pg);
    }
}

GeometryPool::Block* GeometryPool::block_of(const GpuLod& g) { const auto it = blocks_.find({g.page, g.vertex_offset}); return it != blocks_.end() ? &it->second : nullptr; }
rhi::BufferHandle GeometryPool::extra(const GpuLod& g) const { const std::lock_guard lock(mutex_); const Block* b = const_cast<GeometryPool*>(this)->block_of(g); return b != nullptr ? b->extra : rhi::BufferHandle{}; }
bool GeometryPool::keep_extra(const GpuLod& g, rhi::BufferHandle extra) {
    const std::lock_guard lock(mutex_);
    Block* b = block_of(g);
    if (b == nullptr || b->extra.valid()) return false;
    b->extra = extra;
    return true;
}
std::shared_ptr<const MeshGeometry> GeometryPool::geometry(const GpuLod& g) const { const std::lock_guard lock(mutex_); const Block* b = const_cast<GeometryPool*>(this)->block_of(g); return b != nullptr ? b->geometry.lock() : nullptr; }
void GeometryPool::keep_geometry(const GpuLod& g, const std::shared_ptr<const MeshGeometry>& geometry) { const std::lock_guard lock(mutex_); if (Block* b = block_of(g); b != nullptr) b->geometry = geometry; }

bool GeometryPool::fit(std::uint64_t size, rhi::IndexType type, Reserved& r) {
    for (std::uint32_t p = 0; p < pages_.size(); ++p) {
        if (!pages_[p].buffer.valid() || pages_[p].index_type != type) continue;
        Ranges& free = pages_[p].free;
        for (std::size_t f = 0; f < free.size(); ++f) {
            if (free[f][1] < size) continue;
            r.page = p;
            r.offset = free[f][0];
            r.buffer = pages_[p].buffer;
            r.mapped = pages_[p].mapped != nullptr ? pages_[p].mapped + r.offset : nullptr;
            free[f][0] += size; free[f][1] -= size;
            if (free[f][1] == 0) free.erase(free.begin() + static_cast<std::ptrdiff_t>(f));
            return true;
        }
    }
    return false;
}

GeometryPool::Page GeometryPool::make_page(std::uint64_t size, std::uint64_t least, rhi::IndexType type) {
    Page p;
    p.index_type = type;
    rhi::BufferDesc bd{size, rhi::BufferUsage::Vertex | rhi::BufferUsage::Index | rhi::BufferUsage::CopySource | rhi::BufferUsage::CopyDest, rhi::drawn_memory(device_), "geometry-pool"};
    rhi::MemoryKind memory = bd.memory;
    bd.may_fail = true;
    for (; memory == rhi::MemoryKind::Device && bd.size > least; bd.size /= 2)
        if ((p.buffer = device_.create_buffer(bd)).valid()) break;
    if (!p.buffer.valid()) p.buffer = rhi::create_drawn_buffer(device_, bd, {}, &memory);
    if (p.buffer.valid() && memory == rhi::MemoryKind::Upload && (p.mapped = static_cast<std::uint8_t*>(device_.map(p.buffer))) == nullptr) { device_.destroy(p.buffer); return {}; }
    p.size = bd.size;
    p.free.push_back({0, p.size});
    return p;
}

GeometryPool::Reserved GeometryPool::reserve(std::uint64_t vertex_bytes, std::uint64_t index_bytes, rhi::IndexType type, bool frame) {
    Reserved r;
    r.vertex_bytes = pool_align(vertex_bytes);
    r.size = r.vertex_bytes + pool_align(index_bytes);
    if (r.size == 0 || r.size > MeshStore::kPageBytes) return r;
    bool& making = making_[type == rhi::IndexType::UInt16 ? 0 : 1];
    std::optional<core::LoadWait> held;  // ends after the lock
    std::unique_lock lock(mutex_);
    while (!fit(r.size, type, r)) {
        if (making && !frame) {
            if (!held) held.emplace("a page of the geometry pool");
            made_.wait(lock, [&] { return !making; });
            continue;
        }
        std::uint64_t last = MeshStore::kFirstPageBytes / 2;
        for (const Page& pg : pages_) if (pg.buffer.valid() && pg.index_type == type) last = std::max(last, pg.size);
        const bool mine = !std::exchange(making, true);
        lock.unlock();
        const std::uint64_t least = std::bit_ceil(std::max(r.size, MeshStore::kFirstPageBytes));
        Page made = make_page(std::min(MeshStore::kPageBytes, std::max(least, std::bit_ceil(last * 2))), least, type);
        lock.lock();
        if (mine) { making = false; made_.notify_all(); }
        std::uint32_t at = 0;
        while (at < pages_.size() && pages_[at].buffer.valid()) ++at;
        if (!made.buffer.valid() || at >= kMaxPages) { free_page(made); return r; }
        if (at == pages_.size()) pages_.emplace_back();
        handles_[at].store(made.buffer, std::memory_order_release);
        pages_[at] = std::move(made);
    }
    return r;
}

void GeometryPool::publish_locked(const Reserved& r, const Content& content, GpuLod& g) {
    g.vertices = g.indices = r.buffer;
    g.owns_vertices = g.owns_indices = false;
    g.page = r.page;
    g.vertex_offset = r.offset;
    g.index_offset = r.offset + r.vertex_bytes;
    if (!shares_) return;
    blocks_[{g.page, g.vertex_offset}] = Block{content, g.index_offset, 1, {}, {}};
    by_content_[content.hash] = {g.page, g.vertex_offset};
}

bool GeometryPool::publish(const Reserved& r, const Content& content, GpuLod& g) {
    if (!r.valid() || r.ticket.state() != UploadState::Done) return false;
    const std::lock_guard lock(mutex_);
    publish_locked(r, content, g);
    return true;
}

void GeometryPool::give_back(const Reserved& r) {
    if (!r.valid()) return;
    const std::lock_guard lock(mutex_);
    retired_.push_back(Retired{r.page, r.offset, r.size, device_.frame_index(), r.ticket});
}

void GeometryPool::drop(rhi::BufferHandle buffer, const LoadUploads::Ticket& ticket) {
    if (!buffer.valid()) return;
    const std::lock_guard lock(mutex_);
    dropped_.emplace_back(buffer, ticket);
}

GeometryPool::Content GeometryPool::content_of(std::span<const std::uint8_t> vertices, std::span<const std::uint8_t> indices, std::span<const std::uint8_t> extra, rhi::IndexType type) noexcept {
    const std::uint64_t seed = vertices.size() * 2 + (type == rhi::IndexType::UInt16 ? 1 : 0);
    return Content{SharedContent::content_of(SharedContent::content_of(SharedContent::content_of(seed, vertices), indices), extra), {vertices.size(), indices.size(), extra.size()}};
}

bool GeometryPool::take_locked(const Content& content, GpuLod& g) {
    const auto it = by_content_.find(content.hash);
    if (it == by_content_.end()) return false;
    Block& b = blocks_.at(it->second);
    if (b.content != content) return false;
    ++b.holders;
    g.page = it->second.first;
    g.vertices = g.indices = pages_[g.page].buffer;
    g.owns_vertices = g.owns_indices = false;
    g.vertex_offset = it->second.second;
    g.index_offset = b.index_offset;
    return true;
}

bool GeometryPool::take(const Content& content, GpuLod& g) {
    if (!shares_) return false;
    const std::lock_guard lock(mutex_);
    return take_locked(content, g);
}

bool GeometryPool::place(std::span<const std::uint8_t> vertices, std::span<const std::uint8_t> indices, std::span<const std::uint8_t> extra, GpuLod& g) {
    collect();
    const Content content = shares_ ? content_of(vertices, indices, extra, g.index_type) : Content{};
    if (take(content, g)) return true;
    const Reserved r = reserve(vertices.size(), indices.size(), g.index_type, true);
    if (!r.valid()) return false;
    const auto write = [&](std::uint64_t at, std::span<const std::uint8_t> bytes) {
        if (r.mapped != nullptr && !bytes.empty()) std::memcpy(r.mapped + at, bytes.data(), bytes.size());
        return r.mapped != nullptr || bytes.empty() || device_.fill_buffer(r.buffer, r.offset + at, bytes);
    };
    if (!write(0, vertices) || !write(r.vertex_bytes, indices)) { give_back(r); return false; }
    const std::lock_guard lock(mutex_);
    publish_locked(r, content, g);  // the device's batch goes ahead of every submit, so no reader is before the copy
    return true;
}

void GeometryPool::release(GpuLod& g) {
    if (g.page == 0xFFFFFFFFu) return;
    const std::lock_guard lock(mutex_);
    bool last = true;
    if (Block* b = block_of(g); b != nullptr) {
        last = --b->holders == 0;
        if (last) {
            if (b->extra.valid()) device_.destroy(b->extra);
            if (const auto it = by_content_.find(b->content.hash); it != by_content_.end() && it->second == Place{g.page, g.vertex_offset}) by_content_.erase(it);
            blocks_.erase({g.page, g.vertex_offset});
        }
    }
    if (last) retired_.push_back(Retired{g.page, g.vertex_offset, (g.index_offset - g.vertex_offset) + pool_align(g.index_bytes()), device_.frame_index(), {}});
    g.page = 0xFFFFFFFFu;
    g.vertices = g.indices = {};
}

// ---- textures

std::shared_ptr<SharedContent> SharedContent::of(rhi::Device& device) {
    static std::mutex mutex;
    static std::vector<std::pair<const rhi::Device*, std::weak_ptr<SharedContent>>> all;
    const std::lock_guard lock(mutex);
    std::erase_if(all, [](const auto& e) { return e.second.expired(); });
    for (const auto& [d, content] : all) if (d == &device) if (auto live = content.lock()) return live;
    auto made = std::make_shared<SharedContent>(device);
    all.emplace_back(&device, made);
    return made;
}

SharedContent::~SharedContent() { for (const auto& [index, frame] : retired_) device_.bindless_unshare(index); }

std::uint64_t SharedContent::content_of(std::uint64_t seed, std::span<const std::uint8_t> bytes) noexcept { return core::xxh64(bytes.data(), bytes.size(), seed); }

void SharedContent::collect() {
    const std::uint64_t now = device_.frame_index(), wait = static_cast<std::uint64_t>(device_.frames_in_flight()) + 1;
    std::erase_if(retired_, [&](const auto& r) { if (now < r.second + wait) return false; device_.bindless_unshare(r.first); return true; });
}

std::uint32_t SharedContent::take(std::uint64_t content, const rhi::TextureDesc& desc, const void* holder, rhi::TextureHandle& t) {
    collect();
    const std::lock_guard lock(found_mutex_);
    const auto it = by_content_.find(content);
    if (it == by_content_.end()) return rhi::kInvalidBindless;
    Entry& e = entries_.at(it->second);
    if (!same_texture(e.desc, desc) || std::any_of(e.holders.begin(), e.holders.end(), [&](const auto& h) { return h.first == holder; })) return rhi::kInvalidBindless;
    const std::uint32_t index = device_.bindless_share(e.texture, desc.residency);
    if (index == rhi::kInvalidBindless) return index;
    e.holders.emplace_back(holder, index);
    if (device_.completed_value(rhi::QueueType::Graphics) < e.submit) device_.queue_wait(rhi::QueueType::Graphics, rhi::QueueType::Graphics, e.submit);
    t = e.texture;
    return index;
}

std::uint32_t SharedContent::keep(std::uint64_t content, const rhi::TextureDesc& desc, const void* holder, rhi::TextureHandle t, std::uint64_t submit) {
    collect();
    const std::lock_guard lock(found_mutex_);
    if (by_content_.contains(content)) return rhi::kInvalidBindless;
    // the texture's own index stays the texture's: each holder's can be bound to another texture without the others noticing
    const std::uint32_t index = device_.bindless_share(t, desc.residency);
    if (index == rhi::kInvalidBindless) return index;
    Entry e;
    e.content = content;
    e.texture = t;
    e.desc = desc;
    e.desc.name = {};
    e.submit = submit;
    e.holders.emplace_back(holder, index);
    entries_[id(t)] = std::move(e);
    by_content_[content] = id(t);
    return index;
}

void SharedContent::submitted(rhi::TextureHandle t, std::uint64_t submit) {
    const std::lock_guard lock(found_mutex_);
    if (const auto it = entries_.find(id(t)); it != entries_.end()) it->second.submit = submit;
}

bool SharedContent::holds(std::uint64_t content, const void* holder) const {
    const std::lock_guard lock(found_mutex_);
    const auto it = by_content_.find(content);
    if (it == by_content_.end()) return false;
    const auto& holders = entries_.at(it->second).holders;
    return std::none_of(holders.begin(), holders.end(), [holder](const auto& h) { return h.first == holder; });
}

bool SharedContent::make_private(rhi::TextureHandle t) {
    const std::lock_guard lock(found_mutex_);
    const auto it = entries_.find(id(t));
    if (it == entries_.end()) return true;
    if (it->second.holders.size() > 1) return false;
    if (std::exchange(it->second.found, false)) by_content_.erase(it->second.content);
    return true;
}

bool SharedContent::leave(rhi::TextureHandle t, const void* holder, bool moved) {
    collect();
    const std::lock_guard lock(found_mutex_);
    const auto it = entries_.find(id(t));
    if (it == entries_.end()) return true;
    Entry& e = it->second;
    std::erase_if(e.holders, [&](const auto& h) {
        if (h.first != holder) return false;
        if (!moved) retired_.emplace_back(h.second, device_.frame_index());
        return true;
    });
    if (!e.holders.empty()) return false;
    if (e.found) by_content_.erase(e.content);
    entries_.erase(it);
    return true;
}

}  // namespace jage::renderer
