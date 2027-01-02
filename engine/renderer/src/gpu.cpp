// source: unity2026-queues, own, manual 15 "GPU stores"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/tool_textures.hpp"
#include "texture_texel.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/derived_textures.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/runtime_material.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <utility>
#include <string>

#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/vertex_layout.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/rhi/gles.hpp"
#include "material_slots.hpp"
#include "shared_content.hpp"
#include "texture_reads.hpp"

namespace jage::renderer {
namespace {
using core::json::Object;
using core::json::Value;

// Where a map with more channels stands beside `reference`.
std::string wide_texture_key(const std::string& reference, int min_channels) { return reference + (min_channels <= 2 ? "#rg" : "#rgba"); }

rhi::BufferHandle upload(rhi::Device& dev, std::span<const std::uint8_t> bytes, std::uint32_t usage, std::string_view name) {
    rhi::BufferDesc bd;
    bd.size = std::max<std::uint64_t>(bytes.size(), 16);
    bd.usage = usage;
    bd.name = name;
    return rhi::create_drawn_buffer(dev, bd, bytes);
}
std::uint32_t highest(std::span<const std::uint32_t> indices) noexcept { std::uint32_t h = 0; for (const std::uint32_t i : indices) h = std::max(h, i); return h; }
bool use_u16_indices(std::uint32_t vertex_count, std::uint32_t hi) noexcept {
    return vertex_count <= MeshStore::kMaxUInt16Vertices && hi < MeshStore::kMaxUInt16Vertices;
}
std::span<const std::uint8_t> pack_indices(std::span<const std::uint32_t> indices, bool u16, std::vector<std::uint16_t>& scratch) {
    if (!u16) return {reinterpret_cast<const std::uint8_t*>(indices.data()), indices.size_bytes()};
    scratch.assign(indices.size() + indices.size() % 2, 0);  // whole words: buffer copies take a multiple of 4 bytes
    for (std::size_t i = 0; i < indices.size(); ++i) scratch[i] = static_cast<std::uint16_t>(indices[i]);
    return {reinterpret_cast<const std::uint8_t*>(scratch.data()), scratch.size() * sizeof(std::uint16_t)};
}
std::uint32_t pack_color(const assets::Vec4& c) { auto q = [](float v) { return static_cast<std::uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); }; return q(c.x) | (q(c.y) << 8) | (q(c.z) << 16) | (q(c.w) << 24); }
}  // namespace

std::uint64_t gpu_vertex_layout_hash(const GpuVertexLayout& l) noexcept {
    if (!l.uv2.present && !l.uv3.present) {
        const std::array<core::VertexLayoutSlot, 6> slots{{
            {static_cast<std::uint8_t>(l.position.format), l.position.offset, l.position.present},
            {static_cast<std::uint8_t>(l.normal.format), l.normal.offset, l.normal.present},
            {static_cast<std::uint8_t>(l.tangent.format), l.tangent.offset, l.tangent.present},
            {static_cast<std::uint8_t>(l.uv0.format), l.uv0.offset, l.uv0.present},
            {static_cast<std::uint8_t>(l.uv1.format), l.uv1.offset, l.uv1.present},
            {static_cast<std::uint8_t>(l.color.format), l.color.offset, l.color.present},
        }};
        return core::hash_vertex_layout(l.stride, slots);
    }
    const std::array<core::VertexLayoutSlot, 8> slots{{
        {static_cast<std::uint8_t>(l.position.format), l.position.offset, l.position.present},
        {static_cast<std::uint8_t>(l.normal.format), l.normal.offset, l.normal.present},
        {static_cast<std::uint8_t>(l.tangent.format), l.tangent.offset, l.tangent.present},
        {static_cast<std::uint8_t>(l.uv0.format), l.uv0.offset, l.uv0.present},
        {static_cast<std::uint8_t>(l.uv1.format), l.uv1.offset, l.uv1.present},
        {static_cast<std::uint8_t>(l.color.format), l.color.offset, l.color.present},
        {static_cast<std::uint8_t>(l.uv2.format), l.uv2.offset, l.uv2.present},
        {static_cast<std::uint8_t>(l.uv3.format), l.uv3.offset, l.uv3.present},
    }};
    return core::hash_vertex_layout(l.stride, slots);
}

// ---- meshes ----------------------------------------------------------------------

std::vector<GpuVertex> MeshStore::interleave(const assets::MeshPrimitive& p) {
    std::vector<GpuVertex> out(p.positions.size());
    for (std::size_t i = 0; i < p.positions.size(); ++i) {
        GpuVertex& v = out[i];
        v.px = p.positions[i].x; v.py = p.positions[i].y; v.pz = p.positions[i].z;
        if (i < p.normals.size()) { v.nx = p.normals[i].x; v.ny = p.normals[i].y; v.nz = p.normals[i].z; } else { v.nx = 0; v.ny = 1; v.nz = 0; }
        if (i < p.tangents.size()) { v.tx = p.tangents[i].x; v.ty = p.tangents[i].y; v.tz = p.tangents[i].z; v.tw = p.tangents[i].w; } else { v.tx = 1; v.ty = 0; v.tz = 0; v.tw = 1; }
        if (i < p.uv0.size()) { v.u0 = p.uv0[i].x; v.v0 = p.uv0[i].y; } else { v.u0 = v.v0 = 0; }
        if (i < p.uv1.size()) { v.u1 = p.uv1[i].x; v.v1 = p.uv1[i].y; } else { v.u1 = v.v1 = 0; }
        v.color = i < p.colors.size() ? pack_color(p.colors[i]) : 0xFFFFFFFFu;
        v.anim_blend = 0;
    }
    return out;
}

std::vector<GpuUv23> MeshStore::interleave_uv23(const assets::MeshPrimitive& p) {
    if (p.uv2.empty() && p.uv3.empty()) return {};
    std::vector<GpuUv23> out(p.positions.size(), GpuUv23{0, 0, 0, 0});
    for (std::size_t i = 0; i < p.positions.size(); ++i) {
        if (i < p.uv2.size()) { out[i].u2 = p.uv2[i].x; out[i].v2 = p.uv2[i].y; }
        if (i < p.uv3.size()) { out[i].u3 = p.uv3[i].x; out[i].v3 = p.uv3[i].y; }
    }
    return out;
}

MeshStore::MeshStore(rhi::Device& device) : device_(device), pool_(std::make_shared<GeometryPool>(device, false)) {}
MeshStore::~MeshStore() {
    for (const LodCopy& c : lod_copies_) device_.destroy(c.readback);
    for (Slot& s : slots_) for (GpuLod& l : s.mesh.lods) release_lod(l);
}

void MeshStore::release_lod(GpuLod& l) {
    if (l.page != 0xFFFFFFFFu) pool_->release(l);
    if (l.vertices.valid() && l.owns_vertices) device_.destroy(l.vertices);
    if (l.indices.valid() && l.owns_indices) device_.destroy(l.indices);
    if (l.extra.valid() && l.owns_extra) device_.destroy(l.extra);
    l.vertices = l.indices = l.extra = {};
}

std::vector<rhi::BufferHandle> MeshStore::pages() const { return pool_->pages(); }
rhi::BufferHandle MeshStore::page(std::uint32_t index) const noexcept { return pool_->page(index); }
std::uint64_t MeshStore::pool_bytes() const noexcept { return pool_->bytes(); }
std::uint64_t MeshStore::pool_used() const noexcept { return pool_->used(); }
void MeshStore::pool_collect() { pool_->collect(); }
void MeshStore::share(std::shared_ptr<GeometryPool> pool) { if (slots_.empty() && pool != nullptr) pool_ = std::move(pool); }

rhi::BufferHandle MeshStore::upload_stream(std::span<const std::uint8_t> bytes) { return upload(device_, bytes, rhi::BufferUsage::Vertex, "runtime-mesh-stream"); }

rhi::BufferHandle MeshStore::upload_vertices(std::span<const GpuVertex> vertices) {
    return upload(device_, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(vertices.data()), vertices.size_bytes()), rhi::BufferUsage::Vertex, "runtime-mesh-vertices");
}

MeshStore::Slot* MeshStore::live_slot(MeshHandle handle) noexcept {
    if (handle == 0) return nullptr;
    const std::uint32_t slot = handle_slot(handle);
    if (slot != 0 && slot <= slots_.size() && slots_[slot - 1].live && slots_[slot - 1].generation == handle_generation(handle)) return &slots_[slot - 1];
    stale_lookups_.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
}

MeshHandle MeshStore::allocate_slot(std::string_view key, GpuMesh&& mesh) {
    std::uint32_t at = 0;
    if (!free_.empty()) {
        at = free_.back();
        free_.pop_back();
    } else if (slots_.size() < kSlotMask) {
        at = static_cast<std::uint32_t>(slots_.size());
        slots_.emplace_back();
    } else {
        for (GpuLod& l : mesh.lods) release_lod(l);
        if (!full_told_) core::emit(core::Severity::Error, "renderer", "mesh store: all " + std::to_string(kSlotMask) + " slots hold a mesh or are retired; '" + std::string(key) + "' and the meshes after it are not uploaded");
        full_told_ = true;
        return 0;
    }
    Slot& s = slots_[at];
    s.mesh = std::move(mesh);
    s.key = std::string(key);
    s.live = true;
    ++live_count_;
    const MeshHandle handle = make_handle(at + 1u, s.generation);
    by_key_[s.key] = handle;
    return handle;
}

void MeshStore::release(MeshHandle handle) {
    Slot* const s = live_slot(handle);
    if (s == nullptr) return;
    note_changed(handle, *s);
    leave_join(handle);
    if (const auto it = joined_by_.find(handle); it != joined_by_.end()) {
        for (const auto first : it->second) {
            std::erase(joins_.find(first)->second.parts, handle);
            refresh_join(first);
        }
        joined_by_.erase(it);
    }
    for (GpuLod& l : s->mesh.lods) release_lod(l);
    s->mesh = GpuMesh{};
    if (const auto it = by_key_.find(s->key); it != by_key_.end() && it->second == handle) by_key_.erase(it);
    s->key.clear();
    s->live = s->moved = s->watched = s->changed = false;
    if (++s->generation <= kGenMask) free_.push_back(handle_slot(handle) - 1u);
    else ++retired_;
    --live_count_;
    ++serial_;
}

void MeshStore::drop_payloads() {
    for (Slot& s : slots_) {
        for (GpuLod& l : s.mesh.lods) release_lod(l);
        s.mesh.geometry.reset();
    }
    if (pool_.use_count() == 1) pool_ = std::make_shared<GeometryPool>(device_, false);  // a shared pool gives its pages back once no sharer holds them
    ++serial_;
}

void MeshStore::set_geometry(std::uint32_t index, std::shared_ptr<const MeshGeometry> geometry) {
    if (Slot* const s = live_slot(index)) { s->mesh.geometry = std::move(geometry); note_moved(index, *s); }
}

std::vector<MeshHandle> MeshStore::take_moved() {
    for (const MeshHandle h : moved_) if (const std::uint32_t slot = handle_slot(h); slot != 0 && slot <= slots_.size()) slots_[slot - 1].moved = false;
    return std::exchange(moved_, {});
}

std::vector<MeshHandle> MeshStore::take_changed() {
    for (const MeshHandle h : changed_) slots_[handle_slot(h) - 1].changed = false;
    return std::exchange(changed_, {});
}

void MeshStore::set_bounds(MeshHandle handle, Slot& slot, const schema::Vec3& lo, const schema::Vec3& hi) {
    GpuMesh& m = slot.mesh;
    if (m.bounds_min.x != lo.x || m.bounds_min.y != lo.y || m.bounds_min.z != lo.z || m.bounds_max.x != hi.x || m.bounds_max.y != hi.y || m.bounds_max.z != hi.z) { ++serial_; note_moved(handle, slot); }
    m.bounds_min = lo; m.bounds_max = hi;
    m.bounds_center = {(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2};
    const float dx = hi.x - lo.x, dy = hi.y - lo.y, dz = hi.z - lo.z;
    m.bounds_radius = std::sqrt(dx * dx + dy * dy + dz * dz) / 2;
}

std::atomic<std::uint64_t>& mesh_geometry_bytes() noexcept {
    static constinit std::atomic<std::uint64_t> bytes{0};
    return bytes;
}
JAGE_MEMORY_POOL("mesh-geometry", "renderer", "the first level's positions and triangles of every mesh in the stores, kept for the clipmap", core::MemoryKind::Heap,
                 []() noexcept -> std::uint64_t { return mesh_geometry_bytes().load(std::memory_order_relaxed); });

namespace {
std::shared_ptr<const MeshGeometry> geometry_of(std::span<const GpuVertex> vertices, std::span<const std::uint32_t> indices) {
    auto g = std::make_shared<MeshGeometry>();
    g->positions.reserve(vertices.size() * 3);
    for (const GpuVertex& v : vertices) g->positions.insert(g->positions.end(), {v.px, v.py, v.pz});
    g->indices.assign(indices.begin(), indices.end());
    g->count();
    return g;
}
template <class T>
std::span<const std::uint8_t> bytes_of(const std::vector<T>& v) noexcept { return {reinterpret_cast<const std::uint8_t*>(v.data()), v.size() * sizeof(T)}; }
GpuLod counts_of(const MeshStore::PreparedLod& lod) noexcept {
    GpuLod g;
    g.highest_index = highest(lod.indices);
    g.vertex_count = static_cast<std::uint32_t>(lod.vertices.size());
    g.index_type = use_u16_indices(g.vertex_count, g.highest_index) ? rhi::IndexType::UInt16 : rhi::IndexType::UInt32;
    g.index_count = static_cast<std::uint32_t>(lod.indices.size());
    g.screen_fraction = lod.screen_fraction;
    return g;
}
void bound(GpuMesh& m, const schema::Vec3& lo, const schema::Vec3& hi) noexcept {
    m.bounds_min = lo;
    m.bounds_max = hi;
    m.bounds_center = {(m.bounds_min.x + m.bounds_max.x) / 2, (m.bounds_min.y + m.bounds_max.y) / 2, (m.bounds_min.z + m.bounds_max.z) / 2};
    const float dx = m.bounds_max.x - m.bounds_min.x, dy = m.bounds_max.y - m.bounds_min.y, dz = m.bounds_max.z - m.bounds_min.z;
    m.bounds_radius = std::sqrt(dx * dx + dy * dy + dz * dz) / 2;
}
}  // namespace

bool MeshStore::remove(std::string_view key) {
    const auto it = by_key_.find(key);
    if (it == by_key_.end()) return false;
    release(it->second);
    return true;
}

std::uint32_t MeshStore::set_procedural(std::uint32_t index, std::string_view key, rhi::BufferHandle vertices, std::uint32_t vertex_count, rhi::BufferHandle indices, std::uint32_t index_count,
                                       std::uint64_t vertex_offset, std::uint64_t index_offset, rhi::IndexType index_type) {
    Slot* slot = live_slot(index);
    if (slot == nullptr) {
        index = allocate_slot(key, GpuMesh{});
        if (index == 0) return 0;
        rhi::note_object("mesh upload", key);
        slot = &slots_[handle_slot(index) - 1u];
    }
    GpuMesh& m = slot->mesh;
    m.key_hash = core::fnv1a64(key);
    leave_join(index);  // its levels are written anew, with their own switches
    for (GpuLod& l : m.lods) release_lod(l);
    m.partial.reset();
    m.wider.reset();
    m.lods.clear();
    GpuLod g;
    g.vertices = vertices;
    g.indices = indices;
    g.owns_vertices = false;
    g.owns_indices = false;
    g.index_type = index_type;
    g.vertex_count = vertex_count;
    g.index_count = index_count;
    g.vertex_offset = vertex_offset;
    g.index_offset = index_offset;
    m.lods.push_back(g);
    ++m.draw_revision;
    ++serial_;
    note_changed(index, *slot);
    refresh_users(index);
    return index;
}

void MeshStore::set_runtime_vertices(std::uint32_t index, rhi::BufferHandle vertices, std::uint32_t vertex_count, const schema::Vec3& lo, const schema::Vec3& hi) {
    Slot* const slot = live_slot(index);
    if (slot == nullptr || slot->mesh.lods.empty()) return;
    GpuMesh& m = slot->mesh;
    for (GpuLod& g : m.lods) {  // every level shares the runtime mesh's one vertex buffer
        if (g.page != 0xFFFFFFFFu) return;  // an asset's level: a page holds both streams of a level or neither
        if (g.vertices.valid() && g.owns_vertices) device_.destroy(g.vertices);
        g.vertex_offset = 0;
        g.vertices = vertices;
        g.owns_vertices = false;
        g.vertex_count = vertex_count;
    }
    // A skinned mesh can rotate buffers without changing the pose that produced them.
    if (m.pose == 0) {
        ++m.draw_revision;
        note_moved(index, *slot);
    }
    set_bounds(index, *slot, lo, hi);
}

std::uint32_t MeshStore::add_layout(const GpuVertexLayout& layout) {
    for (std::size_t i = 0; i < layouts_.size(); ++i) if (layouts_[i] == layout) return static_cast<std::uint32_t>(i + 1);
    layouts_.push_back(layout);
    return static_cast<std::uint32_t>(layouts_.size());
}

std::uint32_t MeshStore::resolve_layout_hash(std::uint64_t hash) const noexcept {
    if (hash == core::kStandardVertexLayoutHash) return 0u;
    for (std::size_t i = 0; i < layouts_.size(); ++i)
        if (gpu_vertex_layout_hash(layouts_[i]) == hash) return static_cast<std::uint32_t>(i + 1);
    return 0xFFFFFFFFu;
}

void MeshStore::set_runtime_layout(std::uint32_t index, std::uint32_t layout) {
    if (Slot* const s = live_slot(index); s != nullptr && s->mesh.layout != layout) {
        s->mesh.layout = layout;
        ++s->mesh.draw_revision;
        note_changed(index, *s);
    }
}

void MeshStore::set_runtime_bounds(std::uint32_t index, const schema::Vec3& lo, const schema::Vec3& hi) {
    if (Slot* const slot = live_slot(index)) set_bounds(index, *slot, lo, hi);
}

void MeshStore::set_runtime_pose(std::uint32_t index, std::uint64_t pose) {
    if (Slot* const slot = live_slot(index); slot != nullptr && slot->mesh.pose != pose) { slot->mesh.pose = pose; note_moved(index, *slot); }
}

void MeshStore::set_runtime_shadow(std::uint32_t index, rhi::BufferHandle shadow) {
    Slot* const slot = live_slot(index);
    if (slot == nullptr || slot->mesh.lods.empty()) return;
    if (shadow.valid() || slot->mesh.lods.front().shadow.valid()) {
        ++slot->mesh.draw_revision;
        note_moved(index, *slot);
    }
    for (GpuLod& g : slot->mesh.lods) g.shadow = shadow;
}

void MeshStore::set_runtime_extra(std::uint32_t index, rhi::BufferHandle extra, std::uint32_t stride, ExtraStreamKind kind) {
    Slot* const slot = live_slot(index);
    if (slot == nullptr) return;
    bool written = extra.valid();
    for (GpuLod& g : slot->mesh.lods) {
        written = written || g.extra.valid();
        if (g.extra.valid() && g.owns_extra) device_.destroy(g.extra);
        g.extra = extra;
        g.extra_stride = extra.valid() ? stride : 0;
        g.extra_kind = extra.valid() ? kind : ExtraStreamKind::None;
        g.owns_extra = false;
    }
    if (written) {
        ++slot->mesh.draw_revision;
        note_moved(index, *slot);
    }
}

std::uint32_t MeshStore::set_runtime(std::uint32_t index, std::string_view key, rhi::BufferHandle vertices, std::uint32_t vertex_count, std::span<const std::uint32_t> indices, const schema::Vec3& lo, const schema::Vec3& hi) {
    const RuntimeLod one{indices, 1};
    return set_runtime(index, key, vertices, vertex_count, std::span<const RuntimeLod>(&one, 1), lo, hi);
}

std::uint32_t MeshStore::set_runtime(std::uint32_t index, std::string_view key, rhi::BufferHandle vertices, std::uint32_t vertex_count, std::span<const RuntimeLod> lods, const schema::Vec3& lo, const schema::Vec3& hi) {
    Slot* slot = live_slot(index);
    if (slot == nullptr) {
        index = allocate_slot(key, GpuMesh{});
        if (index == 0) return 0;
        rhi::note_object("mesh upload", key);
        slot = &slots_[handle_slot(index) - 1u];
    }
    GpuMesh& m = slot->mesh;
    m.key_hash = core::fnv1a64(key);
    leave_join(index);  // its levels are written anew, with their own switches
    for (GpuLod& l : m.lods) release_lod(l);
    m.partial.reset();
    m.wider.reset();
    m.lods.clear();

    std::vector<std::uint16_t> u16_scratch;
    for (const RuntimeLod& lod : lods) {
        GpuLod g;
        g.vertices = vertices;
        g.owns_vertices = false;
        g.highest_index = highest(lod.indices);
        const bool u16 = use_u16_indices(vertex_count, g.highest_index);
        g.index_type = u16 ? rhi::IndexType::UInt16 : rhi::IndexType::UInt32;
        const std::span<const std::uint8_t> ibytes = pack_indices(lod.indices, u16, u16_scratch);
        g.indices = upload(device_, ibytes, rhi::BufferUsage::Index, "runtime-mesh-indices");
        g.index_count = static_cast<std::uint32_t>(lod.indices.size());
        g.vertex_count = vertex_count;
        g.screen_fraction = lod.screen_fraction;
        m.lods.push_back(g);
    }
    ++m.draw_revision;
    m.bounds_min = lo; m.bounds_max = hi;
    m.bounds_center = {(lo.x + hi.x) / 2, (lo.y + hi.y) / 2, (lo.z + hi.z) / 2};
    const float dx = hi.x - lo.x, dy = hi.y - lo.y, dz = hi.z - lo.z;
    m.bounds_radius = std::sqrt(dx * dx + dy * dy + dz * dz) / 2;
    ++serial_;
    note_changed(index, *slot);
    refresh_users(index);
    return index;
}

std::uint32_t MeshStore::add(std::string_view key, const assets::MeshBlob& blob) {
    if (const std::uint32_t existing = find(key)) return existing;
    const std::vector<PreparedLod> lods = prepare(blob);
    return add_prepared(key, lods);
}

std::vector<MeshStore::PreparedLod> MeshStore::prepare(const assets::MeshBlob& blob, std::size_t from, std::string_view source) {
    std::vector<PreparedLod> out;
    std::shared_ptr<PreparedChain> chain;
    if (blob.lods.size() > 1 && from < blob.lods.size()) {
        chain = std::make_shared<PreparedChain>();
        chain->source = source;
        chain->fractions.reserve(blob.lods.size());
        const auto& first = blob.lods.front().mesh;
        chain->lo = {first.bounds_min.x, first.bounds_min.y, first.bounds_min.z};
        chain->hi = {first.bounds_max.x, first.bounds_max.y, first.bounds_max.z};
        chain->first_lo = chain->lo;
        chain->first_hi = chain->hi;
        for (const auto& l : blob.lods) {
            chain->fractions.push_back(l.screen_fraction);
            const auto& lo = l.mesh.bounds_min;
            const auto& hi = l.mesh.bounds_max;
            chain->lo = {std::min(chain->lo.x, lo.x), std::min(chain->lo.y, lo.y), std::min(chain->lo.z, lo.z)};
            chain->hi = {std::max(chain->hi.x, hi.x), std::max(chain->hi.y, hi.y), std::max(chain->hi.z, hi.z)};
        }
    }
    for (std::size_t i = from; i < blob.lods.size(); ++i) {
        const assets::LodLevel& lod = blob.lods[i];
        PreparedLod p;
        p.vertices = interleave(lod.mesh);
        p.uv23 = interleave_uv23(lod.mesh);
        p.indices = lod.mesh.indices;
        p.screen_fraction = lod.screen_fraction;
        p.level = static_cast<std::uint32_t>(i);
        p.chain = chain;
        p.bounds_min = {lod.mesh.bounds_min.x, lod.mesh.bounds_min.y, lod.mesh.bounds_min.z};
        p.bounds_max = {lod.mesh.bounds_max.x, lod.mesh.bounds_max.y, lod.mesh.bounds_max.z};
        out.push_back(std::move(p));
    }
    return out;
}

std::uint64_t MeshStore::upload_bytes(std::span<const PreparedLod> lods) noexcept {
    std::uint64_t b = 0;
    for (const PreparedLod& l : lods) {
        const bool u16 = use_u16_indices(static_cast<std::uint32_t>(l.vertices.size()), highest(l.indices));
        b += l.vertices.size() * sizeof(GpuVertex) + l.uv23.size() * sizeof(GpuUv23) + index_bytes(l.indices.size(), u16 ? rhi::IndexType::UInt16 : rhi::IndexType::UInt32);
    }
    return b;
}

void MeshStore::place_lod(GpuLod& g, const PreparedLod& lod, std::vector<std::uint16_t>& u16_scratch) {
    const std::span<const std::uint8_t> vbytes = bytes_of(lod.vertices), ubytes = bytes_of(lod.uv23), ibytes = pack_indices(lod.indices, g.index_type == rhi::IndexType::UInt16, u16_scratch);
    if (!pool_->place(vbytes, ibytes, ubytes, g)) {
        g.vertices = upload(device_, vbytes, rhi::BufferUsage::Vertex, "mesh-vertices");
        g.indices = upload(device_, ibytes, rhi::BufferUsage::Index, "mesh-indices");
    }
    if (!lod.uv23.empty()) {
        g.extra = pool_->extra(g);
        g.owns_extra = !g.extra.valid();
        if (g.owns_extra) {
            g.extra = upload(device_, ubytes, rhi::BufferUsage::Vertex, "mesh-uv23");
            g.owns_extra = !pool_->keep_extra(g, g.extra);
        }
        g.extra_stride = static_cast<std::uint32_t>(sizeof(GpuUv23));
        g.extra_kind = ExtraStreamKind::Uv23;
    }
}

// A gap belongs to the coarser neighbour, so its switch is just below the preceding resident level.
static void resident_table(GpuMesh& m, PartialLevels table) {
    for (std::size_t i = 0; i < m.lods.size(); ++i)
        m.lods[i].screen_fraction = table.fractions[i == 0 ? table.resident[0] : table.resident[i - 1] + 1];
    if (table.resident.size() == table.fractions.size()) m.partial.reset();
    else m.partial = std::make_shared<PartialLevels>(std::move(table));
}

static bool refused_levels(std::string_view key, std::string_view why, const MeshStore::PreparedChain* chain) {
    std::string message = "mesh " + std::string(key) + " refused levels: " + std::string(why);
    if (chain && !chain->source.empty()) message += " in " + chain->source;
    core::emit(core::Severity::Warning, "renderer", message);
    return false;
}

bool MeshStore::valid_level(std::string_view key, const PreparedLod& lod, const GpuLod& counts, const PartialLevels* partial) {
    if (counts.vertex_count == 0 || counts.index_count == 0 || counts.highest_index >= counts.vertex_count)
        return refused_levels(key, "empty geometry or invalid index", lod.chain.get());
    if (!partial) return true;
    const auto& lo = partial->lo;
    const auto& hi = partial->hi;
    for (const auto& v : lod.vertices)
        if (!(v.px >= lo.x && v.px <= hi.x && v.py >= lo.y && v.py <= hi.y && v.pz >= lo.z && v.pz <= hi.z))
            return refused_levels(key, "vertex outside the chain bounds", lod.chain.get());
    return true;
}

bool MeshStore::place_levels(std::string_view key, std::span<const PreparedLod> levels, const PartialLevels* partial, std::vector<GpuLod>& placed) {
    std::vector<std::uint16_t> scratch;
    placed.reserve(levels.size());
    for (const auto& lod : levels) {
        GpuLod g = counts_of(lod);
        if (!valid_level(key, lod, g, partial)) {
            for (auto& level : placed) release_lod(level);
            return false;
        }
        place_lod(g, lod, scratch);
        placed.push_back(g);
        if (!g.vertices.valid() || !g.indices.valid() || (!lod.uv23.empty() && !g.extra.valid())) {
            for (auto& level : placed) release_lod(level);
            return false;
        }
    }
    return true;
}

bool MeshStore::same_box(const PartialLevels& table, const PreparedChain& chain) {
    return table.lo.x == chain.lo.x && table.lo.y == chain.lo.y && table.lo.z == chain.lo.z &&
           table.hi.x == chain.hi.x && table.hi.y == chain.hi.y && table.hi.z == chain.hi.z;
}

static bool extend_culling(GpuMesh& mesh, const schema::Vec3& lo, const schema::Vec3& hi) {
    const auto& a = mesh.cull_min();
    const auto& b = mesh.cull_max();
    if (lo.x >= a.x && lo.y >= a.y && lo.z >= a.z && hi.x <= b.x && hi.y <= b.y && hi.z <= b.z) return false;
    mesh.wider = GpuMesh::LevelBox{{std::min(lo.x, a.x), std::min(lo.y, a.y), std::min(lo.z, a.z)},
                                  {std::max(hi.x, b.x), std::max(hi.y, b.y), std::max(hi.z, b.z)}};
    return true;
}

// Size always comes from level zero. The union guards partial uploads and culling in either order.
bool MeshStore::prepare_levels(std::string_view key, GpuMesh& mesh, std::span<const PreparedLod> lods, PartialLevels& table) {
    if (lods.empty()) return false;  // a mesh of one level wants no more
    const auto& chain = lods.front().chain;
    if (chain && lods.size() != chain->fractions.size()) {
        bound(mesh, chain->first_lo, chain->first_hi);
        table.lo = chain->lo;
        table.hi = chain->hi;
        table.fractions = chain->fractions;
    } else bound(mesh, lods.front().bounds_min, lods.front().bounds_max);
    if (chain) extend_culling(mesh, chain->lo, chain->hi);
    for (std::size_t i = 0; i < lods.size(); ++i) {
        const auto& lod = lods[i];
        if (lod.chain != chain) return refused_levels(key, "different chains", lod.chain.get());
        if (!chain) continue;
        if (lod.level >= chain->fractions.size()) return refused_levels(key, "level outside the chain", lod.chain.get());
        if (lod.screen_fraction != chain->fractions[lod.level]) return refused_levels(key, "different level threshold", lod.chain.get());
        if (i != 0 && lods[i - 1].level == lod.level) return false;
        if (i != 0 && lods[i - 1].level > lod.level) return refused_levels(key, "levels out of order", lod.chain.get());
        if (!table.fractions.empty()) table.resident.push_back(lod.level);
    }
    return true;
}

// The same insertion plan for prepared bytes and finished copies. Only level metadata is read here.
template<class Levels>
bool MeshStore::plan_levels(MeshHandle index, const Slot& slot, const Levels& levels, PartialLevels& table, std::vector<std::uint32_t>& positions) const {
    const auto& mesh = slot.mesh;
    if (levels.empty()) return false;
    const auto refuse = [&](std::string_view why) { return refused_levels(slot.key, why, levels.front().chain.get()); };
    if (mesh.lods.empty()) return refuse("empty level list");
    if (mesh.partial) table = *mesh.partial;
    else {
        table.lo = mesh.cull_min();
        table.hi = mesh.cull_max();
        for (const auto& lod : mesh.lods) {
            table.resident.push_back(static_cast<std::uint32_t>(table.resident.size()));
            table.fractions.push_back(lod.screen_fraction);
        }
        if (const auto joined = joins_.find(index); joined != joins_.end()) table.fractions = joined->second.fractions;
    }
    for (const auto& lod : levels) {
        const auto number = lod.level == 0xFFFFFFFFu ? static_cast<std::uint32_t>(table.fractions.size()) : lod.level;
        const auto it = std::lower_bound(table.resident.begin(), table.resident.end(), number);
        if (it != table.resident.end() && *it == number) return false;
        if (mesh.partial) {
            if (!lod.chain || lod.chain->fractions != table.fractions) return refuse("different chain thresholds");
            if (!same_box(table, *lod.chain)) return refuse("different chain bounds");
        }
        if (lod.chain && lod.chain->fractions.size() > table.fractions.size()) {
            table.fractions = lod.chain->fractions;
            table.lo = lod.chain->lo;
            table.hi = lod.chain->hi;
        }
        if (number > table.fractions.size() || (mesh.partial && number == table.fractions.size())) return refuse("level outside the chain");
        if (number < table.fractions.size() && table.fractions[number] != lod.screen_fraction) return refuse("different level threshold");
        if (number == table.fractions.size()) table.fractions.push_back(lod.screen_fraction);
        positions.push_back(static_cast<std::uint32_t>(it - table.resident.begin()));
        table.resident.insert(it, number);
    }
    return true;
}

void MeshStore::finish_levels(MeshHandle index, GpuMesh& mesh, PartialLevels&& table) {
    const auto joined = joins_.find(index);
    if (joined != joins_.end()) joined->second.fractions = table.fractions;
    if (extend_culling(mesh, table.lo, table.hi)) note_moved(index, *live_slot(index));
    resident_table(mesh, std::move(table));
    if (joined != joins_.end()) refresh_join(index);
    refresh_users(index);
    ++serial_;
    note_changed(index, *live_slot(index));
}

bool MeshStore::add_levels(std::uint32_t index, std::span<const PreparedLod> levels) {
    Slot* const slot = live_slot(index);
    if (!slot) return false;
    GpuMesh& mesh = slot->mesh;
    PartialLevels table;
    std::vector<std::uint32_t> positions;
    if (!plan_levels(index, *slot, levels, table, positions)) return false;
    std::vector<GpuLod> placed;
    const auto* limits = mesh.partial || levels.front().chain ? &table : nullptr;
    if (!place_levels(slot->key, levels, limits, placed)) return false;
    mesh.lods.reserve(mesh.lods.size() + placed.size());
    for (std::size_t i = 0; i < positions.size(); ++i) {
        mesh.lods.insert(mesh.lods.begin() + static_cast<std::ptrdiff_t>(positions[i]), placed[i]);
        if (positions[i] == 0) {
            note_moved(index, *slot);
            mesh.geometry = pool_->geometry(placed[i]);
            if (!mesh.geometry) {
                mesh.geometry = geometry_of(levels[i].vertices, levels[i].indices);
                pool_->keep_geometry(placed[i], mesh.geometry);
            }
        }
    }
    finish_levels(index, mesh, std::move(table));
    return true;
}

MeshHandle MeshStore::keep(std::string_view key, GpuMesh&& m) {
    m.key_hash = core::fnv1a64(key);
    const MeshHandle handle = allocate_slot(key, std::move(m));
    if (handle == 0) return 0;
    ++serial_;
    rhi::note_object("mesh upload", key);
    return handle;
}

std::uint32_t MeshStore::add_prepared(std::string_view key, std::span<const PreparedLod> lods) {
    if (const std::uint32_t existing = find(key)) return existing;
    GpuMesh m;
    PartialLevels table;
    if (!prepare_levels(key, m, lods, table)) return 0;
    if (!place_levels(key, lods, table.resident.empty() ? nullptr : &table, m.lods)) return 0;
    if ((m.geometry = pool_->geometry(m.lods.front())) == nullptr) {
        m.geometry = geometry_of(lods.front().vertices, lods.front().indices);
        pool_->keep_geometry(m.lods.front(), m.geometry);
    }
    if (!table.resident.empty()) resident_table(m, std::move(table));
    return keep(key, std::move(m));
}

LoadedMesh MeshStore::load(LoadUploads::Batch& batch, std::span<const PreparedLod> lods, LoadUploads::Wait wait) const {
    return load_named("unnamed", batch, lods, wait);
}

LoadedMesh MeshStore::load_named(std::string_view key, LoadUploads::Batch& batch, std::span<const PreparedLod> lods, LoadUploads::Wait wait) const {
    struct Write { std::span<const std::uint8_t> bytes; rhi::BufferHandle to; std::uint64_t offset = 0; };
    LoadedMesh out;
    PartialLevels table;
    if (!prepare_levels(key, out.mesh, lods, table)) return out;
    out.levels.reserve(lods.size());
    std::vector<Write> writes;
    std::vector<std::vector<std::uint16_t>> packed(lods.size());
    bool good = true;
    const auto own = [&](std::span<const std::uint8_t> bytes, std::uint32_t usage, std::string_view name) {
        rhi::MemoryKind memory{};
        const rhi::BufferHandle b = rhi::create_drawn_buffer(device_, {std::max<std::uint64_t>(bytes.size(), 16), usage | rhi::BufferUsage::CopyDest, {}, name}, {}, &memory);
        good = good && b.valid();
        if (!b.valid() || bytes.empty()) return b;
        if (memory == rhi::MemoryKind::Device) writes.push_back({bytes, b});
        else if (void* to = device_.map(b); to != nullptr) { std::memcpy(to, bytes.data(), bytes.size()); device_.unmap(b); }
        else good = false;
        return b;
    };
    for (std::size_t i = 0; i < lods.size(); ++i) {
        const PreparedLod& lod = lods[i];
        GpuLod g = counts_of(lod);
        if (!valid_level(key, lod, g, table.resident.empty() ? nullptr : &table)) {
            good = false;
            break;
        }
        out.levels.push_back({lod.level, lod.screen_fraction, lod.chain});
        const std::span<const std::uint8_t> vbytes = bytes_of(lod.vertices), ubytes = bytes_of(lod.uv23), ibytes = pack_indices(lod.indices, g.index_type == rhi::IndexType::UInt16, packed[i]);
        const PoolContent content = pool_->shares() ? GeometryPool::content_of(vbytes, ibytes, ubytes, g.index_type) : PoolContent{};
        PoolBlock block;
        if (!pool_->take(content, g)) {
            block = pool_->reserve(vbytes.size(), ibytes.size(), g.index_type, wait != LoadUploads::Wait::Yes);
            const auto write = [&](std::span<const std::uint8_t> bytes, std::uint64_t at) {
                if (bytes.empty()) return;
                if (block.mapped != nullptr) std::memcpy(block.mapped + at, bytes.data(), bytes.size());
                else writes.push_back({bytes, block.buffer, block.offset + at});
            };
            if (block.valid()) {
                write(vbytes, 0);
                write(ibytes, block.vertex_bytes);
            } else {
                g.vertices = own(vbytes, rhi::BufferUsage::Vertex, "mesh-vertices");
                g.indices = own(ibytes, rhi::BufferUsage::Index, "mesh-indices");
            }
        }
        if (!lod.uv23.empty()) {
            if (g.page != 0xFFFFFFFFu) g.extra = pool_->extra(g);
            g.owns_extra = !g.extra.valid();
            if (g.owns_extra) g.extra = own(ubytes, rhi::BufferUsage::Vertex, "mesh-uv23");
            g.extra_stride = static_cast<std::uint32_t>(sizeof(GpuUv23));
            g.extra_kind = ExtraStreamKind::Uv23;
        }
        out.mesh.lods.push_back(g);
        out.blocks.push_back(block);
        out.contents.push_back(content);
    }
    std::uint64_t total = 0;
    const auto room_of = [](const Write& w) { return (w.bytes.size() + LoadUploads::kAlign - 1) & ~(LoadUploads::kAlign - 1); };
    for (const Write& w : writes) total += room_of(w);
    const LoadUploads::Room room = good && total != 0 ? batch.reserve(total, wait) : LoadUploads::Room{};
    if (room.valid()) {
        std::uint64_t at = 0;
        for (const Write& w : writes) {
            std::memcpy(room.to + at, w.bytes.data(), w.bytes.size());
            batch.copy(room.part(at, w.bytes.size()), w.to, w.offset);
            at += room_of(w);
        }
        out.ticket = batch.ticket();
        for (PoolBlock& b : out.blocks) b.ticket = out.ticket;
    }
    if (!good || (total != 0 && !room.valid())) { give_up(std::move(out)); return {}; }
    if (out.mesh.lods.front().page != 0xFFFFFFFFu) out.mesh.geometry = pool_->geometry(out.mesh.lods.front());
    if (out.mesh.geometry == nullptr) out.mesh.geometry = geometry_of(lods.front().vertices, lods.front().indices);
    if (!table.resident.empty()) resident_table(out.mesh, std::move(table));
    return out;
}

bool MeshStore::publish(LoadedMesh& m) {
    if (!m.valid() || m.ticket.state() != UploadState::Done) return false;
    for (std::size_t i = 0; i < m.mesh.lods.size(); ++i) {
        GpuLod& g = m.mesh.lods[i];
        if (!m.blocks[i].valid() || !pool_->publish(m.blocks[i], m.contents[i], g)) continue;
        if (g.owns_extra && g.extra.valid()) g.owns_extra = !pool_->keep_extra(g, g.extra);
        if (i == 0) pool_->keep_geometry(g, m.mesh.geometry);
    }
    return true;
}

MeshHandle MeshStore::hand_over(std::string_view key, LoadedMesh&& m) {
    if (const MeshHandle existing = find(key)) { give_up(std::move(m)); return existing; }
    if (!publish(m)) return 0;
    return keep(key, std::move(std::exchange(m, {}).mesh));
}

bool MeshStore::hand_over_levels(MeshHandle index, LoadedMesh&& m) {
    Slot* const slot = live_slot(index);
    if (slot == nullptr || !m.valid() || m.levels.size() != m.mesh.lods.size()) return false;
    GpuMesh& mesh = slot->mesh;
    PartialLevels table;
    std::vector<std::uint32_t> positions;
    if (!plan_levels(index, *slot, m.levels, table, positions) || !publish(m)) return false;
    LoadedMesh taken = std::exchange(m, {});
    mesh.lods.reserve(mesh.lods.size() + positions.size());
    for (std::size_t i = 0; i < positions.size(); ++i) mesh.lods.insert(mesh.lods.begin() + static_cast<std::ptrdiff_t>(positions[i]), taken.mesh.lods[i]);
    if (positions.front() == 0) {
        mesh.geometry = std::move(taken.mesh.geometry);
        note_moved(index, *slot);
    }
    finish_levels(index, mesh, std::move(table));
    return true;
}

void MeshStore::give_up(LoadedMesh&& m) const {
    const LoadedMesh gone = std::exchange(m, {});
    for (std::size_t i = 0; i < gone.mesh.lods.size(); ++i) {
        GpuLod g = gone.mesh.lods[i];
        pool_->give_back(gone.blocks[i]);
        if (g.page != 0xFFFFFFFFu) pool_->release(g);
        else if (!gone.blocks[i].valid()) { pool_->drop(g.vertices, gone.ticket); pool_->drop(g.indices, gone.ticket); }
        if (g.owns_extra) pool_->drop(g.extra, gone.ticket);
    }
}

void MeshStore::drop(rhi::BufferHandle buffer, const LoadUploads::Ticket& ticket) const { pool_->drop(buffer, ticket); }

void MeshStore::leave_join(MeshHandle first) {
    const auto join = joins_.find(first);
    if (join == joins_.end()) return;
    for (const auto part : join->second.parts) {
        const auto users = joined_by_.find(part);
        if (users != joined_by_.end() && users->second.erase(first) && users->second.empty()) joined_by_.erase(users);
    }
    joins_.erase(join);
}

void MeshStore::refresh_join(MeshHandle first) {
    const auto join = joins_.find(first);
    auto* slot = live_slot(first);
    if (join == joins_.end() || !slot) return;
    auto& mesh = slot->mesh;
    const auto& original = join->second.fractions;
    for (std::size_t l = 1; l < mesh.lods.size(); ++l) {
        const auto wanted = mesh.level_number(static_cast<std::uint32_t>(l));
        float fraction = original[mesh.level_number(static_cast<std::uint32_t>(l - 1)) + 1];
        for (const auto index : join->second.parts) {
            const auto* part = live_slot(index);
            if (!part || part->mesh.lods.size() < 2 || part->mesh.bounds_radius <= 0) continue;
            const auto& other = part->mesh;
            const auto at = other.resident_slot(wanted);
            fraction = std::min(fraction, other.lods[at].screen_fraction * mesh.bounds_radius / other.bounds_radius);
        }
        mesh.lods[l].screen_fraction = fraction;
    }
    note_changed(first, *slot);
}

void MeshStore::refresh_users(MeshHandle part) {
    if (const auto users = joined_by_.find(part); users != joined_by_.end())
        for (const auto first : users->second) refresh_join(first);
}

void MeshStore::join_levels(std::span<const std::uint32_t> parts) {
    if (parts.size() < 2) return;
    const auto first = parts.front();
    auto* slot = live_slot(first);
    if (!slot || slot->mesh.bounds_radius <= 0) return;
    auto& mesh = slot->mesh;
    LevelJoin joined;
    if (const auto previous = joins_.find(first); previous != joins_.end()) {
        joined.fractions = std::move(previous->second.fractions);
        leave_join(first);
    } else if (mesh.partial) joined.fractions = mesh.partial->fractions;
    else for (const auto& lod : mesh.lods) joined.fractions.push_back(lod.screen_fraction);
    for (const auto index : parts.subspan(1)) {
        if (index != first && live_slot(index) && joined_by_[index].insert(first).second) joined.parts.push_back(index);
    }
    joins_.emplace(first, std::move(joined));
    refresh_join(first);
}

std::uint32_t MeshStore::add_primitive(std::string_view key, const assets::MeshPrimitive& primitive) {
    assets::MeshBlob blob;
    assets::LodLevel lod;
    lod.mesh = primitive;
    if (lod.mesh.bounds_min.x == 0 && lod.mesh.bounds_max.x == 0 && !primitive.positions.empty()) {
        lod.mesh.bounds_min = lod.mesh.bounds_max = primitive.positions[0];
        for (const assets::Vec3& p : primitive.positions) { lod.mesh.bounds_min.x = std::min(lod.mesh.bounds_min.x, p.x); lod.mesh.bounds_min.y = std::min(lod.mesh.bounds_min.y, p.y); lod.mesh.bounds_min.z = std::min(lod.mesh.bounds_min.z, p.z); lod.mesh.bounds_max.x = std::max(lod.mesh.bounds_max.x, p.x); lod.mesh.bounds_max.y = std::max(lod.mesh.bounds_max.y, p.y); lod.mesh.bounds_max.z = std::max(lod.mesh.bounds_max.z, p.z); }
    }
    blob.lods.push_back(std::move(lod));
    return add(key, blob);
}

std::uint32_t MeshStore::add_vertices(std::string_view key, std::span<const GpuVertex> vertices, std::span<const std::uint32_t> indices, std::span<const std::uint8_t> extra, std::uint32_t extra_stride) {
    if (const std::uint32_t existing = find(key)) return existing;
    if (vertices.empty() || indices.empty()) return 0;
    if (!extra.empty() && (extra_stride == 0 || extra.size() < static_cast<std::size_t>(extra_stride) * vertices.size())) return 0;
    GpuMesh m;
    GpuLod g;
    g.highest_index = highest(indices);
    g.vertex_count = static_cast<std::uint32_t>(vertices.size());
    const bool u16 = use_u16_indices(g.vertex_count, g.highest_index);
    g.index_type = u16 ? rhi::IndexType::UInt16 : rhi::IndexType::UInt32;
    std::vector<std::uint16_t> u16_scratch;
    const std::span<const std::uint8_t> vbytes(reinterpret_cast<const std::uint8_t*>(vertices.data()), vertices.size_bytes());
    const std::span<const std::uint8_t> ibytes = pack_indices(indices, u16, u16_scratch);
    g.index_count = static_cast<std::uint32_t>(indices.size());
    if (!extra.empty() || !pool_->place(vbytes, ibytes, {}, g)) {
        g.vertices = upload(device_, vbytes, rhi::BufferUsage::Vertex, "mesh-vertices");
        g.indices = upload(device_, ibytes, rhi::BufferUsage::Index, "mesh-indices");
    }
    if (!extra.empty()) { g.extra = upload(device_, extra, rhi::BufferUsage::Vertex, "mesh-vertex-stream"); g.extra_stride = extra_stride; g.extra_kind = ExtraStreamKind::Custom; }
    m.lods.push_back(g);
    m.geometry = geometry_of(vertices, indices);
    m.bounds_min = m.bounds_max = {vertices[0].px, vertices[0].py, vertices[0].pz};
    for (const GpuVertex& v : vertices) { m.bounds_min = {std::min(m.bounds_min.x, v.px), std::min(m.bounds_min.y, v.py), std::min(m.bounds_min.z, v.pz)}; m.bounds_max = {std::max(m.bounds_max.x, v.px), std::max(m.bounds_max.y, v.py), std::max(m.bounds_max.z, v.pz)}; }
    m.bounds_center = {(m.bounds_min.x + m.bounds_max.x) / 2, (m.bounds_min.y + m.bounds_max.y) / 2, (m.bounds_min.z + m.bounds_max.z) / 2};
    const float dx = m.bounds_max.x - m.bounds_min.x, dy = m.bounds_max.y - m.bounds_min.y, dz = m.bounds_max.z - m.bounds_min.z;
    m.bounds_radius = std::sqrt(dx * dx + dy * dy + dz * dz) / 2;
    m.key_hash = core::fnv1a64(key);
    const MeshHandle handle = allocate_slot(key, std::move(m));
    if (handle == 0) return 0;
    ++serial_;
    rhi::note_object("mesh upload", key);
    return handle;
}

MeshStore::LodRead MeshStore::read_lod_triangles(MeshHandle mesh_index, std::uint32_t lod_index, std::vector<float>& positions, std::vector<std::uint32_t>& indices, bool whole) {
    positions.clear();
    indices.clear();
    std::erase_if(lod_copies_, [&](const LodCopy& c) { if (live_slot(c.mesh) != nullptr) return false; device_.destroy(c.readback); return true; });
    const GpuMesh* m = mesh(mesh_index);
    if (m == nullptr || lod_index >= m->lods.size()) return LodRead::None;
    const GpuLod& g = m->lods[lod_index];
    if (g.vertex_count == 0 || g.index_count < 3) return LodRead::None;
    std::uint32_t stride = sizeof(GpuVertex), pos_offset = 0;
    if (m->layout != 0) {
        const GpuVertexLayout* vl = layout(m->layout);
        if (vl == nullptr || !vl->position.present || vl->position.format != rhi::VertexFormat::Float3 || vl->stride < vl->position.offset + 12) return LodRead::None;
        stride = vl->stride;
        pos_offset = vl->position.offset;
    }
    const auto extract = [&](const std::uint8_t* vbytes, const std::uint8_t* ibytes) {
        positions.resize(static_cast<std::size_t>(g.vertex_count) * 3);
        for (std::uint32_t v = 0; v < g.vertex_count; ++v)
            std::memcpy(positions.data() + static_cast<std::size_t>(v) * 3, vbytes + static_cast<std::size_t>(v) * stride + pos_offset, 12);
        indices.resize(g.index_count);
        if (g.index_type == rhi::IndexType::UInt16) {
            for (std::uint32_t i = 0; i < g.index_count; ++i) {
                std::uint16_t idx = 0;
                std::memcpy(&idx, ibytes + static_cast<std::size_t>(i) * sizeof(std::uint16_t), sizeof idx);
                indices[i] = idx;
            }
        } else {
            std::memcpy(indices.data(), ibytes, static_cast<std::size_t>(g.index_count) * sizeof(std::uint32_t));
        }
        return LodRead::Ready;
    };
    if (const std::uint8_t* mapped = pool_->mapped(g.page); mapped != nullptr) return extract(mapped + g.vertex_offset, mapped + g.index_offset);
    if (lod_index == 0 && m->geometry != nullptr && !m->geometry->positions.empty() && m->geometry->indices.size() >= 3) {
        positions = m->geometry->positions;
        indices = m->geometry->indices;
        return LodRead::Ready;
    }
    if (!g.vertices.valid() || !g.indices.valid()) return LodRead::None;
    if (rhi::drawn_memory(device_) == rhi::MemoryKind::Upload) {
        const bool same = g.vertices == g.indices;
        const auto* vb = static_cast<const std::uint8_t*>(device_.map(g.vertices));
        if (vb == nullptr) return LodRead::None;
        const auto* ib = same ? vb : static_cast<const std::uint8_t*>(device_.map(g.indices));
        const LodRead read = ib != nullptr ? extract(vb + g.vertex_offset, ib + g.index_offset) : LodRead::None;
        if (!same && ib != nullptr) device_.unmap(g.indices);
        device_.unmap(g.vertices);
        return read;
    }
    const std::uint64_t vertex_bytes = static_cast<std::uint64_t>(g.vertex_count) * stride, index_bytes = (g.index_bytes() + 3) & ~std::uint64_t{3};
    auto it = std::find_if(lod_copies_.begin(), lod_copies_.end(), [&](const LodCopy& c) { return c.mesh == mesh_index && c.lod == lod_index; });
    if (it == lod_copies_.end()) {
        LodCopy c{mesh_index, lod_index, device_.create_buffer({vertex_bytes + index_bytes, rhi::BufferUsage::CopyDest, rhi::MemoryKind::Readback, "mesh-read"}), 0, {}};
        rhi::CommandList* cl = c.readback.valid() ? device_.create_command_list(rhi::QueueType::Graphics, "mesh-read") : nullptr;
        if (cl == nullptr) { if (c.readback.valid()) device_.destroy(c.readback); return LodRead::None; }
        cl->begin();
        cl->copy_buffer(g.vertices, g.vertex_offset, c.readback, 0, vertex_bytes);
        cl->copy_buffer(g.indices, g.index_offset, c.readback, vertex_bytes, index_bytes);
        cl->end();
        rhi::CommandList* lists[] = {cl};
        const bool sent = device_.try_submit(rhi::QueueType::Graphics, lists, c.submit);
        device_.destroy_command_list(cl);
        if (!sent) { device_.destroy(c.readback); return LodRead::None; }
        c.ticket = device_.request_readback(c.readback);
        it = lod_copies_.insert(lod_copies_.end(), c);
    }
    if (whole && device_.completed_value(rhi::QueueType::Graphics) < it->submit) device_.wait(rhi::QueueType::Graphics, it->submit);
    if (device_.completed_value(rhi::QueueType::Graphics) < it->submit || !device_.readback_ready(it->ticket)) return LodRead::Pending;
    const auto* bytes = static_cast<const std::uint8_t*>(device_.map(it->readback));
    const LodRead read = bytes != nullptr ? extract(bytes, bytes + vertex_bytes) : LodRead::None;
    device_.unmap(it->readback);
    device_.destroy(it->readback);
    lod_copies_.erase(it);
    return read;
}

MeshHandle MeshStore::find(std::string_view key) const noexcept { const auto it = by_key_.find(key); return it == by_key_.end() ? 0 : it->second; }
std::uint32_t MeshStore::max_vertex_count() const noexcept { std::uint32_t n = 0; for (const Slot& s : slots_) for (const GpuLod& l : s.mesh.lods) n = std::max(n, l.vertex_count); return n; }

// ---- textures ----------------------------------------------------------------------

TextureStore::TextureStore(rhi::Device& device) : device_(device), reads_(std::make_shared<TextureReads>()) {
    rhi::SamplerDesc sd;
    sd.min = sd.mag = sd.mip = rhi::Filter::Linear;
    sd.u = sd.v = rhi::AddressMode::Repeat;
    sampler_ = device_.create_sampler(sd);
    sampler_index_ = device_.bindless_index(sampler_);
    sd.u = sd.v = sd.w = rhi::AddressMode::ClampToEdge;
    sd.name = "material-clamp";
    clamp_sampler_ = device_.create_sampler(sd);
    clamp_sampler_index_ = device_.bindless_index(clamp_sampler_);
    white_ = 0;  // the device's own white texture (rhi::create_device), shared by every store on it
}
TextureStore::~TextureStore() {
    release_chains();
    free_given_up();  // the loaders and their uploads ended before
    for (const Staged& s : staged_) device_.destroy(s.staging);
    for (const PoolStaging& s : staging_pool_) device_.destroy(s.buffer);
    for (const RegionBuffer& b : region_buffers_) if (b.buffer.valid()) device_.destroy(b.buffer);
    for (const FillTile& f : fill_tiles_) device_.destroy(f.buffer);
    for (const rhi::TextureHandle& t : textures_) if (shared_ == nullptr || shared_->leave(t, this)) device_.destroy(t);
    if (sampler_.valid()) device_.destroy(sampler_);
    if (clamp_sampler_.valid()) device_.destroy(clamp_sampler_);
    for (const CachedSampler& c : material_samplers_) if (c.handle.valid()) device_.destroy(c.handle);
    for (const auto& [key, smp] : samplers_) if (smp.first.valid()) device_.destroy(smp.first);
    for (const UploadList& u : upload_lists_) device_.destroy_command_list(u.list);
    for (const UploadList& u : recorded_lists_) device_.destroy_command_list(u.list);
}

// No CPU wait: the copies follow the upload batch, and the next graphics submit waits for them on the GPU (manual 15, "Texture uploads");
// a list is begun again once completed.
rhi::CommandList* TextureStore::begin_upload_list(std::string_view name) {
    const std::uint64_t done = device_.completed_value(rhi::QueueType::Graphics);
    rhi::CommandList* cl = nullptr;
    for (const UploadList& u : upload_lists_)
        if (u.value <= done) { cl = u.list; break; }
    if (cl == nullptr) {
        cl = device_.create_command_list(rhi::QueueType::Graphics, name);
        upload_lists_.push_back({cl, 0});
    }
    cl->begin();
    return cl;
}

std::uint64_t TextureStore::submit_upload_list(rhi::CommandList* list) {
    list->end();
    const std::uint64_t value = submit_copies(list);
    for (UploadList& u : upload_lists_)
        if (u.list == list) u.value = value;
    return value;
}

std::uint64_t TextureStore::submit_copies(rhi::CommandList* list) {
    rhi::wait_for_pause(device_);  // a refused copy would leave its texture without texels
    rhi::CommandList* lists[] = {list};
    const std::uint64_t value = device_.submit(rhi::QueueType::Graphics, lists);
    // the next graphics submit waits for these copies on the GPU: Metal orders a read through the bindless tables by no commit order
    device_.queue_wait(rhi::QueueType::Graphics, rhi::QueueType::Graphics, value);
    return value;
}

std::uint64_t TextureStore::submit_recorded_list(rhi::CommandList* list) {
    const std::uint64_t done = device_.completed_value(rhi::QueueType::Graphics);
    std::erase_if(recorded_lists_, [&](const UploadList& u) { if (u.value > done) return false; device_.destroy_command_list(u.list); return true; });
    const std::uint64_t value = submit_copies(list);
    recorded_lists_.push_back({list, value});
    return value;
}

std::uint32_t TextureStore::sampler(std::uint32_t filter, std::uint32_t wrap) {
    const std::uint32_t key = std::min(filter, 2u) * 4 + std::min(wrap, 3u);
    if (const auto it = samplers_.find(key); it != samplers_.end()) return it->second.second;
    rhi::SamplerDesc sd;
    // Point (nearest everything), Bilinear (linear, nearest mip), Trilinear (linear mips)
    sd.min = sd.mag = filter == 1 ? rhi::Filter::Nearest : rhi::Filter::Linear;
    sd.mip = filter == 2 ? rhi::Filter::Linear : rhi::Filter::Nearest;
    const rhi::AddressMode mode = wrap == 1 ? rhi::AddressMode::ClampToEdge : wrap == 2 ? rhi::AddressMode::MirrorRepeat : wrap == 3 ? rhi::AddressMode::MirrorOnce : rhi::AddressMode::Repeat;
    sd.u = sd.v = sd.w = mode;
    sd.name = "shadergraph-sampler";
    const rhi::SamplerHandle s = device_.create_sampler(sd);
    const std::uint32_t index = s.valid() ? device_.bindless_index(s) : rhi::kInvalidBindless;
    if (index == rhi::kInvalidBindless) {
        // the bindless sampler table is full: the state reads through the engine's sampler, reported once
        if (s.valid()) device_.destroy(s);
        ++refused_;
        core::emit(core::Severity::Error, "renderer", "shader graph sampler state refused by the device (bindless sampler table full): filter " + std::to_string(filter) + ", wrap " + std::to_string(wrap));
        samplers_[key] = {rhi::SamplerHandle{}, sampler_index_};
        return sampler_index_;
    }
    samplers_[key] = {s, index};
    return index;
}

rhi::SamplerDesc material_sampler_desc(const assets::SamplerSettings& s, const MaterialSamplerRule& rule) noexcept {
    rhi::SamplerDesc d;
    const bool point = s.filter == assets::TextureFilter::Point;
    d.min = d.mag = point ? rhi::Filter::Nearest : rhi::Filter::Linear;
    d.mip = s.filter == assets::TextureFilter::Trilinear ? rhi::Filter::Linear : rhi::Filter::Nearest;
    auto address = [](assets::TextureWrap w) {
        switch (w) {
            case assets::TextureWrap::Clamp: return rhi::AddressMode::ClampToEdge;
            case assets::TextureWrap::Mirror: return rhi::AddressMode::MirrorRepeat;
            case assets::TextureWrap::MirrorOnce: return rhi::AddressMode::MirrorOnce;
            default: return rhi::AddressMode::Repeat;
        }
    };
    d.u = address(s.wrap_u);
    d.v = address(s.wrap_v);
    d.w = address(s.wrap_w);
    d.max_anisotropy = static_cast<float>(assets::effective_anisotropy(s, rule.filtering));
    d.mip_lod_bias = rule.lod_bias ? s.mip_bias : 0.0f;
    if (rule.mip0) { d.lod_max = 0.0f; d.max_anisotropy = 1.0f; }  // no texel depends on the quad's derivatives
    d.name = "material";
    return d;
}

// One material sampler under the store's rule; false (reported once) when the bindless sampler table is full.
bool TextureStore::make_material_sampler(const assets::SamplerSettings& settings, std::string_view texture, CachedSampler& out) {
    out = CachedSampler{settings, rule_, device_.create_sampler(material_sampler_desc(settings, rule_)), sampler_index_, false};
    const std::uint32_t index = out.handle.valid() ? device_.bindless_index(out.handle) : rhi::kInvalidBindless;
    if (index != rhi::kInvalidBindless) { out.index = index; return true; }
    if (out.handle.valid()) device_.destroy(out.handle);
    out.handle = {};
    out.refused = true;
    ++refused_;
    const std::string message = "material sampler refused by the device (bindless sampler table full) for texture " + std::string(texture.empty() ? std::string_view("(none)") : texture) + ": filter " + std::string(assets::texture_filter_name(settings.filter)) +
                                ", aniso level " + std::to_string(settings.aniso) + " (" + std::string(assets::anisotropic_filtering_name(rule_.filtering)) + ": " + std::to_string(assets::effective_anisotropy(settings, rule_.filtering)) + "), mip bias " + std::to_string(settings.mip_bias) +
                                ", wrap " + std::string(assets::texture_wrap_name(settings.wrap_u)) + " " + std::string(assets::texture_wrap_name(settings.wrap_v)) + " " + std::string(assets::texture_wrap_name(settings.wrap_w));
    core::emit(core::Severity::Error, "renderer", message);
    return false;
}

rhi::SamplerHandle TextureStore::sampler_handle(std::uint32_t index) const noexcept {
    if (index == sampler_index_) return sampler_;
    if (index == clamp_sampler_index_) return clamp_sampler_;
    for (const CachedSampler& c : material_samplers_) if (c.index == index && c.handle.valid()) return c.handle;
    for (const auto& [key, smp] : samplers_) if (smp.second == index && smp.first.valid()) return smp.first;
    return {};
}

std::uint32_t TextureStore::material_sampler(const assets::SamplerSettings& settings, std::string_view texture) {
    for (const CachedSampler& c : material_samplers_) if (c.settings == settings) return c.index;
    // a refused state reads through the engine's sampler (trilinear, repeat) and stays in the cache, so it is reported once
    CachedSampler c;
    (void)make_material_sampler(settings, texture, c);
    material_samplers_.push_back(c);
    return c.index;
}

std::vector<std::array<std::uint32_t, 2>> TextureStore::set_sampler_rule(const MaterialSamplerRule& rule, std::span<const std::uint32_t> in_use) {
    std::vector<std::array<std::uint32_t, 2>> remap;
    if (rule == rule_) return remap;
    rule_ = rule;
    std::vector<CachedSampler> old;
    old.swap(material_samplers_);
    // states no material uses leave first; the device frees their table entries past the frames in flight
    for (const CachedSampler& c : old) if (c.handle.valid() && !std::binary_search(in_use.begin(), in_use.end(), c.index)) device_.destroy(c.handle);
    for (const CachedSampler& c : old) {
        if (c.refused || !std::binary_search(in_use.begin(), in_use.end(), c.index)) continue;
        if (c.rule == rule) { material_samplers_.push_back(c); continue; }  // already under this rule
        // the new sampler is made while the old one still holds its index, so the two never share one
        CachedSampler made;
        if (make_material_sampler(c.settings, "(a material's texture, sampler rule change)", made)) {
            material_samplers_.push_back(made);
            remap.push_back({c.index, made.index});
            device_.destroy(c.handle);
        } else material_samplers_.push_back(c);  // no room: the state keeps its sampler of the previous rule (reported), the next change retries
    }
    return remap;
}

std::uint32_t TextureStore::fallback_flat_normal() {
    if (fallback_flat_normal_ != 0) return fallback_flat_normal_;
    TouchLog* saved = touch_log_;
    touch_log_ = nullptr;
    const std::uint8_t px[4] = {128, 128, 255, 255};
    fallback_flat_normal_ = add_rgba8("$jage-fallback-flat-normal", 1, 1, px, false, rhi::BindlessResidency::Global);
    touch_log_ = saved;
    return fallback_flat_normal_;
}

std::uint32_t TextureStore::fallback_white() {
    if (fallback_white_ != 0) return fallback_white_;
    TouchLog* saved = touch_log_;
    touch_log_ = nullptr;
    const std::uint8_t px[4] = {255, 255, 255, 255};
    fallback_white_ = add_rgba8("$jage-fallback-white", 1, 1, px, false, rhi::BindlessResidency::Global);
    touch_log_ = saved;
    return fallback_white_;
}

std::uint32_t TextureStore::fallback_mid_grey() {
    if (fallback_mid_grey_ != 0) return fallback_mid_grey_;
    TouchLog* saved = touch_log_;
    touch_log_ = nullptr;
    const std::uint8_t px[4] = {128, 128, 128, 255};
    fallback_mid_grey_ = add_rgba8("$jage-fallback-mid-grey", 1, 1, px, false, rhi::BindlessResidency::Global);
    touch_log_ = saved;
    return fallback_mid_grey_;
}

std::uint32_t TextureStore::fallback_white_array() {
    if (fallback_white_array_ != 0) return fallback_white_array_;
    TouchLog* saved = touch_log_;
    touch_log_ = nullptr;
    assets::Image white;
    white.width = white.height = 1;
    white.format = assets::PixelFormat::RGBA8;
    white.pixels = {255, 255, 255, 255};
    const assets::Image layers[] = {white};
    fallback_white_array_ = add_array("$jage-fallback-white-array", layers, false, {}, assets::TextureRole::Color, rhi::BindlessResidency::Global);
    touch_log_ = saved;
    return fallback_white_array_;
}

std::uint32_t TextureStore::fallback_white_cube() {
    if (fallback_white_cube_ != 0) return fallback_white_cube_;
    TouchLog* saved = touch_log_;
    touch_log_ = nullptr;
    assets::Image white;
    white.width = white.height = 1;
    white.format = assets::PixelFormat::RGBA8;
    white.pixels = {255, 255, 255, 255};
    fallback_white_cube_ = add_cube("$jage-fallback-white-cube", {white, white, white, white, white, white}, rhi::BindlessResidency::Global);
    touch_log_ = saved;
    return fallback_white_cube_;
}

std::uint32_t TextureStore::fallback_white_volume() {
    if (fallback_white_volume_ != 0) return fallback_white_volume_;
    TouchLog* saved = touch_log_;
    touch_log_ = nullptr;
    const std::uint8_t px[4] = {255, 255, 255, 255};
    fallback_white_volume_ = add_volume("$jage-fallback-white-volume", 1, 1, 1, px, false, rhi::BindlessResidency::Global);
    touch_log_ = saved;
    return fallback_white_volume_;
}

namespace {
TextureMean mean_of(std::span<const assets::Image> tops) {
    TextureMean m;
    assets::texture_mean(tops, m.rgba);
    m.known = true;
    return m;
}
// The container's mean; an older container or a producer without one: the top level's, decoded on the CPU (a cube's stays unknown)
TextureMean mean_of_blob(const assets::TextureBlob& blob) {
    TextureMean m;
    const bool pair = blob.format == rhi::Format::BC5Unorm || blob.format == rhi::Format::EacRg11Unorm;
    if (blob.has_mean && !(pair && blob.mean[2] <= 0)) { std::memcpy(m.rgba, blob.mean, sizeof m.rgba); m.known = true; return m; }
    if (blob.faces != 1 || blob.mips.empty() || !assets::texture_format_decodable(blob.format)) return m;
    assets::Image top;
    std::string error;
    if (!assets::decode_texture(blob.format, blob.mips[0].width, blob.mips[0].height, blob.mips[0].bytes, top, error)) return m;
    top.srgb = blob.srgb;
    // a normal's two channels: each texel's z goes into the mean, or a bumpy map would seem to lean less than it does
    if (pair && top.format == assets::PixelFormat::RGBA8) for (std::size_t i = 0; i + 3 < top.pixels.size(); i += 4) {
        const float x = static_cast<float>(top.pixels[i]) / 127.5f - 1, y = static_cast<float>(top.pixels[i + 1]) / 127.5f - 1;
        top.pixels[i + 2] = core::saturate_cast<std::uint8_t>(std::round((std::sqrt(std::max(0.0f, 1 - x * x - y * y)) + 1) * 127.5f));
    }
    return mean_of(std::span<const assets::Image>(&top, 1));
}
TextureMean mean_of_layer(const assets::TextureBlob& blob) {
    TextureMean m = mean_of_blob(blob);
    m.height_span = assets::channel_span(blob, 2);
    return m;
}
}  // namespace

void TextureStore::keep_means(std::uint32_t index, std::vector<TextureMean> means) {
    if (index == 0) return;
    means_[index] = std::move(means);
    ++mean_revision_;
}

TextureMean TextureStore::mean(std::uint32_t index, std::uint32_t slice) const noexcept {
    TextureMean white;
    if (index == 0) { white.known = true; return white; }
    const auto it = means_.find(index);
    if (it == means_.end() || it->second.empty()) return white;
    return it->second[std::min<std::size_t>(slice, it->second.size() - 1)];
}

std::uint32_t TextureStore::add_rgba8(std::string_view key, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> rgba, bool srgb, rhi::BindlessResidency residency) {
    if (const std::uint32_t existing = find_offered(key)) return existing;
    rhi::TextureDesc td;
    td.width = width; td.height = height;
    td.format = srgb ? rhi::Format::RGBA8Srgb : rhi::Format::RGBA8Unorm;
    td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
    td.residency = residency;
    td.name = "renderer-texture";
    td.upload_state = rhi::ResourceState::CopyDest;  // fresh_: the store moves it to ShaderRead itself
    const rhi::TextureHandle t = device_.create_texture(td, rgba);
    if (!t.valid()) return 0;
    textures_.push_back(t);
    fresh_.push_back(t);
    const std::uint32_t index = device_.bindless_index(t);
    rhi::note_object("texture upload", key);
    by_key_.set(key, index, texture_format_channels(td.format));
    key_by_index_[index] = std::string(key);
    descs_[std::string(key)] = {t, td};
    touched(key, true);
    sizes_[std::string(key)] = {width, height};
    mip_counts_[std::string(key)] = 1;
    descs_[std::string(key)] = {t, td};
    image_bytes_by_key_[std::string(key)] = rgba.size();
    image_bytes_ += rgba.size();
    if (!mean_supplied_) {
        TextureMean m;
        assets::texture_mean_rgba8(rgba, srgb, m.rgba);
        m.known = true;
        keep_means(index, {m});
    }
    return index;
}

std::uint32_t TextureStore::add_blob(std::string_view key, const assets::TextureBlob& blob) {
    if (const std::uint32_t existing = find(key)) return existing;
    if (blob.mips.empty()) return 0;
    if (blob.faces == 6) {
        // a cube: each face's mip 0, decoded (BC6H to RGBA32F, the rest to RGBA8)
        const std::size_t per_face = blob.mips.size() / 6;
        std::array<assets::Image, 6> faces;
        std::string error;
        for (std::size_t f = 0; f < 6; ++f) {
            const assets::TextureMip& m = blob.mips[f * per_face];
            if (blob.format == rhi::Format::RGBA8Unorm || blob.format == rhi::Format::RGBA8Srgb) { faces[f].width = m.width; faces[f].height = m.height; faces[f].format = assets::PixelFormat::RGBA8; faces[f].srgb = blob.format == rhi::Format::RGBA8Srgb; faces[f].pixels = m.bytes; }
            else if (!assets::decode_texture(blob.format, m.width, m.height, m.bytes, faces[f], error)) return 0;
        }
        mean_supplied_ = true;
        const std::uint32_t cube = add_cube(key, faces);
        mean_supplied_ = false;
        keep_means(cube, {mean_of_blob(blob)});
        return cube;
    }
    TextureLevels levels;
    if (!decoded_levels(blob, levels)) return 0;
    return add_levels(key, levels);
}

namespace {
bool is_unorm16_format(rhi::Format f) noexcept { return f == rhi::Format::R16Unorm || f == rhi::Format::RG16Unorm || f == rhi::Format::RGBA16Unorm; }

// RGBA32F rows of an intermediate image (sRGB decoded), the layout RGBA32Float textures take
std::vector<std::uint8_t> to_rgba32f(const assets::Image& img) {
    if (img.format == assets::PixelFormat::RGBA32F && !img.srgb) return img.pixels;
    assets::Image f;
    assets::convert(img, assets::PixelFormat::RGBA32F, f);
    if (img.srgb) { auto* px = reinterpret_cast<float*>(f.pixels.data()); for (std::size_t i = 0; i < f.pixels.size() / 4; ++i) if (i % 4 != 3) px[i] = assets::srgb_to_linear(px[i]); }
    return f.pixels;
}

std::vector<std::uint8_t> to_rgba16f(const assets::Image& img) {
    const std::vector<std::uint8_t> f = to_rgba32f(img);
    std::vector<std::uint8_t> out(f.size() / 2);
    for (std::size_t i = 0; i < f.size() / 4; ++i) {
        float v = 0;
        std::memcpy(&v, f.data() + i * 4, 4);
        const std::uint16_t h = assets::half_from_float(v);
        std::memcpy(out.data() + i * 2, &h, 2);
    }
    return out;
}

// Packs an image into R16Unorm (2 B), RG16Unorm (4 B) or RGBA16Unorm (8 B) texels with zero precision loss on RGBA16.
std::vector<std::uint8_t> pack_unorm16(const assets::Image& img, rhi::Format format) {
    assets::Image tmp;
    const assets::Image* src = &img;
    if (img.format != assets::PixelFormat::RGBA16) { assets::convert(img, assets::PixelFormat::RGBA16, tmp); src = &tmp; }
    if (format == rhi::Format::RGBA16Unorm) return src->pixels;
    const std::size_t ch = format == rhi::Format::R16Unorm ? 1 : 2;
    const std::size_t texels = static_cast<std::size_t>(src->width) * src->height;
    std::vector<std::uint8_t> out(texels * ch * 2);
    for (std::size_t i = 0; i < texels; ++i) std::memcpy(out.data() + i * ch * 2, src->pixels.data() + i * 8, ch * 2);
    return out;
}

// Converts raw R16Unorm, RG16Unorm or RGBA16Unorm mip bytes to RGBA16Float for devices without 16-bit UNORM linear filtering.
std::vector<std::uint8_t> unorm16_blob_to_rgba16f(rhi::Format fmt, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> bytes) {
    const std::size_t texels = static_cast<std::size_t>(width) * height;
    const std::size_t ch = fmt == rhi::Format::R16Unorm ? 1 : fmt == rhi::Format::RG16Unorm ? 2 : 4;
    std::vector<std::uint8_t> out(texels * 8);
    constexpr std::uint16_t kZero = 0, kOne = 0x3C00u;
    for (std::size_t i = 0; i < texels; ++i) {
        std::uint16_t q[4] = {0, 0, 0, 65535};
        std::memcpy(q, bytes.data() + i * ch * 2, ch * 2);
        std::uint16_t h[4] = {assets::half_from_float(static_cast<float>(q[0]) / 65535.0f), kZero, kZero, kOne};
        if (ch == 1) { h[1] = h[2] = h[0]; }
        else if (ch == 2) { h[1] = assets::half_from_float(static_cast<float>(q[1]) / 65535.0f); }
        else {
            h[1] = assets::half_from_float(static_cast<float>(q[1]) / 65535.0f);
            h[2] = assets::half_from_float(static_cast<float>(q[2]) / 65535.0f);
            h[3] = assets::half_from_float(static_cast<float>(q[3]) / 65535.0f);
        }
        std::memcpy(out.data() + i * 8, h, 8);
    }
    return out;
}
}  // namespace

rhi::Format TextureStore::resolve_unorm16_format(rhi::Format format) {
    if (!is_unorm16_format(format)) return format;
    if (device_.supports_format(format, rhi::TextureUsage::Sampled | rhi::TextureUsage::SampledLinear)) return format;
    if (unorm16_fallback_warned_.insert(format).second)
        core::emit(core::Severity::Warning, "renderer", "device does not support linear filtering for " + std::string(rhi::format_name(format)) + "; falling back to rgba16-float");
    return rhi::Format::RGBA16Float;
}

namespace {
bool native_chain(const rhi::Device& device, const assets::TextureBlob& blob, std::uint32_t mips, std::uint32_t usage) {
    if (!device.supports_format(blob.format, usage)) return false;
    if (device.capabilities().backend != rhi::Backend::WebGpu || !rhi::format_is_compressed(blob.format)) return true;
    const auto bw = rhi::format_block_width(blob.format), bh = rhi::format_block_height(blob.format);
    // Any level the texture limit can promote to the base needs whole blocks.
    for (std::uint32_t i = 0; i < mips; ++i) {
        const auto& level = blob.mips[i];
        if (i > 0 && (level.width < 4 || level.height < 4)) break;
        if (level.width % bw != 0 || level.height % bh != 0) return false;
    }
    return true;
}
}  // namespace

// The device's own form of a derivation: its blocks where it samples them whole, 16-bit texels it does not filter as half floats, else decoded.
bool TextureStore::levels_of(const assets::TextureBlob& blob, TextureLevels& out) const {
    if (blob.mips.empty() || blob.faces != 1 || blob.width == 0 || blob.height == 0) return false;
    // the levels with whole blocks: BC ends above its first level below 4 texels, ASTC and ETC2/EAC take partial blocks at any level; a chain that breaks earlier decodes
    const bool compressed = rhi::format_is_compressed(blob.format);
    const bool partial_ok = rhi::format_is_astc(blob.format) || rhi::format_is_etc2(blob.format);
    std::uint32_t mips = static_cast<std::uint32_t>(blob.mips.size());
    for (std::uint32_t m = 0; m < mips; ++m) {
        if (blob.mips[m].width != std::max(1u, blob.width >> m) || blob.mips[m].height != std::max(1u, blob.height >> m)) return false;
        if (!compressed || partial_ok || (blob.mips[m].width % 4 == 0 && blob.mips[m].height % 4 == 0)) continue;
        mips = blob.mips[m].width >= 4 && blob.mips[m].height >= 4 ? 0 : m;
        break;
    }
    out = {};
    const bool unorm16 = is_unorm16_format(blob.format);
    const std::uint32_t usage = unorm16 ? (rhi::TextureUsage::Sampled | rhi::TextureUsage::SampledLinear) : rhi::TextureUsage::Sampled;
    out.origin.native = mips > 0 && native_chain(device_, blob, mips, usage);
    if (out.origin.native || (mips > 0 && unorm16)) {
        rhi::TextureDesc& td = out.full;
        td.width = blob.width; td.height = blob.height;
        td.mips = mips;
        td.format = out.origin.native ? blob.format : rhi::Format::RGBA16Float;
        td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
        td.residency = rhi::BindlessResidency::Window;
        td.name = "renderer-texture-derived";
        out.skip = mip_skip(blob.width, blob.height, mips);
        if (!out.origin.native) {
            out.origin.unfiltered = blob.format;
            for (std::uint32_t m = 0; m < mips; ++m) out.made.push_back(unorm16_blob_to_rgba16f(blob.format, blob.mips[m].width, blob.mips[m].height, blob.mips[m].bytes));
        }
        for (std::uint32_t m = 0; m < mips; ++m) out.levels.push_back(out.origin.native ? Bytes(blob.mips[m].bytes) : Bytes(out.made[m]));
        out.means = {mean_of_blob(blob)};
    } else if (!decoded_levels(blob, out)) {
        return false;
    }
    out.origin.derived = true;
    for (const assets::TextureMip& m : blob.mips) out.origin.source_bytes += m.bytes.size();
    return true;
}

bool TextureStore::levels_of(std::span<const assets::Image> mips, TextureLevels& out) const {
    if (mips.empty() || !image_levels(mips, mip_skip(mips[0].width, mips[0].height, mips.size()), out)) return false;
    out.means = {mean_of(mips.first(1))};
    return true;
}

// A derivation's mips, block-compressed ones decoded (RGBA8, BC6H to RGBA32F); the levels the limit leaves out stay compressed where the rest is RGBA8.
bool TextureStore::decoded_levels(const assets::TextureBlob& blob, TextureLevels& out) const {
    out = {};
    const std::size_t count = blob.mips.size();
    const std::uint32_t skip = mip_skip(blob.mips[0].width, blob.mips[0].height, count);
    std::vector<assets::Image> images(count);
    std::string error;
    const auto decode = [&](std::size_t m) { return assets::decode_texture(blob.format, blob.mips[m].width, blob.mips[m].height, blob.mips[m].bytes, images[m], error); };
    if (!decode(skip)) return false;
    const bool blocks = skip > 0 && rhi::format_block_width(blob.format) > 1 && images[skip].format == assets::PixelFormat::RGBA8;
    for (std::size_t m = blocks ? skip + 1 : 0; m < count; ++m) if (m != skip && !decode(m)) return false;
    if (blocks) {
        rhi::TextureDesc& td = out.full;
        td.width = blob.mips[0].width; td.height = blob.mips[0].height;
        td.mips = static_cast<std::uint32_t>(count);
        td.format = images[skip].srgb ? rhi::Format::RGBA8Srgb : rhi::Format::RGBA8Unorm;
        td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
        td.residency = rhi::BindlessResidency::Window;
        td.name = "renderer-texture-mips";
        out.skip = skip;
        out.spilled_as = blob.format;
        out.made.resize(count);
        for (std::size_t m = skip; m < count; ++m) out.made[m] = std::move(images[m].pixels);
        for (std::size_t m = 0; m < count; ++m) out.levels.push_back(m < skip ? Bytes(blob.mips[m].bytes) : Bytes(out.made[m]));
    } else if (!image_levels(images, skip, out)) {
        return false;
    } else if (out.made.empty()) {
        // image_levels borrows RGBA8 pixels. Keep the decoded storage with its views.
        out.made.reserve(count);
        for (assets::Image& image : images) out.made.push_back(std::move(image.pixels));
    }
    out.means = {mean_of_blob(blob)};
    for (std::size_t m = skip; m < count; ++m) out.origin.decoded_bytes += std::uint64_t{blob.mips[m].width} * blob.mips[m].height * 4;
    return true;
}

bool TextureStore::decode_level(LevelFile& f) {
    if (is_unorm16_format(f.decode)) {
        if (!assets::texture_mip_valid(f.decode, f.width, f.height, f.bytes.size())) return false;
        f.bytes = unorm16_blob_to_rgba16f(f.decode, f.width, f.height, f.bytes);
        return true;
    }
    assets::Image image;
    std::string error;
    if (!assets::decode_texture(f.decode, f.width, f.height, f.bytes, image, error)) return false;
    f.bytes = std::move(image.pixels);
    return true;
}

std::uint32_t TextureStore::add_levels(std::string_view key, const TextureLevels& from, std::shared_ptr<const assets::TextureHead> source) {
    if (from.origin.unfiltered != rhi::Format::Unknown) (void)resolve_unorm16_format(from.origin.unfiltered);  // says it once a format
    const bool rgba8 = from.full.format == rhi::Format::RGBA8Unorm || from.full.format == rhi::Format::RGBA8Srgb;
    mean_supplied_ = true;
    const std::uint32_t index = from.full.mips == 1 && rgba8 && !from.origin.native ? add_rgba8(key, from.full.width, from.full.height, from.levels[0], from.full.format == rhi::Format::RGBA8Srgb, from.full.residency)
                                                                                  : upload_chain(key, from.full, from.levels, from.skip, from.spilled_as, std::move(source));
    mean_supplied_ = false;
    keep_means(index, from.means);
    return index;
}

std::uint32_t TextureStore::add_derived(std::string_view key, const assets::TextureBlob& blob, std::shared_ptr<const assets::TextureHead> source) {
    if (const std::uint32_t existing = find_offered(key)) return existing;
    TextureLevels levels;
    if (!levels_of(blob, levels)) return 0;
    const std::uint32_t index = add_levels(key, levels, std::move(source));
    note_origin(index, levels.origin);
    return index;
}

void TextureStore::note_origin(std::uint32_t index, const TextureOrigin& origin) {
    if (index == 0 || !origin.derived) return;
    ++(origin.native ? derived_stats_.native : derived_stats_.decoded);
    derived_stats_.decoded_bytes += origin.decoded_bytes;
    ++derived_stats_.bound;
    derived_stats_.bytes += origin.source_bytes;
}

// Creates the texture and copies every layer's mips through a staging buffer; the layers end in CopyDest.
// The mip limit: the top levels a chain leaves out at bind, down to a smallest top of 4 texels.
std::uint32_t TextureStore::mip_skip_at(std::uint32_t limit, std::uint32_t width, std::uint32_t height, std::size_t mips) noexcept {
    return assets::mip_skip_at(limit, width, height, static_cast<std::uint32_t>(mips));
}

std::uint32_t TextureStore::upload(std::string_view key, const rhi::TextureDesc& desc, std::span<const Bytes> layers) {
    std::vector<Sub> subs;
    const std::uint64_t total = staging_layout(desc, layers.size(), subs);
    if (!levels_whole(desc, layers, subs)) return 0;
    std::uint64_t bytes = 0;
    for (const Bytes& level : layers) bytes += level.size();
    rhi::TextureDesc made = desc;
    const bool share = shared_ != nullptr && bytes >= kSharedFrom;
    std::uint64_t content = 0;
    if (share) {
        made.usage |= rhi::TextureUsage::CopySource;  // own_texture copies it
        for (const Bytes& level : layers) content = SharedContent::content_of(content, level);
        rhi::TextureHandle held;
        if (const std::uint32_t index = shared_->take(content, made, this, held); index != rhi::kInvalidBindless) return bind_upload(key, held, made, bytes, index, false);
    }
    std::uint64_t submit = 0;
    const auto t = copy_texture(made, layers, subs, total, share, submit);
    if (!t.valid()) return 0;
    return bind_upload(key, t, made, bytes, share ? shared_->keep(content, made, this, t, submit) : rhi::kInvalidBindless, !share);
}

rhi::TextureHandle TextureStore::copy_texture(const rhi::TextureDesc& desc, std::span<const Bytes> layers, std::span<const Sub> subs,
                                              std::uint64_t total, bool readable, std::uint64_t& submit) {
    const rhi::TextureHandle t = device_.create_texture(desc);
    if (!t.valid()) return {};
    const StagingSlice slice = acquire_staging(total);
    if (slice.index == staging_pool_.size()) { device_.destroy(t); return {}; }
    fill_staging(slice, desc, layers, subs, total);
    rhi::CommandList* cl = begin_upload_list("texture-upload");
    record_copies(*cl, t, staging_pool_[slice.index].buffer, subs, rhi::ResourceState::Common, readable ? rhi::ResourceState::ShaderRead : rhi::ResourceState::CopyDest, slice.offset);
    submit = submit_upload_list(cl);
    staging_pool_[slice.index].value = std::max(staging_pool_[slice.index].value, submit);
    return t;
}

std::uint32_t TextureStore::bind_upload(std::string_view key, rhi::TextureHandle t, const rhi::TextureDesc& desc, std::uint64_t bytes, std::uint32_t index, bool fresh) {
    textures_.push_back(t);
    if (fresh) fresh_.push_back(t);
    if (index == rhi::kInvalidBindless) index = device_.bindless_index(t);
    rhi::note_object("texture upload", key);
    by_key_.set(key, index, texture_format_channels(desc.format));
    key_by_index_[index] = std::string(key);
    touched(key, true);
    sizes_[std::string(key)] = {desc.width, desc.height};
    mip_counts_[std::string(key)] = desc.mips;
    descs_[std::string(key)] = {t, desc};
    image_bytes_by_key_[std::string(key)] = bytes;
    image_bytes_ += bytes;
    if (cover(key) != nullptr) covered_.emplace_back(key);
    return index;
}

std::uint64_t TextureStore::staging_layout(const rhi::TextureDesc& desc, std::size_t levels, std::vector<Sub>& subs) {
    subs.clear();
    std::uint64_t total = 0;
    // a block-compressed format counts in blocks (4x4 for BC, the footprint for ASTC): `width` and `height` of a sub are its blocks per row and block rows
    const std::uint32_t bw = rhi::format_block_width(desc.format), bh = rhi::format_block_height(desc.format);
    for (std::size_t i = 0; i < levels; ++i) {
        const std::uint32_t mip = static_cast<std::uint32_t>(i % desc.mips), layer = static_cast<std::uint32_t>(i / desc.mips);
        const std::uint32_t w = (std::max(1u, desc.width >> mip) + bw - 1) / bw, h = (std::max(1u, desc.height >> mip) + bh - 1) / bh;
        const std::uint32_t pitch = (w * rhi::format_bytes_per_block(desc.format) + 255u) & ~255u;
        subs.push_back(Sub{total, pitch, w, h, layer, mip, desc.type == rhi::TextureType::Texture3D});
        total += ((static_cast<std::uint64_t>(pitch) * h) + 511u) & ~std::uint64_t{511u};
    }
    return total;
}

namespace {
// Size classes of the texture store's staging pool: 64 KiB and 256 KiB below 1 MiB, then powers of two above 1 MiB.
std::uint64_t staging_class_size(std::uint64_t need) noexcept {
    if (need <= (std::uint64_t{64} << 10)) return std::uint64_t{64} << 10;
    if (need <= (std::uint64_t{256} << 10)) return std::uint64_t{256} << 10;
    std::uint64_t size = std::uint64_t{1} << 20;
    while (size < need) size *= 2;
    return size;
}
}  // namespace

TextureStore::StagingSlice TextureStore::acquire_staging(std::uint64_t bytes) {
    const std::uint64_t need = (std::max<std::uint64_t>(bytes, 1) + kStagingAlign - 1) & ~(kStagingAlign - 1);
    const std::uint64_t size = staging_class_size(need);
    constexpr std::uint64_t kPackMax = std::uint64_t{256} << 10;
    for (;;) {
        const std::uint64_t done = device_.completed_value(rhi::QueueType::Graphics);
        std::size_t pack = staging_pool_.size();
        std::size_t best = staging_pool_.size(), oldest = staging_pool_.size(), smallest_free = staging_pool_.size();
        for (std::size_t i = 0; i < staging_pool_.size(); ++i) {
            PoolStaging& s = staging_pool_[i];
            if (s.value <= done) {
                s.used = 0;
                s.value = 0;
                // small uploads (<= 256 KiB) take only small-class free buffers so they never strand a large buffer and keep packing
                if (s.size >= need && (need > kPackMax || s.size <= kPackMax) && (best == staging_pool_.size() || s.size < staging_pool_[best].size)) best = i;
                if (smallest_free == staging_pool_.size() || s.size < staging_pool_[smallest_free].size) smallest_free = i;
            } else {
                // pack in-flight uploads into the small classes (<= 256 KiB) only so a small upload never extends a large buffer's hold
                if (s.size <= kPackMax && s.size - s.used >= need) {
                    const std::uint64_t rem = s.size - s.used;
                    if (pack == staging_pool_.size() || s.size < staging_pool_[pack].size ||
                        (s.size == staging_pool_[pack].size && rem < staging_pool_[pack].size - staging_pool_[pack].used))
                        pack = i;
                }
                if (oldest == staging_pool_.size() || s.value < staging_pool_[oldest].value) oldest = i;
            }
        }
        if (pack != staging_pool_.size()) {
            const std::uint64_t offset = staging_pool_[pack].used;
            staging_pool_[pack].used += need;
            ++staging_stats_.uploads;
            return {pack, offset};
        }
        if (best != staging_pool_.size()) {
            staging_pool_[best].used = need;
            ++staging_stats_.uploads;
            return {best, 0};
        }
        if (staging_pool_.empty() || staging_stats_.bytes + size <= kStagingCap) {
            rhi::BufferDesc bd;
            bd.size = size;
            bd.memory = rhi::MemoryKind::Upload;
            bd.usage = rhi::BufferUsage::CopySource;
            bd.name = "texture-staging-reused";
            const rhi::BufferHandle b = device_.create_buffer(bd);
            if (!b.valid()) return {staging_pool_.size(), 0};
            staging_pool_.push_back(PoolStaging{b, size, need, 0});
            staging_stats_.bytes += size;
            staging_stats_.peak = std::max(staging_stats_.peak, staging_stats_.bytes);
            ++staging_stats_.buffers;
            ++staging_stats_.uploads;
            if (size > kStagingCap) ++staging_stats_.over_cap;
            return {staging_pool_.size() - 1, 0};
        }
        if (smallest_free != staging_pool_.size()) {
            // free buffers exist but none fits the class: drop the smallest to make room without waiting
            device_.destroy(staging_pool_[smallest_free].buffer);
            staging_stats_.bytes -= staging_pool_[smallest_free].size;
            staging_pool_.erase(staging_pool_.begin() + static_cast<std::ptrdiff_t>(smallest_free));
            continue;
        }
        if (oldest != staging_pool_.size()) {
            // over the cap: the oldest copy still running is waited for, then its buffer is free
            ++staging_stats_.waits;
            device_.wait(rhi::QueueType::Graphics, staging_pool_[oldest].value);
            continue;
        }
    }
}

bool TextureStore::levels_whole(const rhi::TextureDesc& desc, std::span<const Bytes> levels, std::span<const Sub> subs) noexcept {
    const std::uint32_t bpb = rhi::format_bytes_per_block(desc.format);
    for (std::size_t i = 0; i < levels.size(); ++i) if (levels[i].size() < static_cast<std::size_t>(subs[i].width) * bpb * subs[i].height) return false;
    return levels.size() == subs.size();
}

void TextureStore::write_levels(std::uint8_t* to, const rhi::TextureDesc& desc, std::span<const Bytes> levels, std::span<const Sub> subs) {
    const std::uint32_t bpb = rhi::format_bytes_per_block(desc.format);
    for (std::size_t i = 0; i < levels.size() && i < subs.size(); ++i) {
        const Sub& s = subs[i];
        const std::size_t row = static_cast<std::size_t>(s.width) * bpb;
        for (std::uint32_t y = 0; y < s.height; ++y) std::memcpy(to + s.offset + static_cast<std::size_t>(y) * s.pitch, levels[i].data() + static_cast<std::size_t>(y) * row, row);
    }
}

void TextureStore::fill_staging(StagingSlice slice, const rhi::TextureDesc& desc, std::span<const Bytes> layers, std::span<const Sub> subs, std::uint64_t bytes) {
    auto* base = static_cast<std::uint8_t*>(device_.map(staging_pool_[slice.index].buffer));
    if (base == nullptr) return;
    std::memset(base + slice.offset, 0, static_cast<std::size_t>(bytes));
    write_levels(base + slice.offset, desc, layers, subs);
    device_.unmap(staging_pool_[slice.index].buffer);
}

rhi::BufferHandle TextureStore::make_staging(const rhi::TextureDesc& desc, std::span<const Bytes> layers, std::vector<Sub>& subs) {
    const std::uint64_t total = staging_layout(desc, layers.size(), subs);
    std::vector<std::uint8_t> joined(static_cast<std::size_t>(total), 0);
    write_levels(joined.data(), desc, layers, subs);
    rhi::BufferDesc bd;
    bd.size = joined.size();
    bd.memory = rhi::MemoryKind::Upload;
    bd.usage = rhi::BufferUsage::CopySource;
    bd.name = "texture-staging";
    return device_.create_buffer(bd, joined);
}

void TextureStore::record_copies(rhi::CommandList& cl, rhi::TextureHandle t, rhi::BufferHandle staging, std::span<const Sub> subs, rhi::ResourceState before, rhi::ResourceState after, std::uint64_t base_offset) {
    if (before != rhi::ResourceState::CopyDest) { const rhi::TextureBarrier to_copy[] = {{t, before, rhi::ResourceState::CopyDest}}; cl.barrier(to_copy, {}); }
    for (const Sub& s : subs) {
        rhi::TextureRegion region;
        region.mip = s.mip;
        if (s.slice) { region.z = s.layer; region.width = s.width; region.height = s.height; region.depth = 1; }
        else region.layer = s.layer;
        cl.copy_buffer_to_texture(staging, base_offset + s.offset, s.pitch, t, region);
    }
    if (after != rhi::ResourceState::CopyDest) { const rhi::TextureBarrier to_after[] = {{t, rhi::ResourceState::CopyDest, after}}; cl.barrier(to_after, {}); }
}

bool TextureStore::stage(rhi::TextureHandle t, const rhi::TextureDesc& desc, std::span<const assets::Image> mips, rhi::ResourceState before) {
    const bool rgba8 = desc.format == rhi::Format::RGBA8Unorm || desc.format == rhi::Format::RGBA8Srgb;
    const bool unorm16 = is_unorm16_format(desc.format);
    const bool rgba16f = desc.format == rhi::Format::RGBA16Float;
    const bool rgba32f = desc.format == rhi::Format::RGBA32Float;
    const bool narrow = desc.format == rhi::Format::R8Unorm || desc.format == rhi::Format::RG8Unorm ||
        desc.format == rhi::Format::R16Float || desc.format == rhi::Format::RG16Float ||
        desc.format == rhi::Format::R32Float || desc.format == rhi::Format::RG32Float;
    if (mips.size() != desc.mips || (!rgba8 && !unorm16 && !rgba16f && !rgba32f && !narrow)) return false;
    std::vector<std::vector<std::uint8_t>> levels;
    for (std::size_t m = 0; m < mips.size(); ++m) {
        if (mips[m].width != std::max(1u, desc.width >> m) || mips[m].height != std::max(1u, desc.height >> m)) return false;
        if (narrow) {
            const auto& img = mips[m];
            const bool bytes = img.format == assets::PixelFormat::RGBA8;
            if (!bytes && img.format != assets::PixelFormat::RGBA32F) return false;
            const auto src = bytes ? rhi::Format::RGBA8Unorm : rhi::Format::RGBA32Float;
            const auto stride = rhi::format_bytes_per_block(src), bpp = rhi::format_bytes_per_block(desc.format);
            const auto count = static_cast<std::size_t>(img.width) * img.height;
            if (img.pixels.size() != count * stride) return false;
            auto& packed = levels.emplace_back(count * bpp);
            for (std::size_t i = 0; i < count; ++i)
                store_texel(desc.format, packed.data() + i * bpp, load_texel(src, img.pixels.data() + i * stride));
            continue;
        }
        if (rgba8 != (mips[m].format == assets::PixelFormat::RGBA8)) return false;
        levels.push_back(rgba8 ? mips[m].pixels : unorm16 ? pack_unorm16(mips[m], desc.format) : rgba16f ? to_rgba16f(mips[m]) : to_rgba32f(mips[m]));
    }
    // the whole chain replaces the blocks staged before it and takes the state the first of them started from
    for (std::size_t i = staged_regions_.size(); i-- > 0;) {
        if (!(staged_regions_[i].texture == t)) continue;
        before = staged_regions_[i].before;
        if (staged_regions_[i].slot != kNoSlot) region_buffers_[staged_regions_[i].slot].held = false;
        staged_regions_.erase(staged_regions_.begin() + static_cast<std::ptrdiff_t>(i));
    }
    // a texture staged twice before a frame keeps its first state and only the latest pixels
    for (Staged& s : staged_) {
        if (!(s.texture == t)) continue;
        device_.destroy(s.staging);
        s.staging = make_staging(desc, views(levels), s.subs);
        return true;
    }
    Staged s;
    s.texture = t;
    s.before = before;
    s.staging = make_staging(desc, views(levels), s.subs);
    staged_.push_back(std::move(s));
    return true;
}

rhi::Format TextureStore::resolve_float_format() const noexcept {
    return device_.supports_format(rhi::Format::RGBA32Float, rhi::TextureUsage::Sampled | rhi::TextureUsage::SampledLinear)
        ? rhi::Format::RGBA32Float : rhi::Format::RGBA16Float;
}

rhi::Format TextureStore::runtime_format(TextureFormat format, bool linear, bool target) const noexcept {
    using F = rhi::Format;
    const auto layout = texture_layout(format);
    if (layout.channels == 4) {
        if (!target) return format == TextureFormat::RGBAFloat ? resolve_float_format() : linear ? F::RGBA8Unorm : F::RGBA8Srgb;
        return device_.capabilities().hdr_targets && device_.supports_format(F::RGBA16Float, rhi::TextureUsage::RenderTarget | rhi::TextureUsage::Sampled)
            ? F::RGBA16Float : F::RGBA8Srgb;
    }
    const auto usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::SampledLinear | (target ? rhi::TextureUsage::RenderTarget : 0u);
    if (device_.supports_format(layout.storage, usage)) return layout.storage;
    const bool red = layout.channels == 1;
    const F half = red ? F::R16Float : F::RG16Float;
    if (layout.bytes == layout.channels && device_.supports_format(half, usage)) return half;
    const F wide = red ? F::R32Float : F::RG32Float;
    if (device_.supports_format(wide, usage)) return wide;
    if (device_.supports_format(half, usage)) return half;
    return F::Unknown;
}

std::uint32_t TextureStore::add_staged(std::string_view key, std::span<const assets::Image> mips) {
    if (find(key) != 0 || mips.empty() || mips[0].width == 0 || mips[0].height == 0) return 0;
    const auto top = mips.first(1);
    mips = mips.subspan(mip_skip(mips[0].width, mips[0].height, mips.size()));
    const bool rgba8 = mips[0].format == assets::PixelFormat::RGBA8;
    const bool rgba16 = mips[0].format == assets::PixelFormat::RGBA16;
    rhi::TextureDesc td;
    td.width = mips[0].width; td.height = mips[0].height;
    td.mips = static_cast<std::uint32_t>(mips.size());
    td.format = rgba8 ? (mips[0].srgb ? rhi::Format::RGBA8Srgb : rhi::Format::RGBA8Unorm)
                      : (rgba16 ? resolve_unorm16_format(assets::unorm16_format_for_channels(mips[0].channels)) : resolve_float_format());
    td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
    td.residency = rhi::BindlessResidency::Window;
    td.name = "runtime-texture";
    const rhi::TextureHandle t = device_.create_texture(td);
    if (!t.valid()) return 0;
    if (!stage(t, td, mips, rhi::ResourceState::Common)) { device_.destroy(t); return 0; }
    textures_.push_back(t);
    const std::uint32_t index = device_.bindless_index(t);
    rhi::note_object("texture upload", key);
    by_key_.set(key, index, texture_format_channels(td.format));
    key_by_index_[index] = std::string(key);
    touched(key, true);
    sizes_[std::string(key)] = {td.width, td.height};
    mip_counts_[std::string(key)] = td.mips;
    descs_[std::string(key)] = {t, td};
    keep_means(index, {mean_of(top)});
    return index;
}

rhi::Format TextureStore::staged_format(const assets::Image& top) const noexcept {
    if (top.format == assets::PixelFormat::RGBA8) return top.srgb ? rhi::Format::RGBA8Srgb : rhi::Format::RGBA8Unorm;
    if (top.format == assets::PixelFormat::RGBA16) {
        const rhi::Format want = assets::unorm16_format_for_channels(top.channels);
        return device_.supports_format(want, rhi::TextureUsage::Sampled | rhi::TextureUsage::SampledLinear) ? want : rhi::Format::RGBA16Float;
    }
    return resolve_float_format();
}

std::uint64_t TextureStore::upload_bytes(std::span<const assets::Image> mips, rhi::Format format) noexcept {
    const std::uint64_t bpp = rhi::format_bytes_per_block(format);
    std::uint64_t b = 0;
    for (const assets::Image& m : mips) b += static_cast<std::uint64_t>(m.width) * m.height * bpp;
    return b;
}

std::uint64_t TextureStore::upload_bytes_for(std::span<const assets::Image> mips) const noexcept {
    if (mips.empty()) return 0;
    return upload_bytes(mips, staged_format(mips[0]));
}

std::uint64_t TextureStore::upload_bytes(std::span<const assets::Image> mips) noexcept {
    if (mips.empty()) return 0;
    const rhi::Format fmt = mips[0].format == assets::PixelFormat::RGBA8 ? rhi::Format::RGBA8Unorm
                          : mips[0].format == assets::PixelFormat::RGBA16 ? rhi::Format::RGBA16Float
                          : rhi::Format::RGBA32Float;
    return upload_bytes(mips, fmt);
}

bool TextureStore::update(std::string_view key, std::span<const assets::Image> mips) {
    const auto it = descs_.find(key);
    if (it == descs_.end()) return false;
    if (!own_texture(key)) return false;
    const auto& [t, desc] = it->second;
    // a texture still waiting for its first barrier is in CopyDest, every other one shader readable
    const auto pending = std::find(fresh_.begin(), fresh_.end(), t);
    const rhi::ResourceState before = pending != fresh_.end() ? rhi::ResourceState::CopyDest : rhi::ResourceState::ShaderRead;
    if (!stage(t, desc, mips, before)) return false;
    if (pending != fresh_.end()) fresh_.erase(pending);
    if (!mips.empty()) keep_means(index_of(key, t), {mean_of(mips.first(1))});
    return true;
}

void TextureStore::share(std::shared_ptr<SharedContent> shared) { if (shared_ == nullptr) shared_ = std::move(shared); }

std::uint32_t TextureStore::index_of(std::string_view key, rhi::TextureHandle t) const {
    const auto it = by_key_.find(key);
    return it == by_key_.end() ? device_.bindless_index(t) : it->second;
}

// Before the store writes into a texture other renderers read too: its own copy under the index the materials hold.
bool TextureStore::own_texture(std::string_view key) {
    const auto it = descs_.find(key);
    const auto index = by_key_.find(key);
    if (shared_ == nullptr || it == descs_.end() || index == by_key_.end() || shared_->make_private(it->second.first)) return true;
    const rhi::TextureHandle from = it->second.first;
    const rhi::TextureDesc& desc = it->second.second;
    const rhi::TextureHandle own = device_.create_texture(desc);
    if (!own.valid()) return false;
    rhi::CommandList* cl = begin_upload_list("texture-own-copy");
    const rhi::TextureBarrier to_copy[] = {{from, rhi::ResourceState::ShaderRead, rhi::ResourceState::CopySource}, {own, rhi::ResourceState::Common, rhi::ResourceState::CopyDest}};
    cl->barrier(to_copy, {});
    const std::uint32_t layers = desc.type == rhi::TextureType::TextureCube ? 6u : std::max(1u, desc.layers);
    for (std::uint32_t l = 0; l < layers; ++l) for (std::uint32_t m = 0; m < desc.mips; ++m) {
        rhi::TextureRegion region;
        region.layer = l;
        region.mip = m;
        cl->copy_texture(from, region, own, region);
    }
    const rhi::TextureBarrier to_read[] = {{from, rhi::ResourceState::CopySource, rhi::ResourceState::ShaderRead}, {own, rhi::ResourceState::CopyDest, rhi::ResourceState::ShaderRead}};
    cl->barrier(to_read, {});
    (void)submit_upload_list(cl);
    if (!device_.rebind_bindless(index->second, own)) { device_.destroy(own); return false; }
    if (shared_->leave(from, this, true)) device_.destroy(from);
    std::replace(textures_.begin(), textures_.end(), from, own);
    it->second.first = own;
    return true;
}

void TextureStore::set_mean(std::string_view key, const TextureMean& mean) {
    if (const std::uint32_t index = own_index(key); index != 0) keep_means(index, {mean});
}

std::size_t TextureStore::acquire_region_buffer(std::uint64_t bytes) {
    const std::uint64_t done = device_.completed_value(rhi::QueueType::Graphics);
    std::size_t best = kNoSlot;
    std::uint64_t free_bytes = 0;
    for (std::size_t i = 0; i < region_buffers_.size(); ++i) {
        RegionBuffer& b = region_buffers_[i];
        if (!b.buffer.valid() || b.held || b.value > done) continue;
        free_bytes += b.size;
        if (b.size >= bytes && (best == kNoSlot || b.size < region_buffers_[best].size)) best = i;
    }
    if (best == kNoSlot) {
        // none fits: the free ones over the kept bytes go, and a buffer of the next size class is made
        for (RegionBuffer& b : region_buffers_) {
            if (free_bytes <= kRegionKeep) break;
            if (!b.buffer.valid() || b.held || b.value > done) continue;
            device_.destroy(b.buffer);
            free_bytes -= b.size;
            region_stats_.buffer_bytes -= b.size;
            --region_stats_.buffers;
            b = RegionBuffer{};
        }
        constexpr std::uint64_t kMiB = std::uint64_t{1} << 20;
        std::uint64_t size = std::uint64_t{64} << 10;
        while (size < bytes && size < kMiB) size *= 2;
        if (size < bytes) size = (bytes + kMiB - 1) / kMiB * kMiB;
        rhi::BufferDesc bd;
        bd.size = size;
        bd.memory = rhi::MemoryKind::Upload;
        bd.usage = rhi::BufferUsage::CopySource;
        bd.name = "texture-region-staging";
        const rhi::BufferHandle made = device_.create_buffer(bd);
        if (!made.valid()) return kNoSlot;
        best = region_buffers_.size();
        for (std::size_t i = 0; i < region_buffers_.size(); ++i) if (!region_buffers_[i].buffer.valid()) { best = i; break; }
        if (best == region_buffers_.size()) region_buffers_.emplace_back();
        region_buffers_[best] = RegionBuffer{made, size, 0, 0, false, false};
        ++region_stats_.buffers;
        region_stats_.buffer_bytes += size;
    }
    region_buffers_[best].held = true;
    region_buffers_[best].recorded = false;
    region_buffers_[best].value = 0;
    region_buffers_[best].idle = 0;
    return best;
}

void TextureStore::release_idle_region_buffers() {
    if (region_buffers_.empty()) return;
    const std::uint64_t done = device_.completed_value(rhi::QueueType::Graphics);
    for (RegionBuffer& b : region_buffers_) {
        if (!b.buffer.valid() || b.held || b.value > done || ++b.idle < kRegionIdleTicks) continue;
        device_.destroy(b.buffer);
        region_stats_.buffer_bytes -= b.size;
        --region_stats_.buffers;
        b = RegionBuffer{};
    }
}

rhi::ResourceState TextureStore::state_before_region(rhi::TextureHandle t) {
    for (const Staged& s : staged_) if (s.texture == t) return rhi::ResourceState::ShaderRead;
    for (const StagedRegion& s : staged_regions_) if (s.texture == t) return rhi::ResourceState::ShaderRead;
    // a texture still waiting for its first barrier is in CopyDest, every other one shader readable
    const auto pending = std::find(fresh_.begin(), fresh_.end(), t);
    if (pending == fresh_.end()) return rhi::ResourceState::ShaderRead;
    fresh_.erase(pending);
    return rhi::ResourceState::CopyDest;
}

void TextureStore::drop_region(std::size_t entry) {
    StagedRegion gone = std::move(staged_regions_[entry]);
    staged_regions_.erase(staged_regions_.begin() + static_cast<std::ptrdiff_t>(entry));
    if (gone.slot != kNoSlot) region_buffers_[gone.slot].held = false;
    // the next block of the texture starts from the state this one would have started from
    for (std::size_t i = entry; i < staged_regions_.size(); ++i) if (staged_regions_[i].texture == gone.texture) { staged_regions_[i].before = gone.before; return; }
}

const TextureStore::FillTile* TextureStore::fill_tile(rhi::Format format, std::array<std::uint8_t, 4> fill) {
    for (const FillTile& f : fill_tiles_) if (f.format == format && f.fill == fill) return &f;
    const std::uint32_t bpp = rhi::format_bytes_per_block(format);
    FillTile tile;
    tile.format = format;
    tile.fill = fill;
    tile.side = bpp <= 4 ? 256u : 128u;
    tile.pitch = tile.side * bpp;
    std::vector<std::uint8_t> texels(static_cast<std::size_t>(tile.pitch) * tile.side);
    if (texture_format_channels(format) < 4) {
        const schema::Color c{fill[0] / 255.0f, fill[1] / 255.0f, 0, 1};
        if (fill[0] != 0 || fill[1] != 0)
            for (std::size_t i = 0; i < texels.size(); i += bpp) store_texel(format, texels.data() + i, c);
    } else for (std::size_t i = 0; i < texels.size() / bpp; ++i) {
        for (std::uint32_t c = 0; c < 4; ++c) {
            if (bpp == 4) { texels[i * 4 + c] = fill[c]; continue; }
            const float v = static_cast<float>(fill[c]) / 255.0f;
            if (bpp == 16) std::memcpy(texels.data() + i * 16 + c * 4u, &v, 4);
            else { const std::uint16_t h = assets::half_from_float(v); std::memcpy(texels.data() + i * 8 + c * 2u, &h, 2); }
        }
    }
    rhi::BufferDesc bd;
    bd.size = texels.size();
    bd.memory = rhi::MemoryKind::Upload;
    bd.usage = rhi::BufferUsage::CopySource;
    bd.name = "texture-fill-tile";
    tile.buffer = device_.create_buffer(bd, texels);
    if (!tile.buffer.valid()) return nullptr;
    fill_tiles_.push_back(tile);
    return &fill_tiles_.back();
}

std::uint32_t TextureStore::add_filled(std::string_view key, std::uint32_t width, std::uint32_t height, std::uint32_t mips, rhi::Format format, std::array<std::uint8_t, 4> fill) {
    if (find(key) != 0 || width == 0 || height == 0 || mips == 0) return 0;
    rhi::TextureDesc td;
    td.width = width; td.height = height;
    td.mips = mips;
    td.format = format;
    td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest | rhi::TextureUsage::CopySource;
    td.residency = rhi::BindlessResidency::Window;
    td.name = "runtime-texture";
    const FillTile* tile = fill_tile(td.format, fill);
    if (tile == nullptr) return 0;
    const rhi::TextureHandle t = device_.create_texture(td);
    if (!t.valid()) return 0;
    StagedRegion s = fill_copies(t, td, *tile);
    s.before = rhi::ResourceState::Common;
    staged_regions_.push_back(std::move(s));
    textures_.push_back(t);
    const std::uint32_t index = device_.bindless_index(t);
    rhi::note_object("texture upload", key);
    by_key_.set(key, index, 4);  // runtime slots supply zero and one for the absent channels
    key_by_index_[index] = std::string(key);
    touched(key, true);
    sizes_[std::string(key)] = {td.width, td.height};
    mip_counts_[std::string(key)] = td.mips;
    descs_[std::string(key)] = {t, td};
    TextureMean mean;
    for (std::uint32_t c = 0; c < 4; ++c) mean.rgba[c] = static_cast<float>(fill[c]) / 255.0f;
    mean.known = true;
    keep_means(index, {mean});
    ++region_stats_.filled;
    return index;
}

TextureStore::StagedRegion TextureStore::fill_copies(rhi::TextureHandle t, const rhi::TextureDesc& desc, const FillTile& tile) const {
    StagedRegion s;
    s.texture = t;
    s.buffer = tile.buffer;
    s.slot = kNoSlot;
    for (std::uint32_t m = 0; m < desc.mips; ++m) {
        const std::uint32_t w = std::max(1u, desc.width >> m), h = std::max(1u, desc.height >> m);
        for (std::uint32_t y = 0; y < h; y += tile.side)
            for (std::uint32_t x = 0; x < w; x += tile.side) s.copies.push_back(RegionCopy{0, tile.pitch, x, y, std::min(tile.side, w - x), std::min(tile.side, h - y), m});
    }
    return s;
}

bool TextureStore::fill(std::string_view key, std::array<std::uint8_t, 4> fill) {
    const auto it = descs_.find(key);
    if (it == descs_.end() || !own_texture(key)) return false;
    const rhi::TextureHandle t = it->second.first;
    const rhi::TextureDesc& desc = it->second.second;
    if (desc.type != rhi::TextureType::Texture2D || desc.layers != 1) return false;
    const FillTile* tile = fill_tile(desc.format, fill);
    if (tile == nullptr) return false;
    StagedRegion s = fill_copies(t, desc, *tile);
    s.before = state_before_region(t);
    // the fill covers what was staged for the texture and starts from the state the first of it started from
    for (std::size_t i = staged_regions_.size(); i-- > 0;) {
        if (!(staged_regions_[i].texture == t)) continue;
        s.before = staged_regions_[i].before;
        if (staged_regions_[i].slot != kNoSlot) region_buffers_[staged_regions_[i].slot].held = false;
        staged_regions_.erase(staged_regions_.begin() + static_cast<std::ptrdiff_t>(i));
    }
    std::erase_if(staged_, [&](const Staged& old) { if (!(old.texture == t)) return false; s.before = old.before; device_.destroy(old.staging); return true; });
    staged_regions_.push_back(std::move(s));
    TextureMean mean;
    for (std::uint32_t c = 0; c < 4; ++c) mean.rgba[c] = static_cast<float>(fill[c]) / 255.0f;
    mean.known = true;
    keep_means(index_of(key, t), {mean});
    ++region_stats_.filled;
    return true;
}

bool TextureStore::update_region(std::string_view key, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height, const std::uint8_t* rows, std::size_t row_bytes, TextureFormat source) {
    const auto it = descs_.find(key);
    if (it == descs_.end() || rows == nullptr || width == 0 || height == 0 || !own_texture(key)) return false;
    const rhi::TextureHandle t = it->second.first;
    const rhi::TextureDesc& desc = it->second.second;
    const auto layout = texture_layout(source);
    if (desc.type != rhi::TextureType::Texture2D || desc.mips != 1 || desc.layers != 1 ||
        desc.format != runtime_format(source, desc.format != rhi::Format::RGBA8Srgb, false)) return false;
    if (x > desc.width || y > desc.height || width > desc.width - x || height > desc.height - y) return false;
    const std::size_t from_row = static_cast<std::size_t>(width) * layout.bytes;
    if (row_bytes < from_row) return false;
    const std::uint32_t bpp = rhi::format_bytes_per_block(desc.format);
    const std::uint32_t pitch = (width * bpp + 255u) & ~255u;
    const std::size_t slot = acquire_region_buffer(static_cast<std::uint64_t>(pitch) * height);
    if (slot == kNoSlot) return false;
    auto* to = static_cast<std::uint8_t*>(device_.map(region_buffers_[slot].buffer));
    if (to == nullptr) { region_buffers_[slot].held = false; return false; }
    for (std::uint32_t r = 0; r < height; ++r) {
        const std::uint8_t* from = rows + static_cast<std::size_t>(r) * row_bytes;
        std::uint8_t* out = to + static_cast<std::size_t>(r) * pitch;
        if (layout.storage == desc.format || desc.format == rhi::Format::RGBA8Srgb) std::memcpy(out, from, from_row);
        else if (desc.format == rhi::Format::RGBA16Float) {
            for (std::size_t i = 0; i < static_cast<std::size_t>(width) * 4; ++i) {
                float v;
                std::memcpy(&v, from + i * 4, 4);
                const std::uint16_t h = assets::half_from_float(v);
                std::memcpy(out + i * 2, &h, 2);
            }
        } else {
            for (std::size_t i = 0; i < width; ++i)
                store_texel(desc.format, out + i * bpp, load_texel(layout.storage, from + i * layout.bytes));
        }
    }
    device_.unmap(region_buffers_[slot].buffer);
    StagedRegion s;
    s.texture = t;
    s.buffer = region_buffers_[slot].buffer;
    s.slot = slot;
    s.before = state_before_region(t);
    s.copies.push_back(RegionCopy{0, pitch, x, y, width, height, 0});
    staged_regions_.push_back(std::move(s));
    // a block this one covers is not copied: its texels are older
    for (std::size_t i = staged_regions_.size() - 1; i-- > 0;) {
        const StagedRegion& old = staged_regions_[i];
        if (!(old.texture == t)) continue;
        bool covered = true;
        for (const RegionCopy& c : old.copies) covered = covered && c.x >= x && c.y >= y && c.x + c.width <= x + width && c.y + c.height <= y + height;
        if (covered) drop_region(i);
    }
    ++region_stats_.uploads;
    region_stats_.copied_bytes += static_cast<std::uint64_t>(from_row) * height;
    return true;
}

void TextureStore::record_regions(rhi::CommandList& list) {
    for (const StagedRegion& s : staged_regions_) {
        if (s.before != rhi::ResourceState::CopyDest) { const rhi::TextureBarrier to_copy[] = {{s.texture, s.before, rhi::ResourceState::CopyDest}}; list.barrier(to_copy, {}); }
        for (const RegionCopy& c : s.copies) {
            rhi::TextureRegion region;
            region.mip = c.mip;
            region.x = c.x; region.y = c.y;
            region.width = c.width; region.height = c.height;
            list.copy_buffer_to_texture(s.buffer, c.offset, c.pitch, s.texture, region);
        }
        const rhi::TextureBarrier to_read[] = {{s.texture, rhi::ResourceState::CopyDest, rhi::ResourceState::ShaderRead}};
        list.barrier(to_read, {});
        if (s.slot != kNoSlot) region_buffers_[s.slot].recorded = true;
    }
    staged_regions_.clear();
}

void TextureStore::record_uploads(rhi::CommandList& list, std::vector<rhi::BufferHandle>& staging) {
    // Metal cannot see the previous frame's bindless reads of a texture we overwrite.
    if (device_.capabilities().backend == rhi::Backend::Metal) {
        const auto overwrites = [](const auto& upload) { return upload.before == rhi::ResourceState::ShaderRead; };
        if (std::any_of(staged_.begin(), staged_.end(), overwrites) || std::any_of(staged_regions_.begin(), staged_regions_.end(), overwrites)) {
            constexpr auto graphics = rhi::QueueType::Graphics;
            const std::uint64_t last = device_.submitted_value(graphics);
            if (last > device_.completed_value(graphics)) device_.queue_wait(graphics, graphics, last);
        }
    }
    for (const Staged& s : staged_) {
        record_copies(list, s.texture, s.staging, s.subs, s.before, rhi::ResourceState::ShaderRead);
        staging.push_back(s.staging);
    }
    staged_.clear();
    record_regions(list);
    record_chain_copies(list, staging);
}

bool TextureStore::remove(std::string_view key) {
    const auto it = descs_.find(key);
    if (it == descs_.end()) return false;
    const rhi::TextureHandle t = it->second.first;
    const std::uint32_t index = index_of(key, t);
    if (window_registry_ != nullptr) removed_indices_.push_back(index);
    if (means_.erase(index)) ++mean_revision_;
    if (const auto h = std::ranges::find(textures_, t); h != textures_.end()) { *h = textures_.back(); textures_.pop_back(); }
    std::erase_if(fresh_, [&](const rhi::TextureHandle& h) { return h == t; });
    std::erase_if(staged_, [&](const Staged& s) { if (!(s.texture == t)) return false; device_.destroy(s.staging); return true; });
    std::erase_if(staged_regions_, [&](const StagedRegion& s) { if (!(s.texture == t)) return false; if (s.slot != kNoSlot) region_buffers_[s.slot].held = false; return true; });
    if (window_registry_ != nullptr) window_registry_->drop_texture(index);
    if (shared_ == nullptr || shared_->leave(t, this)) device_.destroy(t);
    forget_chain(key);
    descs_.erase(it);
    if (const auto b = image_bytes_by_key_.find(key); b != image_bytes_by_key_.end()) { image_bytes_ -= b->second; image_bytes_by_key_.erase(b); }
    // no key but its aliases has its index
    auto forget = [&](std::string_view k) {
        if (const auto b = by_key_.find(k); b != by_key_.end()) {
            if (const auto r = key_by_index_.find(b->second); r != key_by_index_.end() && r->second == k) key_by_index_.erase(r);
            by_key_.erase(k);
        }
        if (const auto s = sizes_.find(k); s != sizes_.end()) sizes_.erase(s);
        if (const auto m = mip_counts_.find(k); m != mip_counts_.end()) mip_counts_.erase(m);
    };
    forget(key);
    if (const auto a = aliases_.find(key); a != aliases_.end()) { for (const std::string& alias : a->second) forget(alias); aliases_.erase(a); }
    return true;
}

std::vector<std::string> TextureStore::set_aside(std::string_view key, std::string_view aside) {
    std::vector<std::string> aliases;
    const auto at = descs_.find(key);
    if (at == descs_.end()) return aliases;
    auto moved = descs_.extract(at);
    const std::string to(aside);
    forget_chain(key);
    moved.key() = to;
    descs_.insert(std::move(moved));
    const auto carry = [&](auto& map) {
        const auto it = map.find(key);
        if (it == map.end()) return;
        auto node = map.extract(it);
        node.key() = to;
        map.insert(std::move(node));
    };
    by_key_.rename(key, to);
    carry(sizes_);
    carry(mip_counts_);
    carry(image_bytes_by_key_);
    if (const auto a = aliases_.find(key); a != aliases_.end()) {
        aliases = std::move(a->second);
        aliases_.erase(a);
        for (const std::string& alias : aliases) { by_key_.erase(alias); sizes_.erase(alias); mip_counts_.erase(alias); }
    }
    if (const auto b = by_key_.find(to); b != by_key_.end()) key_by_index_[b->second] = to;
    return aliases;
}

bool TextureStore::add_alias(std::string_view alias, std::string_view key) {
    const std::uint32_t index = own_index(key);
    if (index == 0 || descs_.find(key) == descs_.end()) return false;
    by_key_.set(alias, index, by_key_.channels(key));
    if (cover(alias) != nullptr) covered_.emplace_back(alias);
    if (key_by_index_.find(index) == key_by_index_.end()) key_by_index_[index] = std::string(alias);
    sizes_[std::string(alias)] = size(key);
    mip_counts_[std::string(alias)] = mip_count(key);
    if (has_sampler_settings(key) && !has_sampler_settings(alias)) set_sampler_settings(alias, sampler_settings(key));
    std::vector<std::string>& list = aliases_[std::string(key)];
    if (std::find(list.begin(), list.end(), alias) == list.end()) list.emplace_back(alias);
    return true;
}

std::uint32_t TextureStore::add_render_texture(std::string_view key, std::uint32_t width, std::uint32_t height, TextureFormat requested) {
    if (width == 0 || height == 0) return 0;
    const auto resolved = runtime_format(requested, true, true);
    if (resolved == rhi::Format::Unknown) return 0;
    if (const std::uint32_t existing = find(key)) {
        if (size(key) == std::array<std::uint32_t, 2>{width, height} && format(key) == resolved) return existing;
        (void)remove(key);
    }
    rhi::TextureDesc td;
    td.width = width; td.height = height;
    td.format = resolved;
    td.usage = rhi::TextureUsage::RenderTarget | rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopySource | rhi::TextureUsage::CopyDest;
    td.residency = rhi::BindlessResidency::Global;  // camera targets are few and read by any material window
    td.name = "render-texture";
    td.premultiplied = true;
    const rhi::TextureHandle t = device_.create_texture(td);
    if (!t.valid()) return 0;
    textures_.push_back(t);
    const std::uint32_t index = device_.bindless_index(t);
    if (window_registry_ != nullptr) window_registry_->add_drawn_global(index);
    rhi::note_object("render texture", key);
    by_key_.set(key, index, 4);  // runtime slots supply zero and one for the absent channels
    key_by_index_[index] = std::string(key);
    touched(key, true);
    sizes_[std::string(key)] = {width, height};
    mip_counts_[std::string(key)] = 1;
    descs_[std::string(key)] = {t, td};
    return index;
}

std::uint32_t TextureStore::replace_with_render_target(std::string_view key, rhi::TextureHandle target, const rhi::TextureDesc& desc, std::vector<std::string>* aliases_out) {
    if (!target.valid() || desc.width == 0 || desc.height == 0) return 0;
    const std::string skey(key);
    std::vector<std::string> kept_aliases;
    if (const auto a = aliases_.find(skey); a != aliases_.end()) kept_aliases = a->second;
    const bool had_sampler = has_sampler_settings(skey);
    const assets::SamplerSettings kept_sampler = had_sampler ? sampler_settings(skey) : assets::SamplerSettings{};
    (void)remove(skey);
    textures_.push_back(target);
    const std::uint32_t index = device_.bindless_index(target);
    if (window_registry_ != nullptr) window_registry_->add_drawn_global(index);
    rhi::note_object("drawable runtime texture", key);
    by_key_.set(skey, index, 4);  // runtime slots supply zero and one for the absent channels
    key_by_index_[index] = skey;
    touched(key, true);
    sizes_[skey] = {desc.width, desc.height};
    mip_counts_[skey] = desc.mips;
    descs_[skey] = {target, desc};
    if (had_sampler) set_sampler_settings(skey, kept_sampler);
    for (const std::string& alias : kept_aliases) {
        (void)add_alias(alias, skey);
        if (had_sampler) set_sampler_settings(alias, kept_sampler);
    }
    if (aliases_out != nullptr) *aliases_out = std::move(kept_aliases);
    return index;
}

std::uint32_t TextureStore::add_storage_texture(std::string_view key, std::uint32_t width, std::uint32_t height) {
    if (width == 0 || height == 0) return 0;
    if (!device_.capabilities().storage_textures || !device_.supports_format(rhi::Format::RGBA32Float, rhi::TextureUsage::Sampled | rhi::TextureUsage::Storage)) return 0;
    if (const std::uint32_t existing = find(key)) {
        if (size(key) == std::array<std::uint32_t, 2>{width, height}) return existing;
        (void)remove(key);
    }
    rhi::TextureDesc td;
    td.width = width; td.height = height;
    td.format = rhi::Format::RGBA32Float;
    td.usage = rhi::TextureUsage::Storage | rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopySource;
    td.residency = rhi::BindlessResidency::Global;
    td.name = "storage-texture";
    const rhi::TextureHandle t = device_.create_texture(td);
    if (!t.valid()) return 0;
    textures_.push_back(t);
    const std::uint32_t index = device_.bindless_index(t);
    if (window_registry_ != nullptr) window_registry_->add_drawn_global(index);
    rhi::note_object("storage texture", key);
    by_key_.set(key, index, texture_format_channels(td.format));
    key_by_index_[index] = std::string(key);
    touched(key, true);
    sizes_[std::string(key)] = {width, height};
    mip_counts_[std::string(key)] = 1;
    descs_[std::string(key)] = {t, td};
    return index;
}

rhi::TextureHandle TextureStore::texture(std::string_view key) const noexcept {
    touched(key);
    if (const Cover* c = cover(key); c != nullptr && own_index(key) != 0) return c->texture;
    if (const auto it = descs_.find(key); it != descs_.end()) return it->second.first;
    const std::uint32_t index = own_index(key);
    if (index == 0) return rhi::TextureHandle{};
    for (const auto& [k, d] : descs_) if (index_of(k, d.first) == index) return d.first;
    return rhi::TextureHandle{};
}

bool TextureStore::texture_type(std::string_view key, rhi::TextureType& out) const noexcept {
    if (const auto it = descs_.find(key); it != descs_.end()) { out = it->second.second.type; return true; }
    const auto bit = by_key_.find(key);
    if (bit == by_key_.end() || bit->second == 0) return false;
    for (const auto& [k, d] : descs_) if (index_of(k, d.first) == bit->second) { out = d.second.type; return true; }
    return false;
}

std::uint32_t TextureStore::add_mips(std::string_view key, std::span<const assets::Image> mips, rhi::BindlessResidency residency) {
    if (mips.empty()) return 0;
    return add_chain(key, mips, mip_skip(mips[0].width, mips[0].height, mips.size()), residency);
}

std::uint32_t TextureStore::add_chain(std::string_view key, std::span<const assets::Image> mips, std::uint32_t skip, rhi::BindlessResidency residency) {
    if (const std::uint32_t existing = find_offered(key)) return existing;
    TextureLevels levels;
    if (mips.empty() || !image_levels(mips, skip, levels)) return 0;
    levels.full.residency = residency;
    levels.means = {mean_of(mips.first(1))};
    return add_levels(key, levels);
}

bool TextureStore::image_levels(std::span<const assets::Image> mips, std::uint32_t skip, TextureLevels& out) const {
    if (mips.empty() || mips[0].width == 0 || mips[0].height == 0) return false;
    const assets::Image& top = mips[0];
    bool rgba8 = true;
    bool rgba16 = true;
    for (std::size_t m = 0; m < mips.size(); ++m) {
        // each level half the one above (the GPU's mip sizes)
        if (mips[m].width != std::max(1u, top.width >> m) || mips[m].height != std::max(1u, top.height >> m)) return false;
        if (mips[m].format != assets::PixelFormat::RGBA8 || mips[m].srgb != top.srgb) rgba8 = false;
        if (mips[m].format != assets::PixelFormat::RGBA16) rgba16 = false;
    }
    out = {};
    rhi::TextureDesc& td = out.full;
    td.width = top.width; td.height = top.height;
    td.mips = static_cast<std::uint32_t>(mips.size());
    td.format = rgba8 ? (top.srgb ? rhi::Format::RGBA8Srgb : rhi::Format::RGBA8Unorm) : rgba16 ? staged_format(top) : resolve_float_format();
    td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
    td.residency = rhi::BindlessResidency::Window;
    td.name = "renderer-texture-mips";
    out.skip = skip;
    const bool unorm16 = is_unorm16_format(td.format);
    const bool half16 = td.format == rhi::Format::RGBA16Float;
    if (rgba16 && half16) out.origin.unfiltered = assets::unorm16_format_for_channels(top.channels);
    if (!rgba8) for (const assets::Image& m : mips) out.made.push_back(unorm16 ? pack_unorm16(m, td.format) : half16 ? to_rgba16f(m) : to_rgba32f(m));
    for (std::size_t m = 0; m < mips.size(); ++m) out.levels.push_back(rgba8 ? Bytes(mips[m].pixels) : Bytes(out.made[m]));
    return true;
}

bool TextureStore::levels_of(const assets::Image& image, bool half, TextureLevels& out) const {
    if (image.width == 0 || image.height == 0) return false;
    out = {};
    const bool rgba8 = image.format == assets::PixelFormat::RGBA8;
    const bool use_half = !rgba8 && (half || resolve_float_format() == rhi::Format::RGBA16Float);
    rhi::TextureDesc& td = out.full;
    td.width = image.width; td.height = image.height;
    td.format = rgba8 ? (image.srgb ? rhi::Format::RGBA8Srgb : rhi::Format::RGBA8Unorm) : use_half ? rhi::Format::RGBA16Float : rhi::Format::RGBA32Float;
    td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
    td.residency = rhi::BindlessResidency::Window;
    td.name = "renderer-texture-hdr";
    if (!rgba8) out.made.push_back(use_half ? to_rgba16f(image) : to_rgba32f(image));
    out.levels.push_back(rgba8 ? Bytes(image.pixels) : Bytes(out.made.front()));
    out.means = {mean_of(std::span<const assets::Image>(&image, 1))};
    return true;
}

std::uint32_t TextureStore::add_image(std::string_view key, const assets::Image& image, bool half, rhi::BindlessResidency residency) {
    if (const std::uint32_t existing = find_offered(key)) return existing;
    if (image.width == 0 || image.height == 0) return 0;
    if (image.format == assets::PixelFormat::RGBA8) return add_rgba8(key, image.width, image.height, image.pixels, image.srgb, residency);
    TextureLevels from;
    if (!levels_of(image, half, from)) return 0;
    from.full.residency = residency;
    const std::uint32_t index = upload(key, from.full, from.levels);
    keep_means(index, std::move(from.means));
    return index;
}

bool TextureStore::levels_of(const std::array<assets::Image, 6>& faces, TextureLevels& out) const {
    const std::uint32_t n = faces[0].width;
    bool rgba8 = true;
    for (const assets::Image& f : faces) { if (f.width != n || f.height != n || n == 0) return false; if (f.format != assets::PixelFormat::RGBA8 || f.srgb != faces[0].srgb) rgba8 = false; }
    out = {};
    rhi::TextureDesc& td = out.full;
    td.type = rhi::TextureType::TextureCube;
    td.width = td.height = n;
    td.format = rgba8 ? (faces[0].srgb ? rhi::Format::RGBA8Srgb : rhi::Format::RGBA8Unorm) : resolve_float_format();
    td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
    td.residency = rhi::BindlessResidency::Window;
    td.name = "renderer-cube";
    if (!rgba8) for (const assets::Image& f : faces) out.made.push_back(td.format == rhi::Format::RGBA16Float ? to_rgba16f(f) : to_rgba32f(f));
    for (std::size_t f = 0; f < faces.size(); ++f) out.levels.push_back(rgba8 ? Bytes(faces[f].pixels) : Bytes(out.made[f]));
    out.means = {mean_of(faces)};
    return true;
}

std::uint32_t TextureStore::add_cube(std::string_view key, const std::array<assets::Image, 6>& faces, rhi::BindlessResidency residency) {
    if (const std::uint32_t existing = find_offered(key)) return existing;
    TextureLevels from;
    if (!levels_of(faces, from)) return 0;
    from.full.residency = residency;
    const std::uint32_t index = upload(key, from.full, from.levels);
    if (!mean_supplied_) keep_means(index, std::move(from.means));
    return index;
}

namespace {
// bilinear resampling of an RGBA8 image (terrain layers of another size than the array's first)
std::vector<std::uint8_t> resample_rgba8(const assets::Image& img, std::uint32_t w, std::uint32_t h) {
    std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 4);
    for (std::uint32_t y = 0; y < h; ++y) for (std::uint32_t x = 0; x < w; ++x) {
        const float fx = (static_cast<float>(x) + 0.5f) * static_cast<float>(img.width) / static_cast<float>(w) - 0.5f, fy = (static_cast<float>(y) + 0.5f) * static_cast<float>(img.height) / static_cast<float>(h) - 0.5f;
        const int x0 = std::clamp(jage::core::saturate_cast<int>(std::floor(fx)), 0, static_cast<int>(img.width) - 1), y0 = std::clamp(jage::core::saturate_cast<int>(std::floor(fy)), 0, static_cast<int>(img.height) - 1);
        const int x1 = std::min(x0 + 1, static_cast<int>(img.width) - 1), y1 = std::min(y0 + 1, static_cast<int>(img.height) - 1);
        const float tx = std::clamp(fx - std::floor(fx), 0.0f, 1.0f), ty = std::clamp(fy - std::floor(fy), 0.0f, 1.0f);
        for (int c = 0; c < 4; ++c) {
            auto px = [&](int xx, int yy) { return static_cast<float>(img.pixels[(static_cast<std::size_t>(yy) * img.width + static_cast<std::size_t>(xx)) * 4 + static_cast<std::size_t>(c)]); };
            const float v = (px(x0, y0) * (1 - tx) + px(x1, y0) * tx) * (1 - ty) + (px(x0, y1) * (1 - tx) + px(x1, y1) * tx) * ty;
            out[(static_cast<std::size_t>(y) * w + x) * 4 + static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(std::clamp(v + 0.5f, 0.0f, 255.0f));
        }
    }
    return out;
}
// bilinear resampling of an RGBA32F image (linear high-precision terrain layers of another size than the array's first)
std::vector<std::uint8_t> resample_rgba32f(const assets::Image& img, std::uint32_t w, std::uint32_t h) {
    const std::vector<std::uint8_t> src_bytes = to_rgba32f(img);
    const auto* src = reinterpret_cast<const float*>(src_bytes.data());
    std::vector<std::uint8_t> out(static_cast<std::size_t>(w) * h * 16);
    auto* dst = reinterpret_cast<float*>(out.data());
    for (std::uint32_t y = 0; y < h; ++y) for (std::uint32_t x = 0; x < w; ++x) {
        const float fx = (static_cast<float>(x) + 0.5f) * static_cast<float>(img.width) / static_cast<float>(w) - 0.5f, fy = (static_cast<float>(y) + 0.5f) * static_cast<float>(img.height) / static_cast<float>(h) - 0.5f;
        const int x0 = std::clamp(jage::core::saturate_cast<int>(std::floor(fx)), 0, static_cast<int>(img.width) - 1), y0 = std::clamp(jage::core::saturate_cast<int>(std::floor(fy)), 0, static_cast<int>(img.height) - 1);
        const int x1 = std::min(x0 + 1, static_cast<int>(img.width) - 1), y1 = std::min(y0 + 1, static_cast<int>(img.height) - 1);
        const float tx = std::clamp(fx - std::floor(fx), 0.0f, 1.0f), ty = std::clamp(fy - std::floor(fy), 0.0f, 1.0f);
        for (int c = 0; c < 4; ++c) {
            auto px = [&](int xx, int yy) { return src[(static_cast<std::size_t>(yy) * img.width + static_cast<std::size_t>(xx)) * 4 + static_cast<std::size_t>(c)]; };
            dst[(static_cast<std::size_t>(y) * w + x) * 4 + static_cast<std::size_t>(c)] = (px(x0, y0) * (1 - tx) + px(x1, y0) * tx) * (1 - ty) + (px(x0, y1) * (1 - tx) + px(x1, y1) * tx) * ty;
        }
    }
    return out;
}
}  // namespace

rhi::Format TextureStore::array_format_for(std::span<const assets::Image> layers, bool srgb, assets::TextureRole role) noexcept {
    bool rgba8 = true, any_f32 = false;
    std::uint8_t max_channels = 1;
    if (!srgb) {
        for (const assets::Image& l : layers) {
            if (l.format != assets::PixelFormat::RGBA8) rgba8 = false;
            if (l.format == assets::PixelFormat::RGBA32F) any_f32 = true;
            const std::uint8_t ch = l.format == assets::PixelFormat::RGBA8 ? std::uint8_t{4} : l.channels;
            max_channels = std::max(max_channels, ch);
        }
    }
    if (rgba8) return srgb ? rhi::Format::RGBA8Srgb : rhi::Format::RGBA8Unorm;
    if (any_f32) return rhi::Format::RGBA16Float;
    return role == assets::TextureRole::Normal ? rhi::Format::RG16Unorm : assets::unorm16_format_for_channels(max_channels);
}

assets::TextureBlob TextureStore::build_array_slice_blob(const assets::Image& layer, std::uint32_t w, std::uint32_t h, rhi::Format array_format, const assets::MipSettings& settings, assets::TextureRole role, assets::MipBuildCause cause) {
    const bool rgba8 = array_format == rhi::Format::RGBA8Srgb || array_format == rhi::Format::RGBA8Unorm;
    const bool srgb = array_format == rhi::Format::RGBA8Srgb;
    const bool unorm16 = is_unorm16_format(array_format);
    assets::Image top;
    top.width = w; top.height = h; top.srgb = srgb;
    if (rgba8) {
        top.format = assets::PixelFormat::RGBA8;
        top.pixels = layer.width == w && layer.height == h && layer.format == assets::PixelFormat::RGBA8 ? layer.pixels : resample_rgba8(layer, w, h);
    } else if (unorm16) {
        top.format = assets::PixelFormat::RGBA16;
        if (layer.width == w && layer.height == h && layer.format == assets::PixelFormat::RGBA16) top.pixels = layer.pixels;
        else if (layer.width == w && layer.height == h) assets::convert(layer, assets::PixelFormat::RGBA16, top);
        else {
            assets::Image resampled;
            resampled.width = w; resampled.height = h; resampled.format = assets::PixelFormat::RGBA32F; resampled.srgb = false;
            resampled.pixels = resample_rgba32f(layer, w, h);
            assets::convert(resampled, assets::PixelFormat::RGBA16, top);
        }
    } else {
        top.format = assets::PixelFormat::RGBA32F;
        top.pixels = layer.width == w && layer.height == h ? to_rgba32f(layer) : resample_rgba32f(layer, w, h);
    }
    assets::MipSettings s = settings;
    s.enabled = true;
    const assets::MipBuildScope mip_scope(cause);
    std::vector<assets::Image> chain = assets::build_mips(top, role, 0, s);
    assets::TextureBlob blob;
    assets::texture_mean(std::span<const assets::Image>(&top, 1), blob.mean);
    blob.has_mean = true;
    blob.format = array_format;
    blob.width = w; blob.height = h;
    blob.faces = 1;
    blob.srgb = srgb;
    blob.mips.reserve(chain.size());
    for (std::size_t m = 0; m < chain.size(); ++m) {
        assets::TextureMip tm;
        tm.width = chain[m].width;
        tm.height = chain[m].height;
        tm.bytes = rgba8 ? std::move(chain[m].pixels) : unorm16 ? pack_unorm16(chain[m], array_format) : to_rgba16f(chain[m]);
        blob.mips.push_back(std::move(tm));
    }
    return blob;
}

std::uint32_t TextureStore::add_array(std::string_view key, std::span<const assets::Image> layers, bool srgb, std::span<const assets::MipSettings> settings, assets::TextureRole role, rhi::BindlessResidency residency) {
    if (const std::uint32_t existing = find(key)) return existing;
    if (layers.empty() || layers[0].width == 0 || layers[0].height == 0) return 0;
    const std::uint32_t w = layers[0].width, h = layers[0].height;
    std::uint32_t mips = 1;
    while ((std::max(w, h) >> mips) > 0) ++mips;
    rhi::TextureDesc td;
    td.type = rhi::TextureType::Texture2DArray;
    td.width = w; td.height = h;
    td.mips = mips;
    td.layers = static_cast<std::uint32_t>(layers.size());
    const rhi::Format canonical = array_format_for(layers, srgb, role);
    td.format = is_unorm16_format(canonical) ? resolve_unorm16_format(canonical) : canonical;
    td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
    td.residency = residency;
    td.name = "renderer-texture-array";
    const std::uint32_t skip = mip_skip(w, h, mips);
    std::vector<std::vector<std::uint8_t>> data;
    std::vector<TextureMean> means;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const assets::MipSettings s = i < settings.size() ? settings[i] : assets::MipSettings{};
        assets::TextureBlob blob = build_array_slice_blob(layers[i], w, h, td.format, s, role, assets::MipBuildCause::AssetBind);
        means.push_back(mean_of_layer(blob));
        for (assets::TextureMip& tm : blob.mips) data.push_back(std::move(tm.bytes));
    }
    const std::uint32_t index = upload_chain(key, td, views(data), skip);
    keep_means(index, std::move(means));
    return index;
}

std::uint32_t TextureStore::add_encoded_array(std::string_view key, std::span<const assets::TextureBlob> layers, LayerMeans means) {
    if (const std::uint32_t existing = find_offered(key)) return existing;
    const std::shared_ptr<StagedArray> staged = stage_encoded_array(layers, mip_limit_, means);
    return staged != nullptr ? add_encoded_array(key, *staged) : 0;
}

bool TextureStore::levels_of(std::span<const assets::TextureBlob> layers, std::uint32_t mip_limit, TextureLevels& out, LayerMeans means) const {
    if (layers.empty() || layers[0].mips.empty() || layers[0].faces != 1 || layers.size() > device_.capabilities().max_texture_layers) return false;
    const assets::TextureBlob& first = layers[0];
    // the levels every layer has; BC keeps the levels of whole blocks, ASTC takes partial blocks at any level
    std::uint32_t mips = static_cast<std::uint32_t>(first.mips.size());
    const std::uint32_t bw = rhi::format_block_width(first.format), bh = rhi::format_block_height(first.format);
    for (const assets::TextureBlob& l : layers) {
        if (l.format != first.format || l.width != first.width || l.height != first.height || l.faces != 1) return false;
        mips = std::min(mips, static_cast<std::uint32_t>(l.mips.size()));
    }
    if (!rhi::format_is_astc(first.format) && !rhi::format_is_etc2(first.format)) for (std::uint32_t m = 0; m < mips; ++m) if (first.mips[m].width % bw != 0 || first.mips[m].height % bh != 0) { mips = m; break; }
    if (mips == 0) return false;
    out = {};
    rhi::TextureDesc& td = out.full;
    td.type = rhi::TextureType::Texture2DArray;
    td.width = first.width; td.height = first.height;
    td.mips = mips;
    td.layers = static_cast<std::uint32_t>(layers.size());
    td.format = first.format;
    td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
    td.residency = rhi::BindlessResidency::Window;
    td.name = "renderer-encoded-array";
    out.skip = mip_skip_at(coarsest_only_ ? mips : mip_limit, first.width, first.height, mips);
    if (means == LayerMeans::Kept) for (const assets::TextureBlob& l : layers) out.means.push_back(mean_of_layer(l));
    // the levels as the device takes them: the blobs' own, 16-bit texels it does not filter as half floats, a format it lacks decoded to RGBA8
    const bool unorm16 = is_unorm16_format(td.format);
    const std::uint32_t need = unorm16 ? (rhi::TextureUsage::Sampled | rhi::TextureUsage::SampledLinear) : rhi::TextureUsage::Sampled;
    const bool native = native_chain(device_, first, mips, need);
    // single-channel depth decodes to R8Unorm where the device samples it, the rest to RGBA8
    const bool single_r8 = !native && !unorm16 && (first.format == rhi::Format::BC4Unorm || first.format == rhi::Format::EacR11Unorm) && device_.supports_format(rhi::Format::R8Unorm, rhi::TextureUsage::Sampled);
    if (!native) {
        if (unorm16) {
            out.origin.unfiltered = first.format;
            td.format = rhi::Format::RGBA16Float;
        } else {
            out.origin.decoded_from = first.format;
            td.format = single_r8 ? rhi::Format::R8Unorm : (first.srgb || rhi::format_is_srgb(first.format) ? rhi::Format::RGBA8Srgb : rhi::Format::RGBA8Unorm);
        }
        for (const assets::TextureBlob& l : layers) for (std::uint32_t m = 0; m < mips; ++m) {
            const assets::TextureMip& mip = l.mips[m];
            if (unorm16) { out.made.push_back(unorm16_blob_to_rgba16f(l.format, mip.width, mip.height, mip.bytes)); continue; }
            assets::Image img;
            std::string error;
            if (!assets::decode_texture(l.format, mip.width, mip.height, mip.bytes, img, error) || img.format != assets::PixelFormat::RGBA8) return false;
            if (!single_r8) { out.made.push_back(std::move(img.pixels)); continue; }
            std::vector<std::uint8_t>& red = out.made.emplace_back(static_cast<std::size_t>(img.width) * img.height);
            for (std::size_t i = 0; i < red.size(); ++i) red[i] = img.pixels[i * 4];
        }
    }
    for (std::uint32_t l = 0; l < td.layers; ++l) for (std::uint32_t m = 0; m < mips; ++m) {
        out.levels.push_back(native ? Bytes(layers[l].mips[m].bytes) : Bytes(out.made[static_cast<std::size_t>(l) * mips + m]));
        out.origin.all_bytes += out.levels.back().size();
    }
    return true;
}

std::vector<TextureStore::Bytes> TextureStore::kept_of(const TextureLevels& from) {
    std::vector<Bytes> kept;
    for (std::size_t i = 0; i < from.levels.size(); ++i) if (i % from.full.mips >= from.skip) kept.push_back(from.levels[i]);
    return kept;
}

std::shared_ptr<TextureStore::StagedArray> TextureStore::stage_encoded_array(std::span<const assets::TextureBlob> layers, std::uint32_t mip_limit, LayerMeans means) const {
    JAGE_PROFILE_ZONE("texture.stage-array", "renderer");
    TextureLevels from;
    if (!levels_of(layers, mip_limit, from, means)) return nullptr;
    auto staged = std::make_shared<StagedArray>(device_);
    StagedArray& a = *staged;
    a.full = from.full;
    a.mip_limit = mip_limit;
    a.skip = from.skip;
    a.unfiltered = from.origin.unfiltered;
    a.decoded_from = from.origin.decoded_from;
    a.all_bytes = from.origin.all_bytes;
    a.means = std::move(from.means);
    split_chain(from.full, from.levels, from.skip, rhi::Format::Unknown, a.level_bytes, a.left_out);
    const std::vector<Bytes> kept = kept_of(from);
    for (const Bytes& level : kept) a.kept_bytes += level.size();
    const rhi::TextureDesc desc = kept_levels(from.full, from.skip);
    rhi::BufferDesc bd;
    bd.size = staging_layout(desc, kept.size(), a.subs);
    bd.memory = rhi::MemoryKind::Upload;
    bd.usage = rhi::BufferUsage::CopySource;
    bd.name = "texture-staging-array";
    if (!levels_whole(desc, kept, a.subs)) return nullptr;
    if (shared_ != nullptr && a.kept_bytes >= kSharedFrom) for (const Bytes& level : kept) a.content = SharedContent::content_of(a.content, level);
    a.buffer = device_.create_buffer(bd);
    auto* to = a.buffer.valid() ? static_cast<std::uint8_t*>(device_.map(a.buffer)) : nullptr;
    if (to == nullptr) return nullptr;
    write_levels(to, desc, kept, a.subs);
    device_.unmap(a.buffer);
    return staged;
}

rhi::TextureDesc TextureStore::kept_levels(const rhi::TextureDesc& full, std::uint32_t skip) noexcept {
    rhi::TextureDesc desc = full;
    desc.width = std::max(1u, full.width >> skip);
    desc.height = std::max(1u, full.height >> skip);
    desc.mips = full.mips - skip;
    desc.usage |= rhi::TextureUsage::CopySource;  // a limit change copies the levels it keeps from it
    return desc;
}

void TextureStore::record_staged_array(StagedArray& a) const {
    if (!a.buffer.valid() || a.copies != nullptr || &a.device != &device_) return;
    const bool share = shared_ != nullptr && a.content != 0;
    if (share && shared_->holds(a.content, this)) return;  // the frame thread takes the texture another renderer made of them
    JAGE_PROFILE_ZONE("texture-array.record", "renderer");
    a.texture = device_.create_texture(kept_levels(a.full, a.skip));
    if (!a.texture.valid()) return;
    a.copies = device_.create_command_list(rhi::QueueType::Graphics, "texture-upload");
    if (a.copies == nullptr) { a.discard_recorded(); return; }
    a.copies->begin();
    record_copies(*a.copies, a.texture, a.buffer, a.subs, rhi::ResourceState::Common, share ? rhi::ResourceState::ShaderRead : rhi::ResourceState::CopyDest);
    a.copies->end();
    a.readable = share;
}

bool TextureStore::step_staged_array(StagedArray& a, std::uint64_t bytes) {
    if (!a.buffer.valid() || &a.device != &device_ || a.copies != nullptr || a.copied == a.subs.size()) return true;
    const bool share = shared_ != nullptr && a.content != 0;
    if (!a.texture.valid()) {
        if (share && shared_->holds(a.content, this)) return true;
        JAGE_PROFILE_ZONE("texture-array.make", "renderer");
        a.texture = device_.create_texture(kept_levels(a.full, a.skip));
        return !a.texture.valid();
    }
    JAGE_PROFILE_ZONE("texture-array.copy", "renderer");
    const bool first = a.copied == 0 && a.copied_rows == 0, bands = rhi::format_block_height(a.full.format) == 1;
    rhi::CommandList* cl = begin_upload_list("texture-upload");
    if (first) { const rhi::TextureBarrier to_copy[] = {{a.texture, rhi::ResourceState::Common, rhi::ResourceState::CopyDest}}; cl->barrier(to_copy, {}); }
    // whole levels up to `bytes`, or rows of a larger one where its texels lie in rows
    for (std::uint64_t left = std::max<std::uint64_t>(bytes, 1), taken = 0; a.copied < a.subs.size();) {
        const Sub& s = a.subs[a.copied];
        const std::uint32_t rest = s.height - a.copied_rows;
        const std::uint64_t fit = (left - taken) / std::max(s.pitch, 1u);
        if (fit < rest && taken != 0) break;
        const std::uint32_t rows = bands ? static_cast<std::uint32_t>(std::clamp<std::uint64_t>(fit, 1, rest)) : rest;
        rhi::TextureRegion region;
        region.layer = s.layer;
        region.mip = s.mip;
        if (rows != s.height) { region.y = a.copied_rows; region.width = s.width; region.height = rows; }
        cl->copy_buffer_to_texture(a.buffer, s.offset + std::uint64_t{a.copied_rows} * s.pitch, s.pitch, a.texture, region);
        taken += std::uint64_t{rows} * s.pitch;
        a.copied_rows += rows;
        if (a.copied_rows == s.height) { a.copied_rows = 0; ++a.copied; }
        if (taken >= left) break;
    }
    const bool last = a.copied == a.subs.size();
    if (last && share) { const rhi::TextureBarrier to_read[] = {{a.texture, rhi::ResourceState::CopyDest, rhi::ResourceState::ShaderRead}}; cl->barrier(to_read, {}); }
    if (last) a.readable = share;
    a.submitted = submit_upload_list(cl);
    return last;
}

std::uint32_t TextureStore::add_encoded_array(std::string_view key, StagedArray& a) {
    if (const std::uint32_t existing = find(key)) return existing;
    if (!a.buffer.valid() || &a.device != &device_) return 0;
    const bool share = shared_ != nullptr && a.content != 0;
    if (a.unfiltered != rhi::Format::Unknown) (void)resolve_unorm16_format(a.unfiltered);  // says it once a format
    const rhi::TextureDesc desc = kept_levels(a.full, a.skip);
    rhi::TextureHandle t;
    std::uint32_t held = share ? shared_->take(a.content, desc, this, t) : rhi::kInvalidBindless;
    if (held == rhi::kInvalidBindless) {
        std::uint64_t submit = 0;
        if (a.copies != nullptr && a.readable == share) {
            t = std::exchange(a.texture, {});
            submit = submit_recorded_list(std::exchange(a.copies, nullptr));
        } else if (a.copies == nullptr && a.texture.valid() && (a.copied < a.subs.size() || a.readable == share)) {
            while (!step_staged_array(a, ~std::uint64_t{0})) {}
            t = std::exchange(a.texture, {});
            submit = a.submitted;
        } else {
            t = device_.create_texture(desc);
            if (!t.valid()) return 0;
            rhi::CommandList* cl = begin_upload_list("texture-upload");
            record_copies(*cl, t, a.buffer, a.subs, rhi::ResourceState::Common, share ? rhi::ResourceState::ShaderRead : rhi::ResourceState::CopyDest);
            submit = submit_upload_list(cl);
        }
        if (share) held = shared_->keep(a.content, desc, this, t, submit);
    }
    a.discard_recorded();
    device_.destroy(std::exchange(a.buffer, {}));  // freed once these copies completed
    const std::uint32_t index = bind_upload(key, t, desc, a.kept_bytes, held, !share);
    if (index == 0) return 0;
    (void)keep_chain(key, a.full, desc, a.skip, index, rhi::Format::Unknown, std::move(a.level_bytes), std::move(a.left_out));
    keep_means(index, std::move(a.means));
    if (a.decoded_from != rhi::Format::Unknown) {
        decoded_held_bytes_ += a.kept_bytes;
        note_decoded(key, a.decoded_from, a.all_bytes);
    }
    return index;
}

TextureStore::Decoded TextureStore::decoded_held() const noexcept {
    return Decoded{derived_stats_.decoded + decoded_.textures, derived_stats_.decoded_bytes + decoded_held_bytes_};
}

void TextureStore::note_decoded(std::string_view key, rhi::Format format, std::uint64_t bytes) {
    ++decoded_.textures;
    decoded_.bytes += bytes;
    char mib[32];
    std::snprintf(mib, sizeof mib, "%.1f", static_cast<double>(decoded_.bytes) / (1024.0 * 1024.0));
    core::emit(core::Severity::Warning, "renderer", "texture " + std::string(key) + ": the device does not sample " + std::string(rhi::format_name(format)) + ", decoded to RGBA8 at load (" +
               std::to_string(decoded_.textures) + (decoded_.textures == 1 ? " texture, " : " textures, ") + mib + " MiB decoded so far)");
}

namespace {
// Each slice of a volume's RGBA8 texels as a level of its own.
bool volume_levels(std::uint32_t width, std::uint32_t height, std::uint32_t depth, std::span<const std::uint8_t> rgba, bool srgb, TextureStore::TextureLevels& out) {
    const std::size_t slice = static_cast<std::size_t>(width) * height * 4;
    if (slice == 0 || depth == 0 || rgba.size() < slice * depth) return false;
    out = {};
    rhi::TextureDesc& td = out.full;
    td.type = rhi::TextureType::Texture3D;
    td.width = width; td.height = height; td.depth = depth;
    td.format = srgb ? rhi::Format::RGBA8Srgb : rhi::Format::RGBA8Unorm;
    td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
    td.residency = rhi::BindlessResidency::Window;
    td.name = "renderer-volume";
    for (std::uint32_t z = 0; z < depth; ++z) out.levels.push_back(rgba.subspan(slice * z, slice));
    return true;
}
}  // namespace

std::uint32_t TextureStore::add_packed(std::string_view key, const assets::TextureFile& file, rhi::BindlessResidency residency) {
    if (const std::uint32_t existing = find_offered(key)) return existing;
    TextureLevels from;
    if (!file.packed() || !levels_of(file, from)) return 0;
    from.full.residency = residency;
    const auto index = upload(key, from.full, from.levels);
    if (index != 0) {
        by_key_.set(key, index, 4);
        set_sampler_settings(key, file.sampler);
    }
    return index;
}

bool TextureStore::levels_of(const assets::TextureFile& file, TextureLevels& out) const {
    if (file.packed()) {
        std::string error;
        if (!assets::texture_file_valid(file, error)) return false;
        const auto layout = texture_layout(file.format);
        auto& td = out.full;
        td.width = file.width;
        td.height = file.height;
        td.format = runtime_format(file.format, true, false);
        if (td.format == rhi::Format::Unknown) return false;
        td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest | rhi::TextureUsage::CopySource;
        td.residency = rhi::BindlessResidency::Window;
        td.name = "packed-texture";
        out.origin.packed = true;
        if (td.format == layout.storage) out.levels.emplace_back(file.rgba8);
        else {
            const auto stride = rhi::format_bytes_per_block(td.format);
            const auto count = static_cast<std::size_t>(td.width) * td.height;
            auto& converted = out.made.emplace_back(count * stride);
            for (std::size_t i = 0; i < count; ++i)
                store_texel(td.format, converted.data() + i * stride, load_texel(layout.storage, file.rgba8.data() + i * layout.bytes));
            out.levels.emplace_back(converted);
        }
        return true;
    }
    if (file.kind == assets::TextureFile::Kind::Texture3D) return volume_levels(file.width, file.height, file.depth, file.rgba8, file.srgb, out);
    if (file.kind != assets::TextureFile::Kind::Cube) return false;
    std::array<assets::Image, 6> faces;
    for (std::uint32_t f = 0; f < 6; ++f) faces[f] = assets::texture_file_face(file, f);
    if (!levels_of(faces, out)) return false;
    for (assets::Image& f : faces) out.made.push_back(std::move(f.pixels));  // the levels view them
    return true;
}

std::uint32_t TextureStore::add_volume(std::string_view key, std::uint32_t width, std::uint32_t height, std::uint32_t depth, std::span<const std::uint8_t> rgba, bool srgb, rhi::BindlessResidency residency) {
    if (const std::uint32_t existing = find_offered(key)) return existing;
    TextureLevels from;
    if (!volume_levels(width, height, depth, rgba, srgb, from)) return 0;
    from.full.residency = residency;
    return upload(key, from.full, from.levels);
}

std::array<std::uint32_t, 2> TextureStore::size(std::string_view key) const noexcept {
    if (const Cover* c = cover(key); c != nullptr && own_index(key) != 0) return {c->desc.width, c->desc.height};
    const auto it = sizes_.find(key);
    return it == sizes_.end() ? std::array<std::uint32_t, 2>{0, 0} : it->second;
}

rhi::Format TextureStore::format(std::string_view key) const noexcept {
    if (const Cover* c = cover(key); c != nullptr && own_index(key) != 0) return c->desc.format;
    return own_format(key);
}

rhi::Format TextureStore::own_format(std::string_view key) const noexcept {
    if (const auto it = descs_.find(key); it != descs_.end()) return it->second.second.format;
    const std::uint32_t index = own_index(key);
    if (index == 0) return rhi::Format::Unknown;
    for (const auto& [k, d] : descs_) if (index_of(k, d.first) == index) return d.second.format;
    return rhi::Format::Unknown;
}

bool TextureStore::premultiplied(std::string_view key) const noexcept {
    if (const Cover* c = cover(key); c != nullptr && own_index(key) != 0) return c->desc.premultiplied;
    if (const auto it = descs_.find(key); it != descs_.end()) return it->second.second.premultiplied;
    const std::uint32_t index = own_index(key);
    if (index == 0) return false;
    for (const auto& [k, d] : descs_) if (index_of(k, d.first) == index) return d.second.premultiplied;
    return false;
}

void TextureStore::Keys::set(std::string_view key, std::uint32_t index, int channels) {
    map_.insert_or_assign(std::string(key), index);
    const std::lock_guard lock(mutex_);
    channels_.insert_or_assign(std::string(key), index != 0 ? channels : 0);
}

void TextureStore::Keys::erase(std::string_view key) {
    if (const auto it = map_.find(key); it != map_.end()) map_.erase(it);
    const std::lock_guard lock(mutex_);
    if (const auto it = channels_.find(key); it != channels_.end()) channels_.erase(it);
}

void TextureStore::Keys::rename(std::string_view key, const std::string& to) {
    const auto it = map_.find(key);
    if (it == map_.end()) return;
    const std::uint32_t index = it->second;
    const int read = channels(key);
    erase(key);
    set(to, index, read);
}

int TextureStore::Keys::channels(std::string_view key) const {
    const std::lock_guard lock(mutex_);
    const auto it = channels_.find(key);
    return it == channels_.end() ? 0 : it->second;
}

bool TextureStore::holds(const std::string& reference, int min_channels, std::string& store_key) const {
    const int channels = by_key_.channels(reference);
    store_key = channels == 0 || channels >= min_channels ? reference : wide_texture_key(reference, min_channels);
    return channels != 0 && (channels >= min_channels || by_key_.channels(store_key) != 0);
}

std::uint64_t TextureStore::image_bytes_of(std::string_view key) const {
    const auto it = image_bytes_by_key_.find(key_of(own_index(key)));
    return it == image_bytes_by_key_.end() ? 0 : it->second;
}

std::uint32_t TextureStore::own_index(std::string_view key) const noexcept { const auto it = by_key_.find(key); return it == by_key_.end() ? 0 : it->second; }
std::uint32_t TextureStore::find(std::string_view key) const noexcept {
    touched(key);
    const std::uint32_t own = own_index(key);
    const Cover* const c = own == 0 ? nullptr : cover(key);
    return c == nullptr ? own : c->index;
}
const TextureStore::Cover* TextureStore::cover(std::string_view key) const noexcept {
    if (covers_.empty()) return nullptr;
    auto it = covers_.find(key);
    if (it == covers_.end()) it = covers_.find(key.substr(0, key.find('#')));
    return it == covers_.end() ? nullptr : &it->second;
}
std::uint64_t TextureStore::stand_in_bytes() const noexcept {
    std::uint64_t bytes = 0;
    std::set<std::uint32_t> counted;
    for (const auto& [name, c] : covers_) if (counted.insert(c.index).second) bytes += tool_texture_bytes(c.desc);
    return bytes;
}
void TextureStore::leave_cover(std::uint32_t index) {
    if (window_registry_ != nullptr) { removed_indices_.push_back(index); window_registry_->drop_texture(index); }
    if (means_.erase(index)) ++mean_revision_;
    key_by_index_.erase(index);
}
std::vector<std::string> TextureStore::set_stand_ins(std::span<const StandIn> now) {
    std::map<std::string, Cover, std::less<>> covers;
    for (const StandIn& s : now) {
        if (!device_.alive(s.texture)) continue;
        const Cover c{s.texture, device_.texture_desc(s.texture), device_.bindless_index(s.texture)};
        for (const std::string& name : s.names) covers.insert_or_assign(name, c);
    }
    std::set<std::string, std::less<>> names;
    std::set<std::uint32_t> before, after;
    for (const auto& [name, c] : covers_) {
        before.insert(c.index);
        if (const auto it = covers.find(name); it == covers.end() || !(it->second.texture == c.texture)) names.insert(name);
    }
    for (const auto& [name, c] : covers) {
        after.insert(c.index);
        if (const auto it = covers_.find(name); it == covers_.end() || !(it->second.texture == c.texture)) names.insert(name);
    }
    covers_ = std::move(covers);
    for (const std::uint32_t index : before) {
        if (!after.contains(index)) { leave_cover(index); continue; }
        // one that went from one place to another is named by its new one
        const auto named = key_by_index_.find(index);
        if (named == key_by_index_.end()) continue;
        if (const Cover* const c = cover(named->second); c == nullptr || c->index != index) key_by_index_.erase(named);
    }
    // a name is a material's reference, whether or not it is a key itself
    std::vector<std::string> keys(names.begin(), names.end());
    for (const auto& [key, own] : by_key_) {
        const std::string_view base = std::string_view(key).substr(0, key.find('#'));
        const bool whole = names.contains(key);
        if (!whole && names.contains(base)) keys.push_back(key);
        name_cover(key, own);
    }
    stream_sources_.clear();
    return keys;
}
// What a record's index tells of its texture: the key, and the mean of what lies under it.
void TextureStore::name_cover(const std::string& key, std::uint32_t own) {
    const Cover* const c = cover(key);
    if (c == nullptr || key_by_index_.contains(c->index)) return;
    key_by_index_[c->index] = key;
    if (window_registry_ != nullptr && c->desc.residency == rhi::BindlessResidency::Global) window_registry_->add_drawn_global(c->index);
    if (const auto m = means_.find(own); m != means_.end()) keep_means(c->index, std::vector<TextureMean>(m->second));
}
std::vector<std::string> TextureStore::take_covered() {
    for (const std::string& key : covered_) if (const std::uint32_t own = own_index(key); own != 0) name_cover(key, own);
    if (!covered_.empty()) stream_sources_.clear();
    return std::exchange(covered_, {});
}
std::string_view TextureStore::key_of(std::uint32_t index) const noexcept {
    if (index == 0) return {};
    const auto it = key_by_index_.find(index);
    return it == key_by_index_.end() ? std::string_view{} : std::string_view(it->second);
}
std::uint32_t TextureStore::mip_count(std::string_view key) const noexcept {
    if (const Cover* c = cover(key); c != nullptr && own_index(key) != 0) return c->desc.mips;
    const auto it = mip_counts_.find(key);
    return it == mip_counts_.end() ? 0 : it->second;
}

std::vector<rhi::TextureBarrier> TextureStore::pending_barriers() {
    std::vector<rhi::TextureBarrier> out;
    for (const rhi::TextureHandle& t : fresh_) out.push_back(rhi::TextureBarrier{t, rhi::ResourceState::CopyDest, rhi::ResourceState::ShaderRead});
    fresh_.clear();
    return out;
}

// ---- materials ----------------------------------------------------------------------

MaterialStore::~MaterialStore() {
    if (buffer_.valid()) device_.destroy(buffer_);
    if (layer_buffer_.valid()) device_.destroy(layer_buffer_);
    if (extension_buffer_.valid()) device_.destroy(extension_buffer_);
    if (constant_buffer_.valid()) device_.destroy(constant_buffer_);
    if (graph_buffer_.valid()) device_.destroy(graph_buffer_);
    if (global_buffer_.valid()) device_.destroy(global_buffer_);
    for (const Basemap& b : basemaps_) { if (b.albedo.valid()) device_.destroy(b.albedo); if (b.metallic.valid()) device_.destroy(b.metallic); }
}

// Places a material's textures in one bindless window through the registry (manual 15, "Texture windows").
namespace {
// Terrain Lit's array units on texture slots (manual 07, "Texture slots"), one of them the decal buffers'
constexpr std::uint32_t kTerrainLitArrayUnits = 5;
}  // namespace

std::vector<MaterialStore::GraphTwin> MaterialStore::graph_twin_requests(std::span<const std::uint32_t> words, std::span<const std::uint32_t> texture_words, std::span<const std::uint32_t> sampler_words) {
    std::vector<GraphTwin> out;
    for (const std::uint32_t t : texture_words)
        for (const std::uint32_t s : sampler_words)
            if (t + 1 < words.size() && s < words.size() && words[t] != 0 && words[s] != words[t + 1]) out.push_back(GraphTwin{t, s, words[s], words[t]});
    return out;
}

std::uint32_t MaterialStore::place(GpuMaterial& record, std::uint32_t window, std::vector<std::uint32_t*> extra_fields, std::uint32_t& held, std::vector<std::uint32_t>& sources, std::span<GraphTwin> graph_twins, std::string_view key, const GraphShader* graph) {
    std::vector<std::uint32_t*> fields = {&record.base_map, &record.metallic_gloss_map, &record.bump_map, &record.occlusion_map, &record.emission_map, &record.detail_albedo_map, &record.detail_normal_map, &record.detail_mask, &record.parallax_map, &record.clear_coat_map,
                                          &record.splat_array, &record.normal_array, &record.mask_array, &record.control_array, &record.holes_map};
    fields.insert(fields.end(), extra_fields.begin(), extra_fields.end());  // a large-world record's texture fields
    GpuSkinOverlay skin_ov{};
    const bool is_skin = (record.features & GpuMaterial::kFeatureSkin) != 0u;
    if (is_skin) {
        skin_ov = read_skin_overlay(record);
        fields.push_back(&skin_ov.thickness_map);
        fields.push_back(&skin_ov.lookup_texture);
    }
    // texture slots: a texture read with another sampler than its own reads a twin index of it, within the free units and entries
    std::vector<WindowRegistry::Twin> twins;
    std::string skipped;
    const bool slots = registry_->per_set();
    std::vector<std::uint32_t> distinct;
    for (const std::uint32_t* f : fields)
        if (*f != 0 && *f != rhi::kInvalidBindless && std::find(distinct.begin(), distinct.end(), *f) == distinct.end()) distinct.push_back(*f);
    const auto room = [&](std::uint32_t units) { const std::uint32_t used = static_cast<std::uint32_t>(distinct.size()); return used < units ? units - used : 0u; };
    std::uint32_t window_room = room(device_.capabilities().window_handles);
    const auto kind = [&](std::uint32_t texture) -> std::size_t {
        if (graph != nullptr) {
            for (std::size_t i = 0; i < extra_fields.size() && i < graph->texture_types.size(); ++i)
                if (*extra_fields[i] == texture) return static_cast<std::size_t>(graph->texture_types[i]);
        }
        if (texture == record.splat_array || texture == record.normal_array || texture == record.mask_array || texture == record.control_array)
            return static_cast<std::size_t>(rhi::TextureType::Texture2DArray);
        return static_cast<std::size_t>(rhi::TextureType::Texture2D);
    };
    auto budget = graph != nullptr ? graph->units : std::array<std::uint32_t, 4>{13, kTerrainLitArrayUnits, 0, 1};
    auto& array_room = budget[static_cast<std::size_t>(rhi::TextureType::Texture2DArray)];
    budget[0] -= std::min(budget[0], 4u);
    if (array_room > 0) --array_room;
    for (const std::uint32_t texture : distinct) {
        auto& remaining = budget[kind(texture)];
        if (remaining > 0) --remaining;
    }
    // a (texture, sampler) pair asked before takes no further unit
    std::vector<std::array<std::uint32_t, 2>> asked;
    const auto ask = [&](std::uint32_t* field, std::uint32_t sampler, std::uint32_t& units_left) {
        const std::array<std::uint32_t, 2> pair = {*field, sampler};
        if (std::find(asked.begin(), asked.end(), pair) == asked.end()) {
            if (units_left == 0 || window_room == 0) return false;
            asked.push_back(pair);
            --units_left;
            --window_room;
        }
        twins.push_back(WindowRegistry::Twin{field, sampler});
        return true;
    };
    if (slots && (record.flags & kTerrain) != 0 && std::size_t{record.terrain_layer_first} + record.terrain_layer_count <= terrain_layers_.size()) {
        layer_twins_.resize(terrain_layers_.size(), std::array<std::uint32_t, 3>{});
        static const char* const kinds[3] = {"splat", "normal", "mask"};
        for (std::uint32_t i = record.terrain_layer_first; i < record.terrain_layer_first + record.terrain_layer_count; ++i) {
            const GpuTerrainLayer& l = terrain_layers_[i];
            const std::array<std::uint32_t, 3> arrays = {record.splat_array, record.normal_array, record.mask_array};
            const std::array<std::uint32_t, 3> own = {l.splat_sampler, l.normal_sampler, l.mask_sampler}, shared = {record.splat_sampler, record.normal_sampler, record.mask_sampler};
            for (std::size_t k = 0; k < 3; ++k) {
                const bool wants = own[k] != shared[k] && arrays[k] != 0 && arrays[k] != rhi::kInvalidBindless;
                layer_twins_[i][k] = wants ? arrays[k] : 0u;
                if (wants && !ask(&layer_twins_[i][k], own[k], array_room)) {
                    layer_twins_[i][k] = 0;
                    skipped += (skipped.empty() ? "" : ", ") + std::string("layer ") + std::to_string(i - record.terrain_layer_first) + " " + kinds[k];
                }
            }
        }
        layers_dirty_ = true;
    }
    if (slots && !graph_twins.empty()) {
        for (GraphTwin& g : graph_twins) {
            const auto type = kind(g.index);
            if (graph != nullptr && !graph->sampler_texture_types[type]) {
                g.index = 0;
                continue;
            }
            if (!ask(&g.index, g.sampler, budget[type])) {
                g.index = 0;
                skipped += (skipped.empty() ? "" : ", ") + std::string("the texture at word ") + std::to_string(g.texture_word) + " with the Sampler State at word " + std::to_string(g.sampler_word);
            }
        }
    } else {
        for (GraphTwin& g : graph_twins) g.index = 0;
    }
    if (!skipped.empty() && !key.empty() && twin_warnings_[std::string(key)] != skipped) {
        twin_warnings_[std::string(key)] = skipped;
        core::emit(core::Severity::Warning, "renderer", "material " + std::string(key) + ": texture slots have no unit for a second sampler of " + skipped + ": it reads with its texture's own sampler (manual 15, \"Texture windows\")");
    }
    const std::uint32_t placed = registry_->place(fields, WindowRegistry::Holder::Material, window, &held, &sources, twins);
    if (is_skin) write_skin_overlay(record, skin_ov);
    return placed;
}
void MaterialStore::hold(std::uint32_t index, std::uint32_t held, std::vector<std::uint32_t> sources) {
    if (index >= texture_sources_.size()) texture_sources_.resize(index + 1);
    auto& previous = texture_sources_[index];
    if (previous != sources) {
        for (const auto texture : previous) {
            const auto it = texture_materials_.find(texture);
            if (it == texture_materials_.end()) continue;
            it->second.erase(index);
            if (it->second.empty()) texture_materials_.erase(it);
        }
        // Baked maps without a store key have no store removal to follow.
        for (const auto texture : sources)
            if (sampler_source_ && !sampler_source_->key_of(texture).empty()) texture_materials_[texture].insert(index);
        previous = std::move(sources);
    }
    if (index >= held_.size()) held_.resize(index + 1, kAnyWindow);
    const std::uint32_t old = held_[index];
    held_[index] = held;
    if (old != kAnyWindow) registry_->drop(old);
}

std::uint64_t MaterialStore::shadow_hash(std::uint32_t handle) const noexcept {
    const std::uint32_t index = slot_of(handle);
    if (index >= records_.size()) return 0u;
    const GpuMaterial& r = records_[index];
    std::uint64_t h = core::xxh64(shaders_[index].data(), shaders_[index].size());
    h = core::hash_combine(h, r.flags);
    h = core::hash_combine(h, r.render_state);
    h = core::hash_combine(h, core::xxh64(r.wind, sizeof r.wind));
    if ((r.flags & kAlphaClip) != 0u) {
        h = core::hash_combine(h, core::xxh64(&r.alpha_cutoff, sizeof r.alpha_cutoff));
        h = core::hash_combine(h, core::xxh64(&r.base_color[3], sizeof r.base_color[3]));
        const std::uint32_t clip_features = r.features & (GpuMaterial::kFeatureSixWaySmoke | GpuMaterial::kFeatureAlphaGradient | GpuMaterial::kFeatureBaseMapPremultiplied);
        h = core::hash_combine(h, clip_features);
        h = core::hash_combine(h, core::xxh64(r.alpha_gradient, sizeof r.alpha_gradient));
        h = core::hash_combine(h, core::xxh64(r.tiling_offset, sizeof r.tiling_offset));
        const std::uint32_t maps[4] = {r.base_map, r.sampler, r.detail_albedo_map, r.detail_albedo_sampler};
        h = core::hash_combine(h, core::xxh64(maps, sizeof maps));
    }
    if ((r.flags & kTerrainHoles) != 0u) {
        const std::uint32_t holes[2] = {r.holes_map, r.holes_sampler};
        h = core::hash_combine(h, core::xxh64(holes, sizeof holes));
        h = core::hash_combine(h, core::xxh64(r.tiling_offset, sizeof r.tiling_offset));
    }
    if (graph_blocks_.contains(index) || (index < extension_slots_.size() && extension_slots_[index] != 0u))
        h = core::hash_combine(h, revisions_[index]);
    return h;
}

// A ready pair takes the same slot before any camera reads it. Compaction may have moved that slot.
void MaterialStore::begin_water_changes(bool threaded) {
    hold_water_ = threaded;
    water_pending_ = false;
    std::erase_if(water_changes_, [&](const auto& entry) {
        const auto& [handle, change] = entry;
        const std::uint32_t slot = live_slot(handle);
        if (slot == kNoMaterial || shaders_[slot] != kJageWater || extension_slots_[slot] != change.bytes.size()) return true;
        if (threaded && !change.ready) return false;
        const auto offset = records_[slot].extension;
        records_[slot] = change.record;
        records_[slot].extension = offset;
        std::copy(change.bytes.begin(), change.bytes.end(), extensions_.data() + offset);
        ++revisions_[slot];
        dirty_ = constants_dirty_ = extensions_dirty_ = true;
        return true;
    });
    for (auto& [handle, change] : water_changes_) { change.seen = change.asked; change.asked = false; }
}

std::uint32_t MaterialStore::add(std::string_view key, const GpuMaterial& record_in, std::string_view shader, bool transparent, bool double_sided, std::uint32_t window_hint, std::span<const GpuTerrainLayer> terrain_layers, std::uint32_t basemap_resolution, const MaterialRecord* extension, std::uint32_t stencil_state, std::uint8_t stencil_ref) {
    GpuMaterial record = record_in;
    // a sampler field left at kRecordSampler takes the record's `sampler`
    for (std::uint32_t* f : {&record.metallic_gloss_sampler, &record.bump_sampler, &record.occlusion_sampler, &record.emission_sampler, &record.detail_albedo_sampler, &record.detail_normal_sampler, &record.detail_mask_sampler, &record.parallax_sampler,
                             &record.clear_coat_sampler, &record.holes_sampler, &record.splat_sampler, &record.normal_sampler, &record.mask_sampler, &record.control_sampler})
        if (*f == GpuMaterial::kRecordSampler) *f = record.sampler;
    if ((record.features & GpuMaterial::kFeatureSkin) != 0u) {
        GpuSkinOverlay ov = read_skin_overlay(record);
        if (ov.thickness_sampler == GpuMaterial::kRecordSampler) ov.thickness_sampler = record.sampler;
        if (ov.lookup_sampler == GpuMaterial::kRecordSampler) ov.lookup_sampler = record.sampler;
        write_skin_overlay(record, ov);
    }
    record.flags |= shader_flags(shader);
    if (shader == "Toon" || shader == "Flat") record.variant |= kLitStylised;
    if (transparent) record.flags |= kTransparent;
    if (double_sided) record.flags |= kDoubleSided;
    if (record.queue == 0) record.queue = (record.flags & kTransparent) != 0 ? 3000u : 2000u;  // RenderQueue.Transparent and RenderQueue.Geometry
    // a large-world record, its texture fields placed in the material's window
    std::vector<std::uint8_t> ext;
    std::vector<std::uint32_t*> ext_fields;
    std::vector<std::uint32_t> ext_samplers;
    std::vector<std::array<std::uint32_t, 2>> ext_pairs;
    if (extension != nullptr && !extension->bytes.empty()) {
        ext = extension->bytes;
        for (const std::uint32_t offset : extension->textures) ext_fields.push_back(reinterpret_cast<std::uint32_t*>(ext.data() + offset));
        for (const std::uint32_t offset : extension->samplers) if (offset != MaterialRecord::kNoSampler) ext_samplers.push_back(offset);
        for (std::size_t i = 0; i < extension->textures.size(); ++i) ext_pairs.push_back({extension->textures[i], i < extension->samplers.size() ? extension->samplers[i] : MaterialRecord::kNoSampler});
    }
    const bool existed_before = by_key_.contains(key);
    if (!free_.empty() && !existed_before) (void)take_free_slot(key);
    const auto existing = by_key_.find(key);
    if (existing == by_key_.end() && records_.size() >= kSlotMask && key != "$default") return slot_limit_reached(key);
    const std::uint32_t index = existing != by_key_.end() ? existing->second : static_cast<std::uint32_t>(records_.size());
    if (existed_before && shaders_[index] == kJageWater) {
        const std::uint32_t handle = handle_at(index);
        const GpuMaterial& old = records_[index];
        const auto surface = [](std::uint32_t v) { return v < kWaterMediumVariant || (v >= kWaterHullVariant && v < kWaterVariants); };
        if (hold_water_ && shader == kJageWater && surface(old.variant) && surface(record.variant) && old.variant != record.variant &&
            ext.size() == sizeof(GpuWaterSurface) && extension_slots_[index] == ext.size() && old.render_state == record.render_state && old.queue == record.queue) {
            WaterChange& change = water_changes_[handle];
            if (change.record.variant != record.variant) change = {};
            change.record = record;
            change.bytes = std::move(ext);
            ++revisions_[index];
            return handle;
        }
        water_changes_.erase(handle);
    }
    const bool ground = shader == kGroundSplatShader && registry_->per_set() && device_.capabilities().binding == rhi::BindingModel::TextureSlots;
    const auto git = existed_before ? global_reads_.find(index) : global_reads_.end();
    const bool had_ground = git != global_reads_.end() && git->second.ground;
    if (existing != by_key_.end() && graph_blocks_.contains(index)) drop_graph(index);
    bool made_basemap = false;
    if ((record.flags & kTerrain) != 0 || !terrain_layers.empty()) {
        std::vector<GpuTerrainLayer> resolved_layers;
        resolved_layers.reserve(terrain_layers.size());
        for (GpuTerrainLayer layer : terrain_layers) {
            if (layer.splat_sampler == GpuMaterial::kRecordSampler) layer.splat_sampler = record.splat_sampler;
            if (layer.normal_sampler == GpuMaterial::kRecordSampler) layer.normal_sampler = record.normal_sampler;
            if (layer.mask_sampler == GpuMaterial::kRecordSampler) layer.mask_sampler = record.mask_sampler;
            resolved_layers.push_back(layer);
        }
        const bool same_layers = existed_before && records_[index].terrain_layer_count == resolved_layers.size()
            && records_[index].terrain_layer_first + resolved_layers.size() <= terrain_layers_.size()
            && (resolved_layers.empty() || std::memcmp(terrain_layers_.data() + records_[index].terrain_layer_first, resolved_layers.data(), resolved_layers.size() * sizeof(GpuTerrainLayer)) == 0);
        const auto old_bm = existed_before ? std::find_if(basemaps_.begin(), basemaps_.end(), [&](const Basemap& b) { return live_slot(b.material) == index; }) : basemaps_.end();
        const bool same_bm = same_layers && ((basemap_resolution == 0 && old_bm == basemaps_.end())
            || (basemap_resolution > 0 && old_bm != basemaps_.end() && old_bm->resolution == basemap_resolution && old_bm->saved_basemap_distance == record.basemap_distance && old_bm->albedo.valid() && old_bm->metallic.valid()));
        if (same_bm && ext.empty() && !ground && !had_ground && extension_slots_[index] == 0
            && shaders_[index] == shader && stencil_states_[index] == stencil_state && stencil_refs_[index] == stencil_ref) {
            GpuMaterial probe = record;
            probe.terrain_layer_first = records_[index].terrain_layer_first;
            probe.terrain_layer_count = records_[index].terrain_layer_count;
            if (old_bm != basemaps_.end()) {
                probe.basemap_distance = records_[index].basemap_distance;
                probe.base_map = device_.bindless_index(old_bm->albedo);
                probe.metallic_gloss_map = device_.bindless_index(old_bm->metallic);
            }
            std::vector<std::uint32_t> probe_sources;
            std::uint32_t probe_held = kAnyWindow;
            const std::uint32_t probe_win = place(probe, window_hint, {}, probe_held, probe_sources);
            if (probe_win == windows_[index] && std::memcmp(&records_[index], &probe, sizeof(GpuMaterial)) == 0) {
                hold(index, probe_held, std::move(probe_sources));
                return handle_at(index);
            }
            if (probe_held != kAnyWindow) registry_->drop(probe_held);
        }
        // Terrain Lit's and the world terrain's layers append (a re-added material keeps its old records unused)
        record.terrain_layer_first = static_cast<std::uint32_t>(terrain_layers_.size());
        record.terrain_layer_count = static_cast<std::uint32_t>(resolved_layers.size());
        terrain_layers_.insert(terrain_layers_.end(), resolved_layers.begin(), resolved_layers.end());
        layers_dirty_ = true;
        // source: own, manual 15 "Terrain Lit"
        if (basemap_resolution > 0) {
            Basemap bm;
            bm.material = index | (index < generations_.size() ? static_cast<std::uint32_t>(generations_[index]) << kSlotBits : 0u);
            bm.resolution = basemap_resolution;
            rhi::TextureDesc td;
            td.width = td.height = basemap_resolution;
            td.format = rhi::Format::RGBA8Srgb;  // colour is stored sRGB, as in every colour target
            td.usage = rhi::TextureUsage::RenderTarget | rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless;
            td.residency = rhi::BindlessResidency::Window;
            td.name = "terrain-basemap";
            bm.albedo = device_.create_texture(td);
            constexpr std::uint32_t metallic_block = 4;  // One byte per 64 bytes of colour and smoothness.
            td.width = td.height = std::max(1u, basemap_resolution / metallic_block);
            td.format = rhi::Format::R8Unorm;
            td.name = "terrain-basemap-metallic";
            bm.metallic = device_.create_texture(td);
            if (bm.albedo.valid() && bm.metallic.valid()) {
                bm.saved_basemap_distance = record.basemap_distance;
                record.basemap_distance = 1e30f;
                record.base_map = device_.bindless_index(bm.albedo);
                record.metallic_gloss_map = device_.bindless_index(bm.metallic);
                for (Basemap& old : basemaps_) if (live_slot(old.material) == index) { if (old.albedo.valid()) device_.destroy(old.albedo); if (old.metallic.valid()) device_.destroy(old.metallic); bm.source = old.source; old.material = 0xFFFFFFFFu; }
                std::erase_if(basemaps_, [](const Basemap& b) { return b.material == 0xFFFFFFFFu; });
                basemaps_.push_back(bm);
                made_basemap = true;
            }
        }
    }
    take_terrain_sample_textures(record, shader);
    if (device_.capabilities().binding == rhi::BindingModel::TextureSlots) {
        std::vector<std::uint32_t> distinct;
        const auto count = [&](std::uint32_t t) { if (t != 0 && t != rhi::kInvalidBindless && std::find(distinct.begin(), distinct.end(), t) == distinct.end()) distinct.push_back(t); };
        for (const std::uint32_t t : {record.base_map, record.metallic_gloss_map, record.bump_map, record.occlusion_map, record.emission_map, record.detail_albedo_map, record.detail_normal_map, record.detail_mask,
                                      record.parallax_map, record.clear_coat_map, record.holes_map, record.splat_array, record.normal_array, record.mask_array, record.control_array}) count(t);
        for (const std::uint32_t* f : ext_fields) count(*f);
        slot_limit_error(key, static_cast<std::uint32_t>(distinct.size()));
    }
    // texture slots: the ground splat form reads its maps through a block of its own and its window
    if (ground) record.form_globals = global_slot("$material/" + std::string(key) + "/" + std::string(kGroundSplatBlock), kGroundSplatSlots);
    const auto adopt_ground = [&](std::uint32_t at) {
        if (shader == kGroundSplatShader) material_global_names_[at].assign(kGroundSplatGlobals, kGroundSplatGlobals + 4);
        else material_global_names_.erase(at);
        if (!ground) { global_reads_.erase(at); return; }
        GlobalReads g;
        g.ground = true;
        g.slots = {record.form_globals};
        for (std::size_t i = 0; i < 4; ++i) g.reads.push_back(GlobalTextureRead{std::string(kGroundSplatGlobals[i]), 0, 3});
        global_reads_[at] = std::move(g);
        place_global_reads(at);
    };
    std::vector<std::uint32_t> sources;
    std::uint32_t held = kAnyWindow;
    const std::uint32_t window = place(record, window_hint, ext_fields, held, sources, {}, key);
    // The record's slot, 16-byte aligned: a re-added material rewrites its slot when the size stays, else compacts.
    const std::uint32_t slot = static_cast<std::uint32_t>((ext.size() + 15u) & ~std::size_t{15u});
    ext.resize(slot, 0);
    std::uint32_t old_offset = 0xFFFFFFFFu, old_slot = 0;
    if (existing != by_key_.end()) { old_offset = records_[index].extension; old_slot = extension_slots_[index]; }
    const bool same_ext = existed_before && old_slot == slot
        && (slot == 0 || (old_offset + slot <= extensions_.size() && std::memcmp(extensions_.data() + old_offset, ext.data(), slot) == 0))
        && extension_samplers_[index] == ext_samplers && extension_pairs_[index] == ext_pairs;
    if (existed_before && same_ext && !made_basemap && ground == had_ground
        && windows_[index] == window && shaders_[index] == shader
        && stencil_states_[index] == stencil_state && stencil_refs_[index] == stencil_ref) {
        GpuMaterial probe = record;
        probe.extension = slot != 0 ? old_offset : 0xFFFFFFFFu;
        if (std::memcmp(&records_[index], &probe, sizeof(GpuMaterial)) == 0) {
            hold(index, held, std::move(sources));
            return handle_at(index);
        }
    }
    if (old_slot != 0 && old_slot == slot) {
        std::copy(ext.begin(), ext.end(), extensions_.begin() + static_cast<std::ptrdiff_t>(old_offset));
        record.extension = old_offset;
        extensions_dirty_ = true;
    } else {
        if (old_slot != 0) {
            extensions_.erase(extensions_.begin() + static_cast<std::ptrdiff_t>(old_offset), extensions_.begin() + static_cast<std::ptrdiff_t>(old_offset) + static_cast<std::ptrdiff_t>(old_slot));
            for (std::size_t i = 0; i < records_.size(); ++i) if (i != index && extension_slots_[i] != 0 && records_[i].extension > old_offset) { records_[i].extension -= old_slot; revise(i); }
            extensions_dirty_ = true;
        }
        if (slot != 0) {
            record.extension = static_cast<std::uint32_t>(extensions_.size());
            extensions_.insert(extensions_.end(), ext.begin(), ext.end());
            extensions_dirty_ = true;
        }
    }
    const bool now_imp_tb = shader == "Impostor" && record.soft_particle_fade[0] > 0.0f;
    if (existing != by_key_.end()) {
        const bool was_imp_tb = shaders_[index] == "Impostor" && records_[index].soft_particle_fade[0] > 0.0f;
        if (!was_imp_tb && now_imp_tb) ++terrain_sample_shaders_;
        else if (was_imp_tb && !now_imp_tb && terrain_sample_shaders_ != 0u) --terrain_sample_shaders_;
        records_[index] = record; windows_[index] = window; hold(index, held, std::move(sources)); note_shader_leaves(index, shader); shaders_[index] = std::string(shader); keys_[index] = std::string(key); orders_[index] = core::fnv1a64(key); stencil_states_[index] = stencil_state; stencil_refs_[index] = stencil_ref; extension_slots_[index] = slot; extension_samplers_[index] = std::move(ext_samplers); extension_pairs_[index] = std::move(ext_pairs); revise(index); dirty_ = true; constants_dirty_ = true; (void)pair_table_samplers(index); if (made_basemap) attach_bake_source(index); adopt_ground(index); return handle_at(index);
    }
    if (now_imp_tb) ++terrain_sample_shaders_;
    records_.push_back(record);
    generations_.push_back(0);
    windows_.push_back(window);
    hold(static_cast<std::uint32_t>(records_.size() - 1), held, std::move(sources));
    revisions_.push_back(1);
    shaders_.emplace_back(shader);
    keys_.emplace_back(key);
    orders_.push_back(core::fnv1a64(key));
    stencil_states_.push_back(stencil_state);
    stencil_refs_.push_back(stencil_ref);
    extension_slots_.push_back(slot);
    extension_samplers_.push_back(std::move(ext_samplers));
    extension_pairs_.push_back(std::move(ext_pairs));
    by_key_[std::string(key)] = index;
    dirty_ = true;
    constants_dirty_ = true;
    (void)pair_table_samplers(index);
    if (made_basemap) attach_bake_source(index);
    adopt_ground(index);
    return handle_at(index);
}

// The bake reads the layers through this record and its window, never the base map it draws into (manual 15, "Terrain Lit").
void MaterialStore::attach_bake_source(std::uint32_t material) {
    const auto bm = std::find_if(basemaps_.begin(), basemaps_.end(), [&](const Basemap& b) { return live_slot(b.material) == material; });
    if (bm == basemaps_.end()) return;
    GpuMaterial source = records_[material];
    source.base_map = 0;
    source.metallic_gloss_map = 0;
    source.holes_map = 0;
    std::vector<std::uint32_t> sources;
    std::uint32_t index = live_slot(bm->source);
    // The bake needs its own layer indices in its window.
    if (registry_->per_set() && source.terrain_layer_count > 0 && std::size_t{source.terrain_layer_first} + source.terrain_layer_count <= terrain_layers_.size()) {
        const bool reuse = index < records_.size() && index != material && records_[index].terrain_layer_count == source.terrain_layer_count &&
                           records_[index].terrain_layer_first != source.terrain_layer_first && std::size_t{records_[index].terrain_layer_first} + source.terrain_layer_count <= terrain_layers_.size();
        const std::uint32_t to = reuse ? records_[index].terrain_layer_first : static_cast<std::uint32_t>(terrain_layers_.size());
        if (!reuse) terrain_layers_.resize(terrain_layers_.size() + source.terrain_layer_count);
        std::copy_n(terrain_layers_.data() + source.terrain_layer_first, source.terrain_layer_count, terrain_layers_.data() + to);
        source.terrain_layer_first = to;
        layers_dirty_ = true;
    }
    std::uint32_t held = kAnyWindow;
    const std::uint32_t window = place(source, windows_[material], {}, held, sources);
    if (index >= records_.size() || index == material) {
        if (!free_.empty()) {
            index = *free_.begin();
            free_.erase(free_.begin());
        } else {
            if (records_.size() >= kSlotMask) { bm->source = kNoMaterial; return; }
            index = static_cast<std::uint32_t>(records_.size());
            records_.emplace_back();
            generations_.push_back(0);
            windows_.push_back(0);
            revisions_.push_back(0);
            shaders_.emplace_back();
            keys_.emplace_back();
            orders_.push_back(0);
            stencil_states_.push_back(0);
            stencil_refs_.push_back(0);
            extension_slots_.push_back(0);
            extension_samplers_.emplace_back();
            extension_pairs_.emplace_back();
        }
    }
    records_[index] = source;
    windows_[index] = window;
    hold(index, held, std::move(sources));
    note_shader_leaves(index, shaders_[material]);
    shaders_[index] = shaders_[material];
    keys_[index].clear();
    orders_[index] = 0;
    stencil_states_[index] = 0;
    stencil_refs_[index] = 0;
    extension_slots_[index] = 0;
    extension_samplers_[index].clear();
    extension_pairs_[index].clear();
    revise(index);
    dirty_ = constants_dirty_ = true;
    (void)pair_table_samplers(index);
    bm->source = handle_at(index);
}

void MaterialStore::release_slot(std::uint32_t index) {
    if (shaders_[index] == kJageWater) water_changes_.erase(handle_at(index));
    drop_skin_slot(index);
    if (shaders_[index] == "Impostor" && records_[index].soft_particle_fade[0] > 0.0f && terrain_sample_shaders_ != 0u) --terrain_sample_shaders_;
    records_[index] = records_[default_];
    windows_[index] = windows_[default_];
    hold(index, kAnyWindow, {});
    note_shader_leaves(index, shaders_[default_]);
    shaders_[index] = shaders_[default_];
    keys_[index].clear();
    orders_[index] = 0;
    stencil_states_[index] = 0;
    stencil_refs_[index] = 0;
    revise(index);
    dirty_ = constants_dirty_ = true;
    // a new generation makes the old handles stale; a slot whose generations ran out is never taken again
    if (static_cast<std::uint32_t>(++generations_[index]) >= kGenerations) ++retired_;
    else free_.insert(index);
}
std::vector<std::uint32_t> MaterialStore::sampler_indices() const {
    std::vector<std::uint32_t> out;
    const auto take = [&out](const GpuMaterial& r, const std::uint8_t* own, std::span<const std::uint32_t> offsets) {
        for (const std::uint32_t f : {r.sampler, r.metallic_gloss_sampler, r.bump_sampler, r.occlusion_sampler, r.emission_sampler, r.detail_albedo_sampler, r.detail_normal_sampler, r.detail_mask_sampler, r.parallax_sampler,
                                      r.clear_coat_sampler, r.holes_sampler, r.splat_sampler, r.normal_sampler, r.mask_sampler, r.control_sampler}) out.push_back(f);
        if ((r.features & GpuMaterial::kFeatureSkin) != 0u) {
            const GpuSkinOverlay ov = read_skin_overlay(r);
            out.push_back(ov.thickness_sampler);
            out.push_back(ov.lookup_sampler);
        }
        if (own == nullptr) return;
        for (const std::uint32_t offset : offsets) { std::uint32_t v = 0; std::memcpy(&v, own + offset, 4); out.push_back(v); }
    };
    for (std::size_t i = 0; i < records_.size(); ++i) take(records_[i], extension_slots_[i] != 0 ? extensions_.data() + records_[i].extension : nullptr, extension_samplers_[i]);
    // a water change that still waits for its pipeline
    for (const auto& [handle, change] : water_changes_) if (const std::uint32_t s = live_slot(handle); s != kNoMaterial) take(change.record, change.bytes.data(), extension_samplers_[s]);
    for (const auto& [material, offsets] : graph_samplers_) for (const std::uint32_t offset : offsets) out.push_back(graph_words_[offset]);
    for (const std::string& name : global_texture_names_) {
        const auto it = globals_.find(name);
        if (it != globals_.end() && static_cast<std::size_t>(it->second.first) * 4 + 1 < global_words_.size()) out.push_back(global_words_[static_cast<std::size_t>(it->second.first) * 4 + 1]);
        if (const auto initial = global_initials_.find(name); initial != global_initials_.end() && initial->second.size() > 1) out.push_back(initial->second[1]);
    }
    for (const GpuTerrainLayer& l : terrain_layers_) for (const std::uint32_t f : {l.splat_sampler, l.normal_sampler, l.mask_sampler}) out.push_back(f);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void MaterialStore::remap_samplers(std::span<const std::array<std::uint32_t, 2>> remap) {
    if (remap.empty()) return;
    auto moved = [&](std::uint32_t& field) { for (const auto& [from, to] : remap) if (field == from) { field = to; return; } };
    const auto move = [&moved](GpuMaterial& r, std::uint8_t* own, std::span<const std::uint32_t> offsets) {
        for (std::uint32_t* f : {&r.sampler, &r.metallic_gloss_sampler, &r.bump_sampler, &r.occlusion_sampler, &r.emission_sampler, &r.detail_albedo_sampler, &r.detail_normal_sampler, &r.detail_mask_sampler, &r.parallax_sampler,
                                 &r.clear_coat_sampler, &r.holes_sampler, &r.splat_sampler, &r.normal_sampler, &r.mask_sampler, &r.control_sampler}) moved(*f);
        if ((r.features & GpuMaterial::kFeatureSkin) != 0u) {
            GpuSkinOverlay ov = read_skin_overlay(r);
            moved(ov.thickness_sampler);
            moved(ov.lookup_sampler);
            write_skin_overlay(r, ov);
        }
        if (own == nullptr) return;
        for (const std::uint32_t offset : offsets) {
            std::uint32_t v = 0;
            std::memcpy(&v, own + offset, 4);
            moved(v);
            std::memcpy(own + offset, &v, 4);
        }
    };
    for (std::size_t i = 0; i < records_.size(); ++i) move(records_[i], extension_slots_[i] != 0 ? extensions_.data() + records_[i].extension : nullptr, extension_samplers_[i]);
    for (auto& [handle, change] : water_changes_) if (const std::uint32_t s = live_slot(handle); s != kNoMaterial) move(change.record, change.bytes.data(), extension_samplers_[s]);
    for (const auto& [material, offsets] : graph_samplers_) for (const std::uint32_t offset : offsets) moved(graph_words_[offset]);
    bool global_changed = false;
    for (const std::string& name : global_texture_names_) {
        if (const auto initial = global_initials_.find(name); initial != global_initials_.end() && initial->second.size() > 1) moved(initial->second[1]);
        const auto it = globals_.find(name);
        if (it == globals_.end()) continue;
        const std::size_t w = static_cast<std::size_t>(it->second.first) * 4 + 1;
        if (w >= global_words_.size()) continue;
        const std::uint32_t before = global_words_[w];
        moved(global_words_[w]);
        if (global_words_[w] != before) global_changed = true;
    }
    if (global_changed) {
        global_dirty_ = true;
        ++global_revision_;
        for (auto& [index, reads] : global_reads_) write_global_reads(reads);
    }
    for (GpuTerrainLayer& l : terrain_layers_) for (std::uint32_t* f : {&l.splat_sampler, &l.normal_sampler, &l.mask_sampler}) moved(*f);
    for (std::uint32_t i = 0; i < records_.size(); ++i) pair_table_samplers(i);
    for (const std::string& name : global_texture_names_) pair_global_sampler(name);
    for (std::size_t i = 0; i < revisions_.size(); ++i) revise(i);
    dirty_ = constants_dirty_ = extensions_dirty_ = graph_dirty_ = layers_dirty_ = true;
    ++graph_version_;
}

std::uint32_t MaterialStore::find(std::string_view key) const noexcept { const auto it = by_key_.find(key); return it == by_key_.end() ? kNoMaterial : handle_at(it->second); }
std::uint32_t MaterialStore::slot_limit_reached(std::string_view key) {
    core::emit(core::Severity::Error, "renderer", "material " + std::string(key) + " is not added: the material store holds " + std::to_string(kSlotMask) + " slots");
    return kNoMaterial;
}
std::uint32_t MaterialStore::take_free_slot(std::string_view key) {
    if (free_.empty()) return static_cast<std::uint32_t>(records_.size());
    const std::uint32_t index = *free_.begin();
    free_.erase(free_.begin());
    by_key_[std::string(key)] = index;
    return index;
}

void MaterialStore::drop_extension(std::uint32_t index) {
    const std::uint32_t old_slot = extension_slots_[index];
    if (old_slot == 0) return;
    const std::uint32_t old_offset = records_[index].extension;
    extensions_.erase(extensions_.begin() + static_cast<std::ptrdiff_t>(old_offset), extensions_.begin() + static_cast<std::ptrdiff_t>(old_offset) + static_cast<std::ptrdiff_t>(old_slot));
    for (std::size_t i = 0; i < records_.size(); ++i) if (i != index && extension_slots_[i] != 0 && records_[i].extension > old_offset) { records_[i].extension -= old_slot; revise(i); }
    extension_slots_[index] = 0;
    extension_samplers_[index].clear();
    records_[index].extension = 0xFFFFFFFFu;
    extensions_dirty_ = true;
}

void MaterialStore::drop_graph(std::uint32_t index) {
    material_global_names_.erase(index);
    if (graph_blocks_.erase(index) != 0) {
        graph_dirty_ = true;
        ++graph_version_;
    }
    graph_samplers_.erase(index);
    shader_departures_ += graph_variants_.erase(index);
    graph_variant_names_.erase(index);
    graph_variant_domains_.erase(index);
    graph_layouts_.erase(index);
    graph_texture_words_.erase(index);
    graph_sampler_states_.erase(index);
    twin_warnings_.erase(keys_[index]);
    graph_twins_.erase(index);
    graph_texture_refs_.erase(index);
}

bool MaterialStore::remove(std::string_view key) {
    if (key == "$default") return false;
    const auto it = by_key_.find(key);
    if (it == by_key_.end()) return false;
    const std::uint32_t index = it->second;
    by_key_.erase(it);
    ensure_default();
    drop_extension(index);
    for (Basemap& b : basemaps_)
        if (live_slot(b.material) == index) {
            if (b.albedo.valid()) device_.destroy(b.albedo);
            if (b.metallic.valid()) device_.destroy(b.metallic);
            if (const std::uint32_t source = live_slot(b.source); source < records_.size()) release_slot(source);
            b.material = 0xFFFFFFFFu;
        }
    std::erase_if(basemaps_, [](const Basemap& b) { return b.material == 0xFFFFFFFFu; });
    drop_graph(index);
    global_reads_.erase(index);
    base_map_refs_.erase(index);
    // the slot draws as the default until a new key takes it, so no record names a freed texture
    release_slot(index);
    return true;
}
std::uint32_t MaterialStore::add_graph(std::string_view key, const GpuMaterial& record_in, std::string_view shader, bool transparent, bool double_sided, std::span<const std::uint32_t> block_words, std::span<const std::uint32_t> texture_words, std::span<const GpuTerrainLayer> terrain_layers, std::uint32_t window_hint, std::span<const std::uint32_t> sampler_state_words, std::uint32_t stencil_state, std::uint8_t stencil_ref) {
    GpuMaterial record = record_in;
    // the URP sampler fields are unused by graphs; they take the record's `sampler` as add() does
    for (std::uint32_t* f : {&record.metallic_gloss_sampler, &record.bump_sampler, &record.occlusion_sampler, &record.emission_sampler, &record.detail_albedo_sampler, &record.detail_normal_sampler, &record.detail_mask_sampler, &record.parallax_sampler,
                             &record.clear_coat_sampler, &record.holes_sampler, &record.splat_sampler, &record.normal_sampler, &record.mask_sampler, &record.control_sampler})
        if (*f == GpuMaterial::kRecordSampler) *f = record.sampler;
    if (transparent) record.flags |= kTransparent;
    if (double_sided) record.flags |= kDoubleSided;
    if (record.queue == 0) record.queue = (record.flags & kTransparent) != 0 ? 3000u : 2000u;  // RenderQueue.Transparent and RenderQueue.Geometry
    record.extension = 0xFFFFFFFFu;  // graphs carry no extension record
    const bool existed_before = by_key_.contains(key);
    std::vector<GpuTerrainLayer> resolved_layers;
    bool reused_layers = terrain_layers.empty();
    if (!terrain_layers.empty()) {
        resolved_layers.reserve(terrain_layers.size());
        for (GpuTerrainLayer layer : terrain_layers) {
            if (layer.splat_sampler == GpuMaterial::kRecordSampler) layer.splat_sampler = record.splat_sampler;
            if (layer.normal_sampler == GpuMaterial::kRecordSampler) layer.normal_sampler = record.normal_sampler;
            if (layer.mask_sampler == GpuMaterial::kRecordSampler) layer.mask_sampler = record.mask_sampler;
            resolved_layers.push_back(layer);
        }
        const auto prev_it = existed_before ? by_key_.find(key) : by_key_.end();
        const std::uint32_t prev_i = prev_it != by_key_.end() ? prev_it->second : 0xFFFFFFFFu;
        reused_layers = prev_i < records_.size() && records_[prev_i].terrain_layer_count == resolved_layers.size()
            && records_[prev_i].terrain_layer_first + resolved_layers.size() <= terrain_layers_.size()
            && std::memcmp(terrain_layers_.data() + records_[prev_i].terrain_layer_first, resolved_layers.data(), resolved_layers.size() * sizeof(GpuTerrainLayer)) == 0;
        if (reused_layers) {
            record.terrain_layer_first = records_[prev_i].terrain_layer_first;
            record.terrain_layer_count = records_[prev_i].terrain_layer_count;
        }
    }
    if (!resolved_layers.empty() && !reused_layers) {
        record.terrain_layer_first = static_cast<std::uint32_t>(terrain_layers_.size());
        record.terrain_layer_count = static_cast<std::uint32_t>(resolved_layers.size());
        terrain_layers_.insert(terrain_layers_.end(), resolved_layers.begin(), resolved_layers.end());
        layers_dirty_ = true;
    }
    std::vector<std::uint32_t> words(block_words.begin(), block_words.end());
    while (words.size() % 4 != 0) words.push_back(0);
    std::vector<std::uint32_t*> textures;
    for (const std::uint32_t w : texture_words) if (w < words.size()) textures.push_back(&words[w]);
    take_terrain_sample_textures(record, shader);
    std::vector<std::uint32_t> sources;
    std::vector<GraphTwin> twins = graph_twin_requests(words, texture_words, sampler_state_words);
    std::uint32_t held = kAnyWindow;
    const std::uint32_t window = place(record, window_hint, textures, held, sources, twins, key, graph_shader(shader));
    if (existed_before && reused_layers) {
        const std::uint32_t index = by_key_.find(key)->second;
        const auto block = graph_blocks_.find(index);
        if (block != graph_blocks_.end() && words.size() <= block->second.second && extension_slots_[index] == 0
            && windows_[index] == window && shaders_[index] == shader
            && stencil_states_[index] == stencil_state && stencil_refs_[index] == stencil_ref) {
            std::vector<std::uint32_t> padded = words;
            padded.resize(block->second.second, 0u);
            const auto at = graph_words_.begin() + static_cast<std::ptrdiff_t>(block->second.first);
            GpuMaterial probe = record;
            probe.graph_properties = block->second.first / 4;
            std::vector<std::uint32_t> sampler_words;
            for (const std::uint32_t w : texture_words) if (w + 1 < words.size()) sampler_words.push_back(probe.graph_properties * 4 + w + 1);
            const std::vector<std::uint32_t> tex_word_vec(texture_words.begin(), texture_words.end());
            const auto gs_it = graph_samplers_.find(index);
            const auto gt_it = graph_texture_words_.find(index);
            if (std::equal(padded.begin(), padded.end(), at)
                && gs_it != graph_samplers_.end() && gs_it->second == sampler_words
                && gt_it != graph_texture_words_.end() && gt_it->second == tex_word_vec
                && std::ranges::equal(graph_sampler_states_[index], sampler_state_words) && graph_twins_[index] == twins
                && std::memcmp(&records_[index], &probe, sizeof(GpuMaterial)) == 0) {
                hold(index, held, std::move(sources));
                return handle_at(index);
            }
        }
    }
    // a re-added material writes into its block's slot range when the block still fits, else appends
    if (!free_.empty() && !existed_before) (void)take_free_slot(key);
    const auto existing = by_key_.find(key);
    if (existing == by_key_.end() && records_.size() >= kSlotMask) { if (held != kAnyWindow) registry_->drop(held); return slot_limit_reached(key); }
    const auto block = existing != by_key_.end() ? graph_blocks_.find(existing->second) : graph_blocks_.end();
    if (block != graph_blocks_.end() && words.size() <= block->second.second) {
        record.graph_properties = block->second.first / 4;
        const auto block_first = static_cast<std::ptrdiff_t>(block->second.first);
        std::copy(words.begin(), words.end(), graph_words_.begin() + block_first);
        std::fill(graph_words_.begin() + block_first + static_cast<std::ptrdiff_t>(words.size()), graph_words_.begin() + block_first + static_cast<std::ptrdiff_t>(block->second.second), 0u);
    } else {
        record.graph_properties = static_cast<std::uint32_t>(graph_words_.size() / 4);
        const std::pair<std::uint32_t, std::uint32_t> range{static_cast<std::uint32_t>(graph_words_.size()), static_cast<std::uint32_t>(words.size())};
        graph_words_.insert(graph_words_.end(), words.begin(), words.end());
        graph_blocks_[existing != by_key_.end() ? existing->second : static_cast<std::uint32_t>(records_.size())] = range;
    }
    graph_dirty_ = true;
    ++graph_version_;
    std::vector<std::uint32_t> sampler_words;
    for (const std::uint32_t w : texture_words) if (w + 1 < words.size()) sampler_words.push_back(record.graph_properties * 4 + w + 1);
    const std::uint32_t target_index = existing != by_key_.end() ? existing->second : static_cast<std::uint32_t>(records_.size());
    graph_samplers_[target_index] = std::move(sampler_words);
    graph_texture_words_[target_index] = std::vector<std::uint32_t>(texture_words.begin(), texture_words.end());
    graph_sampler_states_[target_index] = std::vector<std::uint32_t>(sampler_state_words.begin(), sampler_state_words.end());
    graph_twins_[target_index] = std::move(twins);
    if (existing != by_key_.end()) {
        const std::uint32_t index = existing->second;
        if (const std::uint32_t old_slot = extension_slots_[index]; old_slot != 0) {
            // the material had an extension record before (another shader): its slot is freed and the buffer compacted
            const std::uint32_t old_offset = records_[index].extension;
            extensions_.erase(extensions_.begin() + static_cast<std::ptrdiff_t>(old_offset), extensions_.begin() + static_cast<std::ptrdiff_t>(old_offset) + static_cast<std::ptrdiff_t>(old_slot));
            for (std::size_t i = 0; i < records_.size(); ++i) if (i != index && extension_slots_[i] != 0 && records_[i].extension > old_offset) { records_[i].extension -= old_slot; revise(i); }
            extensions_dirty_ = true;
        }
        records_[index] = record; windows_[index] = window; hold(index, held, std::move(sources)); note_shader_leaves(index, shader); shaders_[index] = std::string(shader); keys_[index] = std::string(key); orders_[index] = core::fnv1a64(key); stencil_states_[index] = stencil_state; stencil_refs_[index] = stencil_ref; extension_slots_[index] = 0; extension_samplers_[index].clear(); extension_pairs_[index].clear();
        revise(index);
        dirty_ = constants_dirty_ = true;
        slot_limit_error(key, pair_table_samplers(index));
        return handle_at(index);
    }
    const auto index = static_cast<std::uint32_t>(records_.size());
    records_.push_back(record);
    generations_.push_back(0);
    windows_.push_back(window);
    hold(index, held, std::move(sources));
    revisions_.push_back(1);
    shaders_.emplace_back(shader);
    keys_.emplace_back(key);
    orders_.push_back(core::fnv1a64(key));
    stencil_states_.push_back(stencil_state);
    stencil_refs_.push_back(stencil_ref);
    extension_slots_.push_back(0);
    extension_samplers_.emplace_back();
    extension_pairs_.emplace_back();
    by_key_[std::string(key)] = index;
    dirty_ = constants_dirty_ = true;
    slot_limit_error(key, pair_table_samplers(index));
    return handle_at(index);
}

std::uint32_t MaterialStore::global_slot(std::string_view name, std::uint32_t slots, std::span<const std::uint32_t> initial) {
    slots = std::max(1u, slots);
    if (!initial.empty()) global_initials_.insert_or_assign(std::string(name), std::vector<std::uint32_t>(initial.begin(), initial.end()));
    const auto it = globals_.find(name);
    if (it != globals_.end() && it->second.second >= slots) return it->second.first;
    const auto first = static_cast<std::uint32_t>(global_words_.size() / 4);
    std::vector<std::uint32_t> words(static_cast<std::size_t>(slots) * 4, 0u);
    if (it != globals_.end()) std::copy_n(global_words_.begin() + static_cast<std::ptrdiff_t>(it->second.first) * 4, static_cast<std::size_t>(it->second.second) * 4, words.begin());  // a longer run keeps the values
    else std::copy_n(initial.begin(), std::min(initial.size(), words.size()), words.begin());
    global_words_.insert(global_words_.end(), words.begin(), words.end());
    if (it != globals_.end()) outgrown_.push_back({std::string(name), it->second.first, it->second.second});
    globals_[std::string(name)] = {first, slots};
    global_dirty_ = true;
    return first;
}

void MaterialStore::set_global(std::string_view name, std::span<const std::uint32_t> words) {
    const auto slots = static_cast<std::uint32_t>((words.size() + 3) / 4);
    const std::uint32_t first = global_slot(name, slots);
    std::copy(words.begin(), words.end(), global_words_.begin() + static_cast<std::ptrdiff_t>(first) * 4);
    global_dirty_ = true;
    ++global_revision_;
    if (global_texture_names_.contains(name)) pair_global_sampler(name);
    for (auto& [index, g] : global_reads_)
        for (std::size_t i = 0; i < g.reads.size(); ++i) {
            if (g.reads[i].name != name) continue;
            if (i >= g.primaries.size() || (words.empty() ? 0u : words[0]) != g.primaries[i]) place_global_reads(index);
            else write_global_reads(g);
            break;
        }
}

void MaterialStore::clear_global(std::string_view name) {
    const auto it = globals_.find(name);
    if (it == globals_.end()) return;
    std::vector<std::uint32_t> words(static_cast<std::size_t>(it->second.second) * 4, 0u);
    if (const auto from = global_initials_.find(name); from != global_initials_.end()) std::copy_n(from->second.begin(), std::min(from->second.size(), words.size()), words.begin());
    set_global(name, words);
}

void MaterialStore::mark_global_texture(std::string_view name) {
    global_texture_names_.emplace(name);
    pair_global_sampler(name);
}

void MaterialStore::set_material_global_names(std::uint32_t handle, std::vector<std::string> names) {
    const std::uint32_t index = slot_of(handle);
    if (index >= records_.size()) return;
    if (names.empty()) material_global_names_.erase(index);
    else material_global_names_[index] = std::move(names);
}

std::span<const std::string> MaterialStore::material_global_names(std::uint32_t handle) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = material_global_names_.find(slot_of(handle));
    return it == material_global_names_.end() ? std::span<const std::string>{} : std::span<const std::string>(it->second);
}

// A texture slots device binds a sampler object with each texture unit: every texture field of the record names its sampler field's.
std::uint32_t MaterialStore::pair_table_samplers(std::uint32_t index) {
    if (sampler_source_ == nullptr || index >= records_.size() || device_.capabilities().binding != rhi::BindingModel::TextureSlots) return 0;
    std::vector<std::uint32_t> distinct;
    const auto pair = [&](std::uint32_t texture, std::uint32_t sampler, bool has_sampler = true) {
        if (texture == 0 || texture == rhi::kInvalidBindless) return;
        if (std::find(distinct.begin(), distinct.end(), texture) == distinct.end()) distinct.push_back(texture);
        if (!has_sampler) return;
        if (const rhi::SamplerHandle h = sampler_source_->sampler_handle(sampler); h.valid()) device_.set_table_sampler(texture, h);
    };
    const GpuMaterial& r = records_[index];
    pair(r.base_map, r.sampler); pair(r.metallic_gloss_map, r.metallic_gloss_sampler); pair(r.bump_map, r.bump_sampler); pair(r.occlusion_map, r.occlusion_sampler);
    pair(r.emission_map, r.emission_sampler); pair(r.detail_albedo_map, r.detail_albedo_sampler); pair(r.detail_normal_map, r.detail_normal_sampler); pair(r.detail_mask, r.detail_mask_sampler);
    pair(r.parallax_map, r.parallax_sampler); pair(r.clear_coat_map, r.clear_coat_sampler); pair(r.holes_map, r.holes_sampler); pair(r.splat_array, r.splat_sampler);
    pair(r.normal_array, r.normal_sampler); pair(r.mask_array, r.mask_sampler); pair(r.control_array, r.control_sampler);
    if ((r.features & GpuMaterial::kFeatureSkin) != 0u) {
        const GpuSkinOverlay ov = read_skin_overlay(r);
        pair(ov.thickness_map, ov.thickness_sampler);
        pair(ov.lookup_texture, ov.lookup_sampler);
    }
    if (index < extension_pairs_.size() && extension_slots_[index] != 0)
        for (const auto& [t, smp] : extension_pairs_[index]) {
            std::uint32_t texture = 0, sampler = 0;
            std::memcpy(&texture, extensions_.data() + r.extension + t, 4);
            if (smp != MaterialRecord::kNoSampler) std::memcpy(&sampler, extensions_.data() + r.extension + smp, 4);
            pair(texture, sampler, smp != MaterialRecord::kNoSampler);
        }
    if (const auto it = graph_samplers_.find(index); it != graph_samplers_.end())
        for (const std::uint32_t w : it->second) if (w >= 1 && w < graph_words_.size()) pair(graph_words_[w - 1], graph_words_[w]);
    if (const auto gt = graph_twins_.find(index); gt != graph_twins_.end())
        for (const GraphTwin& g : gt->second) pair(g.index, g.sampler);
    for (std::size_t i = r.terrain_layer_first; i < std::size_t{r.terrain_layer_first} + r.terrain_layer_count && i < layer_twins_.size() && i < terrain_layers_.size(); ++i) {
        const GpuTerrainLayer& l = terrain_layers_[i];
        pair(layer_twins_[i][0], l.splat_sampler); pair(layer_twins_[i][1], l.normal_sampler); pair(layer_twins_[i][2], l.mask_sampler);
    }
    return static_cast<std::uint32_t>(distinct.size());
}

// A texture slots device's window holds 16 textures: a material with more draws with an error naming it (manual 15, "Texture slots").
void MaterialStore::bind_diffusion_profile(std::string_view key, const DiffusionProfile& profile, TextureStore* textures) {
    std::uint32_t updated = 0;
    const std::string_view canon = diffusion_.canonical_key(key);
    const bool changed = diffusion_.bind(canon, profile, &updated);
    if (textures != nullptr && diffusion_.slot_count() > 0) diffusion_.sync_lookup(*textures);
    if (!changed) return;
    const DiffusionProfileSlot* slot = diffusion_.slot(updated);
    if (slot == nullptr) return;
    const auto d = profile.effective_d();
    const bool zero = profile.is_zero_distance();
    for (std::size_t i = 0; i < records_.size(); ++i) {
        if (i >= skin_profile_keys_.size() || skin_profile_keys_[i] != canon) continue;
        if ((records_[i].features & GpuMaterial::kFeatureSkin) == 0u) continue;
        GpuSkinOverlay ov = read_skin_overlay(records_[i]);
        ov.slot = updated;
        ov.delta_mask = slot->taps_high.delta_mask;
        ov.zero_distance = zero;
        ov.d[0] = d[0]; ov.d[1] = d[1]; ov.d[2] = d[2];
        ov.transmission_tint[0] = profile.transmission_tint.x;
        ov.transmission_tint[1] = profile.transmission_tint.y;
        ov.transmission_tint[2] = profile.transmission_tint.z;
        ov.thickness_remap[0] = profile.thickness_remap.x;
        ov.thickness_remap[1] = profile.thickness_remap.y;
        if (ov.lookup_texture == 0 && diffusion_.lookup_texture() != 0) ov.lookup_texture = diffusion_.lookup_texture();
        if (ov.lookup_sampler == 0 && diffusion_.lookup_sampler() != 0) ov.lookup_sampler = diffusion_.lookup_sampler();
        write_skin_overlay(records_[i], ov);
        revise(i);
        dirty_ = constants_dirty_ = true;
    }
}

bool MaterialStore::acquire_diffusion_slot(std::string_view key, const DiffusionProfile& profile, std::uint32_t& out_slot, std::string_view material_key, TextureStore* textures) {
    if (!diffusion_.acquire_slot(key, profile, out_slot, material_key)) return false;
    if (textures != nullptr) diffusion_.sync_lookup(*textures);
    return true;
}

void MaterialStore::set_skin_profile_slot(std::uint32_t handle, std::string_view profile_key, std::int8_t slot) {
    const std::uint32_t index = slot_of(handle);
    if (index >= records_.size()) return;
    if (index >= skin_profile_keys_.size()) skin_profile_keys_.resize(index + 1);
    if (index >= skin_profile_slots_.size()) skin_profile_slots_.resize(index + 1, -1);
    skin_profile_keys_[index] = profile_key.empty() ? std::string() : std::string(diffusion_.canonical_key(profile_key));
    skin_profile_slots_[index] = slot;
}

void MaterialStore::release_skin_slot(std::uint32_t handle) {
    if (const std::uint32_t index = slot_of(handle); index < records_.size()) drop_skin_slot(index);
}

void MaterialStore::drop_skin_slot(std::uint32_t index) {
    if (index < skin_profile_slots_.size() && skin_profile_slots_[index] >= 0) {
        diffusion_.release_slot(static_cast<std::uint32_t>(skin_profile_slots_[index]));
        skin_profile_slots_[index] = -1;
    }
    if (index < skin_profile_keys_.size()) skin_profile_keys_[index].clear();
}

void MaterialStore::release_skin_slot_by_key(std::string_view material_key) {
    if (const auto it = by_key_.find(material_key); it != by_key_.end()) drop_skin_slot(it->second);
}

void MaterialStore::slot_limit_error(std::string_view key, std::uint32_t textures) {
    if (textures <= rhi::gles::kWindowSlots) return;
    core::emit(core::Severity::Error, "renderer", "material " + std::string(key) + " samples " + std::to_string(textures) + " distinct textures, a texture slots device's window holds " +
                                                      std::to_string(rhi::gles::kWindowSlots) + ": its draws are refused (manual 15, \"Texture slots\")");
}

void MaterialStore::pair_global_sampler(std::string_view name) {
    if (sampler_source_ == nullptr || device_.capabilities().binding != rhi::BindingModel::TextureSlots) return;
    const auto it = globals_.find(name);
    if (it == globals_.end()) return;
    const std::size_t w = static_cast<std::size_t>(it->second.first) * 4;
    if (w + 1 >= global_words_.size() || global_words_[w] == 0) return;
    if (const rhi::SamplerHandle h = sampler_source_->sampler_handle(global_words_[w + 1]); h.valid()) device_.set_table_sampler(global_words_[w], h);
}

std::span<const std::uint32_t> MaterialStore::global_words(std::string_view name) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = globals_.find(name);
    if (it == globals_.end()) return {};
    return std::span<const std::uint32_t>(global_words_).subspan(static_cast<std::size_t>(it->second.first) * 4, static_cast<std::size_t>(it->second.second) * 4);
}

std::optional<std::uint32_t> MaterialStore::find_global_slot(std::string_view name, std::uint32_t min_slots) const noexcept {
    const auto it = globals_.find(name);
    if (it == globals_.end() || it->second.second < min_slots) return std::nullopt;
    return it->second.first;
}

void MaterialStore::compose_form_globals() {
    if (composed_revision_ == global_revision_) return;
    composed_revision_ = global_revision_;
    // WorldContrast's grade: the two globals into every palette form's record
    auto vec = [&](std::string_view name, float out[4]) { const std::span<const std::uint32_t> w = global_words(name); for (std::size_t k = 0; k < 4; ++k) { const std::uint32_t u = k < w.size() ? w[k] : 0u; std::memcpy(&out[k], &u, 4); } };
    for (GpuMaterial& r : records_) {
        if (r.world_grade == 0) continue;
        vec("_HcGroundGrade", r.hc_ground);
        vec("_HcTrackGrade", r.hc_track);
        dirty_ = constants_dirty_ = true;
    }
    for (auto& entry : global_reads_) if (entry.second.ground) write_global_reads(entry.second);
    const auto block = globals_.find(kGroundSplatBlock);
    if (block == globals_.end()) return;
    std::vector<std::uint32_t> words(static_cast<std::size_t>(kGroundSplatSlots) * 4, 0u);
    compose_ground_splat(words, nullptr);
    std::copy(words.begin(), words.end(), global_words_.begin() + static_cast<std::ptrdiff_t>(block->second.first) * 4);
    global_dirty_ = true;
}

// The ground splat block from its named globals; `aliases` replaces the four maps' indices.
void MaterialStore::compose_ground_splat(std::span<std::uint32_t> out, const std::uint32_t* aliases) const {
    std::size_t at = 0;
    for (std::size_t i = 0; i < std::size(kGroundSplatGlobals) && at < out.size(); ++i) {
        const std::size_t slots = i < 4 ? 3 : 1;  // a texture's handle, size and tiling; a float4
        const std::span<const std::uint32_t> from = global_words(kGroundSplatGlobals[i]);
        std::copy_n(from.begin(), std::min({from.size(), slots * 4, out.size() - at}), out.begin() + static_cast<std::ptrdiff_t>(at));
        if (aliases != nullptr && i < 4) out[at] = aliases[i];
        at += slots * 4;
    }
}

void MaterialStore::step_globals() {
    if (last_globals_.words == kept_globals_.words) return;
    last_globals_ = kept_globals_;
    global_dirty_ = true;
}

void MaterialStore::keep_globals() {
    if (kept_globals_.words == global_words_) return;
    if (kept_globals_.words.size() != global_words_.size()) kept_globals_.runs = globals_;
    kept_globals_.words = global_words_;
}

rhi::BufferHandle MaterialStore::graph_global_buffer() {
    if (!global_dirty_ && global_buffer_.valid()) return global_buffer_;
    if (global_buffer_.valid()) device_.destroy(global_buffer_);
    // the last frame's values at this frame's places; a slot without one repeats this frame's
    std::vector<std::uint32_t> words = global_words_, last = global_words_;
    for (const auto& [name, run] : last_globals_.runs)
        if (const auto now = globals_.find(name); now != globals_.end())
            std::copy_n(last_globals_.words.begin() + static_cast<std::ptrdiff_t>(run.first) * 4, static_cast<std::size_t>(std::min(run.second, now->second.second)) * 4,
                        last.begin() + static_cast<std::ptrdiff_t>(now->second.first) * 4);
    for (const OutgrownRun& old : outgrown_) {
        const std::size_t from = static_cast<std::size_t>(globals_.find(old.name)->second.first) * 4, to = static_cast<std::size_t>(old.first) * 4, count = static_cast<std::size_t>(old.slots) * 4;
        for (std::vector<std::uint32_t>* table : {&words, &last})
            std::copy_n(table->begin() + static_cast<std::ptrdiff_t>(from), count, table->begin() + static_cast<std::ptrdiff_t>(to));
    }
    if (last != words) {
        words[0] = std::bit_cast<std::uint32_t>(static_cast<float>(words.size() / 4));
        words.insert(words.end(), last.begin(), last.end());
    }
    global_buffer_ = upload(device_, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words.data()), words.size() * 4), rhi::BufferUsage::Storage, "graph-globals");
    global_dirty_ = false;
    return global_buffer_;
}

void MaterialStore::set_global_keyword(std::string_view name, int value) {
    const auto it = global_keywords_.find(name);
    if (it != global_keywords_.end() && it->second == value) return;
    global_keywords_[std::string(name)] = value;
    ++global_keyword_version_;
}

int MaterialStore::global_keyword(std::string_view name, int fallback) const noexcept {
    const auto it = global_keywords_.find(name);
    return it != global_keywords_.end() ? it->second : fallback;
}

bool MaterialStore::refresh_graph_variants() {
    if (selected_version_ == global_keyword_version_) return false;
    selected_version_ = global_keyword_version_;
    bool changed = false;
    for (auto& [index, select] : graph_variants_) {
        if (index >= shaders_.size()) continue;
        std::string shader = select(*this);
        if (!shader.empty() && shader != shaders_[index]) { note_variant_name(index, shaders_[index]); note_variant_name(index, shader); shaders_[index] = std::move(shader); revise(index); changed = true; }
    }
    return changed;
}

std::vector<std::pair<std::uint32_t, std::string>> MaterialStore::graph_variant_material_shaders() {
    std::vector<std::pair<std::uint32_t, std::string>> out;
    const std::map<std::string, int, std::less<>> saved = global_keywords_;
    for (auto& [index, select] : graph_variants_) {
        const auto dit = graph_variant_domains_.find(index);
        if (dit == graph_variant_domains_.end() || dit->second.empty()) continue;
        const std::vector<KeywordDomain>& domains = dit->second;
        std::vector<int> drawn(domains.size(), 0), value(domains.size(), 0);
        for (std::size_t i = 0; i < domains.size(); ++i) drawn[i] = global_keyword(domains[i].name, domains[i].fallback);
        for (bool more = true; more;) {
            for (std::size_t i = 0; i < domains.size(); ++i) global_keywords_[domains[i].name] = value[i];
            std::string shader = select(*this);
            if (!shader.empty()) {
                note_variant_name(index, shader);
                const std::uint32_t handle = handle_at(index);
                const auto dup = std::find_if(out.begin(), out.end(), [&](const auto& p) { return p.first == handle && p.second == shader; });
                if (dup == out.end()) out.emplace_back(handle, std::move(shader));
            }
            std::size_t i = 0;
            while (i < value.size() && ++value[i] >= std::max(domains[i].values, 1)) value[i++] = 0;
            more = i < value.size();
        }
        // the selection remembers its last combination: hand it the drawn one again
        for (std::size_t i = 0; i < domains.size(); ++i) global_keywords_[domains[i].name] = drawn[i];
        (void)select(*this);
        global_keywords_ = saved;
    }
    return out;
}

void MaterialStore::note_variant_name(std::uint32_t index, const std::string& name) {
    if (!is_graph_shader(name)) return;
    std::vector<std::string>& names = graph_variant_names_[index];
    if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
}

std::vector<std::string> MaterialStore::graph_shaders_in_use() const {
    std::vector<std::string> out;
    for (const std::string& shader : shaders_) if (is_graph_shader(shader)) out.push_back(shader);
    for (const auto& [index, names] : graph_variant_names_) out.insert(out.end(), names.begin(), names.end());
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<std::string> MaterialStore::graph_variant_shaders() {
    std::vector<std::string> out;
    for (auto& [index, shader] : graph_variant_material_shaders()) {
        if (std::find(out.begin(), out.end(), shader) == out.end()) out.push_back(std::move(shader));
    }
    return out;
}

bool MaterialStore::set_graph_words(std::uint32_t handle, std::uint32_t first, std::span<const std::uint32_t> words) {
    const std::uint32_t index = slot_of(handle);
    const auto block = graph_blocks_.find(index);
    if (block == graph_blocks_.end() || first + words.size() > block->second.second) return false;
    const auto at = graph_words_.begin() + static_cast<std::ptrdiff_t>(block->second.first) + static_cast<std::ptrdiff_t>(first);
    if (std::equal(words.begin(), words.end(), at)) return true;
    std::copy(words.begin(), words.end(), at);
    revise(index);
    graph_dirty_ = true;
    ++graph_version_;
    return true;
}

std::span<const std::uint32_t> MaterialStore::graph_block_words(std::uint32_t handle) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = graph_blocks_.find(slot_of(handle));
    if (it == graph_blocks_.end() || it->second.first + it->second.second > graph_words_.size()) return {};
    return std::span<const std::uint32_t>(graph_words_).subspan(it->second.first, it->second.second);
}

std::span<const std::uint32_t> MaterialStore::graph_texture_words(std::uint32_t handle) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = graph_texture_words_.find(slot_of(handle));
    return it == graph_texture_words_.end() ? std::span<const std::uint32_t>{} : std::span<const std::uint32_t>(it->second);
}
std::span<const std::uint32_t> MaterialStore::graph_sampler_state_words(std::uint32_t handle) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = graph_sampler_states_.find(slot_of(handle));
    return it == graph_sampler_states_.end() ? std::span<const std::uint32_t>{} : std::span<const std::uint32_t>(it->second);
}

void MaterialStore::set_base_map_ref(std::uint32_t handle, BaseMapRef ref) {
    const std::uint32_t index = slot_of(handle);
    if (index >= records_.size()) return;
    if (ref.key.empty()) base_map_refs_.erase(index);
    else base_map_refs_[index] = std::move(ref);
}

void MaterialStore::set_graph_texture_refs(std::uint32_t handle, std::vector<GraphTextureRef> refs) {
    const std::uint32_t index = slot_of(handle);
    if (index >= records_.size()) return;
    if (refs.empty()) graph_texture_refs_.erase(index);
    else graph_texture_refs_[index] = std::move(refs);
}

void MaterialStore::refresh_texture(std::string_view key, TextureStore& textures) {
    if (key.empty()) return;
    const std::uint32_t found = textures.find(key);
    const bool premul = found != 0 && textures.premultiplied(key);
    const bool has_sampler = found != 0 && textures.has_sampler_settings(key);
    const std::uint32_t sampler_idx = has_sampler ? textures.material_sampler(textures.sampler_settings(key), key) : 0u;
    const std::array<std::uint32_t, 2> sz = found != 0 ? textures.size(key) : std::array<std::uint32_t, 2>{1, 1};
    const std::uint32_t width = sz[0] > 0 ? sz[0] : 1u, height = sz[1] > 0 ? sz[1] : 1u;
    auto float_bits = [](float f) { std::uint32_t u = 0; std::memcpy(&u, &f, 4); return u; };
    for (const auto& [index, ref] : base_map_refs_) {
        if (index >= records_.size() || ref.key != key) continue;
        GpuMaterial rec = records_[index];
        rec.base_map = found;
        if (has_sampler) rec.sampler = sampler_idx;
        if (premul && !ref.blends_premultiplied) rec.features |= GpuMaterial::kFeatureBaseMapPremultiplied;
        else rec.features &= ~GpuMaterial::kFeatureBaseMapPremultiplied;
        std::vector<std::uint32_t> sources;
        std::uint32_t held = kAnyWindow;
        const std::uint32_t new_window = place(rec, kAnyWindow, {}, held, sources, {}, keys_[index]);
        hold(index, held, std::move(sources));
        if (new_window == windows_[index] && std::memcmp(&records_[index], &rec, sizeof(GpuMaterial)) == 0) continue;
        windows_[index] = new_window;
        records_[index] = rec;
        revise(index);
        dirty_ = constants_dirty_ = true;
        slot_limit_error(keys_[index], pair_table_samplers(index));
        place_global_reads(index);
    }
    for (const auto& [index, refs] : graph_texture_refs_) {
        if (index >= records_.size()) continue;
        bool hits = false;
        for (const GraphTextureRef& r : refs) if (r.key == key) { hits = true; break; }
        if (!hits) continue;
        const auto bit = graph_blocks_.find(index);
        if (bit == graph_blocks_.end() || bit->second.first + bit->second.second > graph_words_.size()) continue;
        std::vector<std::uint32_t> words(graph_words_.begin() + static_cast<std::ptrdiff_t>(bit->second.first), graph_words_.begin() + static_cast<std::ptrdiff_t>(bit->second.first) + static_cast<std::ptrdiff_t>(bit->second.second));
        rhi::TextureType actual_type = rhi::TextureType::Texture2D;
        const bool has_type = found != 0 && textures.texture_type(key, actual_type);
        for (const GraphTextureRef& r : refs) {
            if (r.key != key || r.word + 8 > words.size()) continue;
            const bool usable = found != 0 && (!has_type || actual_type == r.expected_type);
            words[r.word] = usable ? found : r.fallback_index;
            if (usable && has_sampler) words[r.word + 1] = sampler_idx;
            words[r.word + 2] = (usable && r.expected_type == rhi::TextureType::Texture2D && premul) ? 1u : 0u;
            if (usable) {
                const float ts[4] = {1.0f / static_cast<float>(width), 1.0f / static_cast<float>(height), static_cast<float>(width), static_cast<float>(height)};
                for (std::size_t i = 0; i < 4; ++i) words[r.word + 4 + i] = float_bits(ts[i]);
            }
        }
        std::vector<std::uint32_t*> tex_ptrs;
        if (const auto tw = graph_texture_words_.find(index); tw != graph_texture_words_.end()) {
            for (const std::uint32_t w : tw->second) if (w < words.size()) tex_ptrs.push_back(&words[w]);
        }
        GpuMaterial rec = records_[index];
        std::vector<std::uint32_t> sources;
        std::vector<GraphTwin> twins = graph_twin_requests(words, graph_texture_words(handle_at(index)), graph_sampler_state_words(handle_at(index)));
        std::uint32_t held = kAnyWindow;
        const std::uint32_t new_window = place(rec, kAnyWindow, tex_ptrs, held, sources, twins, keys_[index], graph_shader(shaders_[index]));
        hold(index, held, std::move(sources));
        const auto dst = graph_words_.begin() + static_cast<std::ptrdiff_t>(bit->second.first);
        if (new_window == windows_[index] && std::memcmp(&records_[index], &rec, sizeof(GpuMaterial)) == 0 && std::equal(words.begin(), words.end(), dst) && graph_twins_[index] == twins) continue;
        graph_twins_[index] = std::move(twins);
        windows_[index] = new_window;
        records_[index] = rec;
        std::copy(words.begin(), words.end(), dst);
        revise(index);
        dirty_ = constants_dirty_ = graph_dirty_ = true;
        ++graph_version_;
        slot_limit_error(keys_[index], pair_table_samplers(index));
        place_global_reads(index);
    }
}

void MaterialStore::take_terrain_sample_textures(GpuMaterial& record, std::string_view shader) const {
    if (device_.capabilities().binding != rhi::BindingModel::TextureSlots) return;
    if (shader == "Impostor") {
        record.holes_map = terrain_sample_textures_[2];
        record.holes_sampler = terrain_sample_textures_[3];
        return;
    }
    const GraphShader* g = graph_shader(shader);
    if (g == nullptr) {
        // these devices' wet forms read no _PuddleMap: it takes no unit
        if ((record.flags & kTerrainHoles) == 0u) record.holes_map = 0;
        if ((record.flags & kTerrain) != 0u) record.detail_mask = 0;
        return;
    }
    if (shadergraph::is_terrain_domain(g->domain) || (g->requirements & shadergraph::kNeedsTerrainSample) == 0u) return;
    const std::array<std::uint32_t, 6>& t = terrain_sample_textures_;
    record.splat_array = t[0]; record.splat_sampler = t[1];
    record.control_array = t[2]; record.control_sampler = t[3];
    record.holes_map = t[4]; record.holes_sampler = t[5];
}

void MaterialStore::set_terrain_sample_textures(const std::array<std::uint32_t, 6>& textures) {
    if (device_.capabilities().binding != rhi::BindingModel::TextureSlots || textures == terrain_sample_textures_) return;
    terrain_sample_textures_ = textures;
    for (const auto& [index, block] : graph_blocks_) {
        if (index >= records_.size() || block.first + block.second > graph_words_.size()) continue;
        const GraphShader* g = graph_shader(shaders_[index]);
        if (g == nullptr || shadergraph::is_terrain_domain(g->domain) || (g->requirements & shadergraph::kNeedsTerrainSample) == 0u) continue;
        const auto first = graph_words_.begin() + static_cast<std::ptrdiff_t>(block.first);
        std::vector<std::uint32_t> words(first, first + static_cast<std::ptrdiff_t>(block.second));
        std::vector<std::uint32_t*> fields;
        if (const auto tw = graph_texture_words_.find(index); tw != graph_texture_words_.end())
            for (const std::uint32_t w : tw->second) if (w < words.size()) fields.push_back(&words[w]);
        GpuMaterial rec = records_[index];
        take_terrain_sample_textures(rec, shaders_[index]);
        std::vector<std::uint32_t> sources;
        std::vector<GraphTwin> twins = graph_twin_requests(words, graph_texture_words(handle_at(index)), graph_sampler_state_words(handle_at(index)));
        std::uint32_t held = kAnyWindow;
        windows_[index] = place(rec, kAnyWindow, fields, held, sources, twins, keys_[index], graph_shader(shaders_[index]));
        graph_twins_[index] = std::move(twins);
        graph_dirty_ = true;
        hold(index, held, std::move(sources));
        records_[index] = rec;
        std::copy(words.begin(), words.end(), first);
        revise(index);
        dirty_ = constants_dirty_ = graph_dirty_ = true;
        ++graph_version_;
        slot_limit_error(keys_[index], pair_table_samplers(index));
    }
    for (std::uint32_t index = 0; index < static_cast<std::uint32_t>(records_.size()); ++index) {
        if (index >= shaders_.size() || shaders_[index] != "Impostor" || free_.contains(index)) continue;
        GpuMaterial rec = records_[index];
        take_terrain_sample_textures(rec, shaders_[index]);
        std::vector<std::uint32_t> sources;
        std::uint32_t held = kAnyWindow;
        windows_[index] = place(rec, kAnyWindow, {}, held, sources);
        hold(index, held, std::move(sources));
        records_[index] = rec;
        revise(index);
        dirty_ = constants_dirty_ = true;
        slot_limit_error(keys_[index], pair_table_samplers(index));
    }
}

void MaterialStore::cutout_sources(std::uint32_t handle, std::vector<std::uint32_t>& out) const {
    const std::uint32_t index = slot_of(handle);
    if (index >= records_.size() || (records_[index].flags & kAlphaClip) == 0) return;
    const auto add = [&](std::uint32_t texture) {
        if (texture != 0 && texture != rhi::kInvalidBindless) out.push_back(registry_->source(texture));
    };
    const auto block = graph_blocks_.find(index);
    if (block == graph_blocks_.end()) { add(records_[index].base_map); return; }
    const auto layout = graph_layouts_.find(index);
    if (layout == graph_layouts_.end()) return;
    for (const std::uint32_t w : layout->second->cutout_words) if (w < block->second.second) add(graph_words_[block->second.first + w]);
}

void MaterialStore::set_graph_layout(std::uint32_t handle, std::shared_ptr<const GraphMaterialLayout> layout) {
    const std::uint32_t index = slot_of(handle);
    if (index >= records_.size()) return;
    if (layout) graph_layouts_[index] = std::move(layout);
    else graph_layouts_.erase(index);
}

// Each global texture gets a globals run of the material's own that points into its window.
void MaterialStore::set_global_texture_reads(std::uint32_t handle, std::vector<GlobalTextureRead> reads) {
    const std::uint32_t index = slot_of(handle);
    if (index >= records_.size()) return;
    std::vector<std::string> names;
    for (const GlobalTextureRead& r : reads) names.push_back(r.name);
    set_material_global_names(handle, std::move(names));
    const auto block = graph_blocks_.find(index);
    if (reads.empty() || index >= keys_.size() || block == graph_blocks_.end() || !registry_->per_set() || device_.capabilities().binding != rhi::BindingModel::TextureSlots) {
        global_reads_.erase(index);
        return;
    }
    GlobalReads g;
    for (const GlobalTextureRead& r : reads) {
        const std::uint32_t slot = global_slot("$material/" + keys_[index] + "/" + r.name, r.slots, global_words(r.name));
        if (r.word < block->second.second) graph_words_[block->second.first + r.word] = slot;
        g.slots.push_back(slot);
    }
    g.reads = std::move(reads);
    global_reads_[index] = std::move(g);
    place_global_reads(index);
}

// The window takes the global textures beside the material's own; a global-range one as a drawn global.
void MaterialStore::place_global_reads(std::uint32_t index) {
    const auto it = global_reads_.find(index);
    if (it == global_reads_.end() || index >= records_.size()) return;
    GlobalReads& g = it->second;
    g.primaries.assign(g.reads.size(), 0u);
    for (std::size_t i = 0; i < g.reads.size(); ++i) {
        const std::span<const std::uint32_t> w = global_words(g.reads[i].name);
        const std::uint32_t p = w.empty() ? 0u : w[0];
        if (p == 0 || p == rhi::kInvalidBindless || (sampler_source_ != nullptr && sampler_source_->key_of(p).empty())) continue;  // unset, or a removed texture
        g.primaries[i] = p;
        if (p < device_.capabilities().bindless_global) registry_->add_drawn_global(p);
    }
    g.aliases = g.primaries;
    GpuMaterial rec = records_[index];
    std::vector<std::uint32_t*> extra;
    const auto block = graph_blocks_.find(index);
    const auto tw = graph_texture_words_.find(index);
    if (block != graph_blocks_.end() && tw != graph_texture_words_.end())
        for (const std::uint32_t w : tw->second) if (w < block->second.second) extra.push_back(&graph_words_[block->second.first + w]);
    for (std::uint32_t& a : g.aliases) extra.push_back(&a);
    std::vector<std::uint32_t> sources;
    std::vector<GraphTwin> twins;
    if (block != graph_blocks_.end() && block->second.first + block->second.second <= graph_words_.size())
        twins = graph_twin_requests(std::span<const std::uint32_t>(graph_words_).subspan(block->second.first, block->second.second), graph_texture_words(handle_at(index)), graph_sampler_state_words(handle_at(index)));
    std::uint32_t held = kAnyWindow;
    windows_[index] = place(rec, kAnyWindow, extra, held, sources, twins, keys_[index], graph_shader(shaders_[index]));
    graph_twins_[index] = std::move(twins);
    graph_dirty_ = true;
    hold(index, held, std::move(sources));
    records_[index] = rec;
    revise(index);
    dirty_ = constants_dirty_ = graph_dirty_ = true;
    ++graph_version_;
    g.samplers.assign(g.reads.size(), 0xFFFFFFFFu);
    write_global_reads(g);
    const std::uint32_t own = pair_table_samplers(index);
    std::vector<std::uint32_t> distinct;
    for (const std::uint32_t t : {rec.base_map, rec.metallic_gloss_map, rec.bump_map, rec.occlusion_map, rec.emission_map, rec.detail_albedo_map, rec.detail_normal_map, rec.detail_mask,
                                  rec.parallax_map, rec.clear_coat_map, rec.holes_map, rec.splat_array, rec.normal_array, rec.mask_array, rec.control_array})
        if (t != 0 && t != rhi::kInvalidBindless && std::find(distinct.begin(), distinct.end(), t) == distinct.end()) distinct.push_back(t);
    for (const std::uint32_t* f : extra)
        if (*f != 0 && *f != rhi::kInvalidBindless && std::find(distinct.begin(), distinct.end(), *f) == distinct.end()) distinct.push_back(*f);
    if (own <= rhi::gles::kWindowSlots) slot_limit_error(keys_[index], static_cast<std::uint32_t>(distinct.size()));
}

// The material's runs: the shared words with its window's index, which takes the global's sampler.
void MaterialStore::write_global_reads(GlobalReads& g) {
    if (g.ground) {
        if (g.slots.empty()) return;
        std::vector<std::uint32_t> words(static_cast<std::size_t>(kGroundSplatSlots) * 4, 0u);
        compose_ground_splat(words, g.aliases.data());
        std::copy(words.begin(), words.end(), global_words_.begin() + static_cast<std::ptrdiff_t>(g.slots[0]) * 4);
    } else {
        for (std::size_t i = 0; i < g.reads.size() && i < g.slots.size(); ++i) {
            const std::span<const std::uint32_t> from = global_words(g.reads[i].name);
            const auto at = global_words_.begin() + static_cast<std::ptrdiff_t>(g.slots[i]) * 4;
            std::copy_n(from.begin(), std::min<std::size_t>(from.size(), static_cast<std::size_t>(g.reads[i].slots) * 4), at);
            *at = i < g.aliases.size() ? g.aliases[i] : 0u;
        }
    }
    global_dirty_ = true;
    for (std::size_t i = 0; i < g.reads.size() && i < g.aliases.size(); ++i) {
        const std::span<const std::uint32_t> w = global_words(g.reads[i].name);
        if (g.aliases[i] == 0 || w.size() < 2 || sampler_source_ == nullptr || i >= g.samplers.size() || g.samplers[i] == w[1]) continue;
        g.samplers[i] = w[1];
        if (const rhi::SamplerHandle h = sampler_source_->sampler_handle(w[1]); h.valid()) device_.set_table_sampler(g.aliases[i], h);
    }
}

const GraphMaterialLayout* MaterialStore::graph_layout(std::uint32_t handle) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = graph_layouts_.find(slot_of(handle));
    return it == graph_layouts_.end() ? nullptr : it->second.get();
}

void MaterialStore::copy_graph_variants(std::uint32_t from_handle, std::uint32_t to_handle) {
    const std::uint32_t from = slot_of(from_handle), to = slot_of(to_handle);
    if (from >= records_.size() || to >= records_.size() || from == to) return;
    if (const auto layout = graph_layouts_.find(from); layout != graph_layouts_.end()) graph_layouts_[to] = layout->second;
    const auto reads = global_reads_.find(from);
    set_global_texture_reads(to_handle, reads != global_reads_.end() && !reads->second.ground ? reads->second.reads : std::vector<GlobalTextureRead>{});
    const auto names = material_global_names(from_handle);
    set_material_global_names(to_handle, std::vector<std::string>(names.begin(), names.end()));
    const auto v = graph_variants_.find(from);
    ++shader_departures_;
    if (const auto n = graph_variant_names_.find(from); n != graph_variant_names_.end() && v != graph_variants_.end()) graph_variant_names_[to] = n->second;
    else graph_variant_names_.erase(to);
    if (v == graph_variants_.end()) { graph_variants_.erase(to); graph_variant_domains_.erase(to); return; }
    graph_variants_[to] = v->second;
    if (const auto d = graph_variant_domains_.find(from); d != graph_variant_domains_.end()) graph_variant_domains_[to] = d->second;
}

std::span<const std::uint32_t> MaterialStore::graph_upload_words() {
    if (!registry_->per_set() || graph_words_.empty()) return graph_words_;
    // texture slots read no sampler word: a Sampler State's names its (texture, twin) list after the blocks, ended by 0 (manual 07, "Texture slots")
    auto& slot_form = graph_slot_words_;
    if (graph_slot_version_ != graph_version_) {
        slot_form = graph_words_;
        for (const auto& [material, list] : graph_twins_) {
            const auto block = graph_blocks_.find(material);
            if (block == graph_blocks_.end() || block->second.first + block->second.second > graph_words_.size()) continue;
            std::vector<std::uint32_t> done;
            for (const GraphTwin& g : list) {
                if (g.index == 0 || g.sampler_word >= block->second.second || std::find(done.begin(), done.end(), g.sampler_word) != done.end()) continue;
                done.push_back(g.sampler_word);
                const auto at = static_cast<std::uint32_t>(slot_form.size());
                for (const GraphTwin& h : list)
                    if (h.sampler_word == g.sampler_word && h.index != 0 && h.texture_word < block->second.second) { slot_form.push_back(graph_words_[block->second.first + h.texture_word]); slot_form.push_back(h.index); }
                slot_form.push_back(0);
                slot_form.push_back(0);
                slot_form[block->second.first + g.sampler_word] = 0x80000000u | at;
            }
        }
        while (slot_form.size() % 4 != 0) slot_form.push_back(0);
        graph_slot_version_ = graph_version_;
    }
    return slot_form;
}

rhi::BufferHandle MaterialStore::graph_property_buffer() {
    if (!graph_dirty_ && graph_buffer_.valid()) return graph_buffer_;
    if (graph_buffer_.valid()) device_.destroy(graph_buffer_);
    const std::uint32_t zero[4] = {0, 0, 0, 0};
    std::span<const std::uint32_t> words = graph_words_.empty() ? std::span<const std::uint32_t>(zero) : graph_upload_words();
    graph_buffer_ = upload(device_, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words.data()), words.size_bytes()), rhi::BufferUsage::Storage, "graph-properties");
    graph_dirty_ = false;
    return graph_buffer_;
}

void MaterialStore::ensure_default() { if (!by_key_.contains("$default")) { GpuMaterial m; m.base_color[0] = 0.8f; m.base_color[1] = 0.8f; m.base_color[2] = 0.8f; default_ = gpu_index(add("$default", m, "Lit", false, false)); } }

rhi::BufferHandle MaterialStore::buffer() {
    ensure_default();
    if (!dirty_ && buffer_.valid()) return buffer_;
    if (buffer_.valid()) device_.destroy(buffer_);
    buffer_ = upload(device_, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(records_.data()), records_.size() * sizeof(GpuMaterial)), rhi::BufferUsage::Storage, "materials");
    dirty_ = false;
    uploaded_ = records_.size();
    return buffer_;
}

rhi::BufferHandle MaterialStore::constant_buffer() {
    ensure_default();
    if (!constants_dirty_ && constant_buffer_.valid()) return constant_buffer_;
    if (constant_buffer_.valid()) device_.destroy(constant_buffer_);
    static_assert(sizeof(GpuMaterial) <= kConstantStride, "a record fits its constant-buffer slot");
    std::vector<std::uint8_t> bytes(records_.size() * kConstantStride, 0);
    for (std::size_t i = 0; i < records_.size(); ++i) std::memcpy(bytes.data() + i * kConstantStride, &records_[i], sizeof(GpuMaterial));
    constant_buffer_ = upload(device_, bytes, rhi::BufferUsage::Constant, "material-constants");
    constants_dirty_ = false;
    return constant_buffer_;
}

rhi::BufferHandle MaterialStore::extension_buffer() {
    if (!extensions_dirty_ && extension_buffer_.valid()) return extension_buffer_;
    if (extension_buffer_.valid()) device_.destroy(extension_buffer_);
    static const std::uint8_t zeros[16] = {};
    const std::span<const std::uint8_t> bytes = extensions_.empty() ? std::span<const std::uint8_t>(zeros) : std::span<const std::uint8_t>(extensions_);
    extension_buffer_ = upload(device_, bytes, rhi::BufferUsage::Storage, "material-extensions");
    extensions_dirty_ = false;
    return extension_buffer_;
}

bool MaterialStore::set_extension_bytes(std::uint32_t handle, std::uint32_t byte_offset, std::span<const std::uint8_t> bytes) {
    const std::uint32_t index = slot_of(handle);
    if (index >= records_.size() || byte_offset > extension_slots_[index] || bytes.size() > extension_slots_[index] - byte_offset) return false;
    if (const auto it = water_changes_.find(handle); it != water_changes_.end()) {
        std::copy(bytes.begin(), bytes.end(), it->second.bytes.data() + byte_offset);
        return true;
    }
    const std::size_t at = static_cast<std::size_t>(records_[index].extension) + byte_offset;
    if (at + bytes.size() > extensions_.size()) return false;
    if (std::memcmp(extensions_.data() + at, bytes.data(), bytes.size()) == 0) return true;
    std::memcpy(extensions_.data() + at, bytes.data(), bytes.size());
    extensions_dirty_ = true;
    return true;
}

rhi::BufferHandle MaterialStore::terrain_layer_buffer() {
    if (!layers_dirty_ && layer_buffer_.valid()) return layer_buffer_;
    if (layer_buffer_.valid()) device_.destroy(layer_buffer_);
    const GpuTerrainLayer fallback;
    std::span<const GpuTerrainLayer> layers = terrain_layers_.empty() ? std::span<const GpuTerrainLayer>(&fallback, 1) : std::span<const GpuTerrainLayer>(terrain_layers_);
    // texture slots read no sampler word: a Terrain Lit layer's carries the index its array reads under (manual 07, "Texture slots")
    std::vector<GpuTerrainLayer> slot_form;
    if (registry_->per_set() && !terrain_layers_.empty()) {
        slot_form = terrain_layers_;
        for (std::size_t i = 0; i < slot_form.size() && i < layer_twins_.size(); ++i) {
            slot_form[i].splat_sampler = layer_twins_[i][0];
            slot_form[i].normal_sampler = layer_twins_[i][1];
            slot_form[i].mask_sampler = layer_twins_[i][2];
        }
        layers = slot_form;
    }
    layer_buffer_ = upload(device_, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(layers.data()), layers.size_bytes()),
                           rhi::BufferUsage::Storage | rhi::BufferUsage::Bindless, "terrain-layers");
    layers_dirty_ = false;
    return layer_buffer_;
}

// ---- material assets into the stores ----------------------------------------------------------------------
namespace {
// an RGBA8 image of one colour (the texture defaults "white", "grey", "bump", "red")
assets::Image solid(std::uint32_t size, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
    assets::Image img;
    img.width = img.height = size;
    img.format = assets::PixelFormat::RGBA8;
    img.pixels.resize(static_cast<std::size_t>(size) * size * 4);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4) { img.pixels[i] = r; img.pixels[i + 1] = g; img.pixels[i + 2] = b; img.pixels[i + 3] = a; }
    return img;
}
}  // namespace

bool prepare_material_image(assets::Image& img, bool is_color, assets::TextureRole role, assets::TextureCompression compression, std::string_view property, std::string_view reference, std::string& issue, bool rgb_normal, bool narrow_height) {
    if (is_color) {
        if (img.format != assets::PixelFormat::RGBA8) {
            assets::Image eight;
            std::string why;
            if (!assets::to_rgba8(std::move(img), eight, why)) {
                issue = std::string(property) + ": texture " + std::string(reference) + ": " + why;
                return false;
            }
            img = std::move(eight);
        }
        img.srgb = true;
        return true;
    }
    img.srgb = false;
    if (img.format == assets::PixelFormat::RGBA16) {
        rhi::Format want = assets::texture_precision_format(img.format, role, false, compression, rhi::Format::RGBA8Unorm, img.channels, rgb_normal);
        if (want == rhi::Format::R16Unorm && !narrow_height) want = rhi::Format::RGBA16Unorm;
        if (!is_unorm16_format(want)) {
            assets::Image eight;
            std::string why;
            if (!assets::to_rgba8(std::move(img), eight, why)) {
                issue = std::string(property) + ": texture " + std::string(reference) + ": " + why;
                return false;
            }
            img = std::move(eight);
            img.srgb = false;
        } else {
            img.channels = want == rhi::Format::R16Unorm ? 1 : want == rhi::Format::RG16Unorm ? 2 : 4;
        }
    }
    return true;
}

int texture_format_channels(rhi::Format format) noexcept {
    switch (format) {
        case rhi::Format::R8Unorm:
        case rhi::Format::R16Unorm:
        case rhi::Format::R16Float:
        case rhi::Format::R16Uint:
        case rhi::Format::R32Float:
        case rhi::Format::BC4Unorm:
        case rhi::Format::EacR11Unorm:
            return 1;
        case rhi::Format::RG8Unorm:
        case rhi::Format::RG16Unorm:
        case rhi::Format::RG16Float:
        case rhi::Format::RG32Float:
        case rhi::Format::RG32Uint:
        case rhi::Format::BC5Unorm:
        case rhi::Format::EacRg11Unorm:
            return 2;
        default:  // ETC2 RGB8 as BC1: the build takes it for an image whose alpha is 255 everywhere, and it samples alpha 1
            return 4;
    }
}

std::uint32_t find_material_texture(const TextureStore& textures, const std::string& reference, int min_channels, std::string& store_key) {
    if (const std::uint32_t existing = textures.find(reference)) {
        if (textures.holds(reference, min_channels, store_key)) return store_key == reference ? existing : textures.find(store_key);
        return 0;
    }
    store_key = reference;
    return 0;
}

std::uint32_t add_material_image(TextureStore& textures, const std::string& reference, const assets::Image& img, const MaterialTextureImportLoader& load_import, bool normal_map, std::string_view store_key) {
    MaterialTextureImport imp;
    if (load_import) (void)load_import(reference, imp);
    // the filter's edges are the sampler's wrap modes, whichever loader filled them
    imp.mips.edge_u = imp.sampler.wrap_u; imp.mips.edge_v = imp.sampler.wrap_v;
    const assets::MipBuildScope mip_scope(assets::MipBuildCause::AssetBind);
    const std::vector<assets::Image> chain = assets::build_mips(img, (imp.normal_map || normal_map) ? assets::TextureRole::Normal : assets::TextureRole::Color, imp.max_size, imp.mips);
    return textures.add_mips(store_key.empty() ? std::string_view(reference) : store_key, chain);
}
std::uint32_t add_derived_texture(TextureStore& textures, const std::string& reference, bool srgb, bool normal, bool rgb_normal, bool from_material, bool& pack_error, std::string& error, bool height, std::string_view store_key, bool* by_path_refused) {
    pack_error = false;
    if (by_path_refused != nullptr) *by_path_refused = false;
    error.clear();
    if (!textures.derived_source()) return 0;
    const std::string_view key = store_key.empty() ? std::string_view(reference) : store_key;
    if (const std::uint32_t existing = textures.find(key)) return existing;
    assets::TextureBlob blob;
    const TextureStore::DerivedTextureStatus status = textures.derived_source()(reference, normal ? assets::TextureRole::Normal : height ? assets::TextureRole::Height : assets::TextureRole::Color, srgb, (normal || height) && rgb_normal, from_material, blob, error);
    if (status == TextureStore::DerivedTextureStatus::ByPathRefused) { pack_error = true; if (by_path_refused != nullptr) *by_path_refused = true; return 0; }
    if (status == TextureStore::DerivedTextureStatus::PackMissing) { pack_error = true; return 0; }
    if (status != TextureStore::DerivedTextureStatus::Bound) return 0;
    const std::uint32_t idx = textures.add_derived(key, blob);
    if (idx == 0 && from_material && !error.empty()) pack_error = true;
    return idx;
}
std::uint32_t add_derived_texture(TextureStore& textures, const std::string& reference, bool srgb, bool normal, bool rgb_normal) {
    bool pack_error = false;
    std::string error;
    return add_derived_texture(textures, reference, srgb, normal, rgb_normal, false, pack_error, error);
}
assets::SamplerSettings imported_sampler(const std::string& reference, const MaterialTextureImportLoader& load_import) {
    MaterialTextureImport imp;
    if (load_import) (void)load_import(reference, imp);
    return imp.sampler;
}

void apply_texture_settings(assets::Image& img, const core::json::Value& settings) {
    if (const core::json::Value* s = settings.find("srgb"); s && s->type() == core::json::Type::Bool) img.srgb = s->as_bool() && img.format != assets::PixelFormat::RGBA32F;
}

bool texture_import_from_settings(const core::json::Value& settings, MaterialTextureImport& out) {
    std::string error;
    assets::TextureFormatSettings format;
    if (!assets::parse_mip_settings(settings, out.mips, error) || !assets::parse_sampler_settings(settings, out.sampler, error) || !assets::parse_format_settings(settings, format, error)) return false;
    const assets::TexturePlatformSettings desktop = format.for_profile("desktop");
    out.max_size = desktop.max_size;
    out.compression = desktop.compression;
    if (const core::json::Value* r = settings.find("role"); r != nullptr && r->type() == core::json::Type::String) {
        out.normal_map = r->as_string() == "normal";
        assets::TextureRole parsed{};
        if (assets::parse_role(r->as_string(), parsed)) {
            out.role = parsed;
            if (parsed != assets::TextureRole::Color && parsed != assets::TextureRole::Emissive) out.srgb = 0;
        }
    }
    if (const core::json::Value* s = settings.find("srgb"); s != nullptr && s->type() == core::json::Type::Bool) out.srgb = s->as_bool() ? 1 : 0;
    return true;
}

bool texture_file_import(const std::string& path, MaterialTextureImport& out) {
    assets::TextureFile head;
    std::string error;
    if (!assets::read_texture_file_header(path, head, error)) return false;
    out.sampler = head.sampler;
    return true;
}

bool load_texture_file(const std::string& path, assets::TextureFile& out) {
    std::string error;
    if (assets::read_texture_file(path, out, error)) return true;
    core::emit(core::Severity::Warning, "renderer", "texture " + path + ": " + error);
    return false;
}

std::uint32_t add_material_asset(MaterialStore& materials, TextureStore& textures, std::string_view key, const MaterialAsset& asset, const MaterialTextureLoader& load, std::vector<std::string>& issues, const MaterialTextureAssetLoader& load_asset, const MaterialTextureImportLoader& load_import, const MaterialAssetMissing& on_missing, bool force_terrain_fallback, const MaterialTextureResolver& resolves, bool census_only) {
    if (asset.family() == MaterialFamily::Decal) { issues.push_back("a Decal material draws through the renderer's decal store: add_decal_material_asset (decals.hpp)"); return 0xFFFFFFFFu; }
    if (asset.family() == MaterialFamily::Skybox) { issues.push_back("a Skybox material draws through the renderer's skyboxes: bind_skybox (environment.hpp)"); return 0xFFFFFFFFu; }
    GpuMaterial record = asset.record();
    record.sampler = textures.sampler();  // Terrain Lit's base maps (_MainTex, _MetallicTex): the engine's sampler
    if (asset.family() == MaterialFamily::Water) {
        const MaterialRecord own = water_record(asset.water);
        record.sampler = textures.material_sampler(assets::SamplerSettings{});
        return materials.add(key, record, asset.shader, asset.transparent(), asset.double_sided(), MaterialStore::kAnyWindow, {}, 0, &own);
    }
    const auto stand_in = [&](const MaterialTextureSlot& slot) -> std::uint32_t {
        const auto it = slot.stand_in == SlotStandIn::None ? asset.textures.end() : asset.textures.find(std::string(slot.name));
        if (it == asset.textures.end() || it->second.empty() || !resolves || !resolves(it->second)) return 0;
        return slot.stand_in == SlotStandIn::White ? textures.fallback_white() : slot.stand_in == SlotStandIn::MidGrey ? textures.fallback_mid_grey() : textures.fallback_flat_normal();
    };
    // the texture of a slot: the store's entry under its reference, sRGB for colour data
    auto texture = [&](const MaterialTextureSlot& slot) -> std::uint32_t {
        const std::string property(slot.name);
        const auto it = asset.textures.find(property);
        if (it == asset.textures.end() || it->second.empty()) return 0;
        assets::Image img;
        // built-in textures come from the engine, every other reference through the loader
        const bool builtin = unity_builtin_texture(it->second, img);
        MaterialTextureImport imp;
        bool has_imp = false;
        bool is_color = true, is_normal = false, narrow_height = false;
        assets::TextureRole role = assets::TextureRole::Color;
        std::string store_key = it->second;
        if (builtin) {
            if (const std::uint32_t existing = textures.find(it->second)) return existing;
        } else {
            // The import colour space applies whatever reads the texture (an sRGB detail albedo darkens Lit).
            has_imp = load_import && load_import(it->second, imp);
            const MaterialTextureSpec spec = resolve_material_texture_spec(asset.family(), property, has_imp ? &imp : nullptr);
            is_color = spec.srgb;
            is_normal = spec.role == assets::TextureRole::Normal;
            narrow_height = spec.narrow_height;
            role = spec.role;
            if (const std::uint32_t existing = find_material_texture(textures, it->second, spec.min_channels, store_key)) return existing;
            bool pack_error = false;
            std::string derr;
            const TextureBinding bind = texture_binding(spec);
            if (const std::uint32_t derived = add_derived_texture(textures, it->second, is_color, bind.role == assets::TextureRole::Normal, bind.rgb_normal, true, pack_error, derr, bind.role == assets::TextureRole::Height, store_key)) return derived;
            if (pack_error) { issues.push_back(property + ": " + derr); return 0; }
        }
        // a texture file: a 2D one is a map as an image is, with the sampler state it holds
        assets::TextureFile file;
        const bool from_file = !builtin && load_asset && load_asset(it->second, file);
        if (from_file && file.kind != assets::TextureFile::Kind::Texture2D) { issues.push_back(property + ": texture " + it->second + " is a volume or a cube, not a 2D map"); return 0; }
        if (from_file && file.packed()) return textures.add_packed(store_key, file);
        if (from_file) img = assets::texture_file_image(file);
        if (!builtin && !from_file) {
            const BakeTextureSlotScope slot_scope(BakeTextureSlot{asset.family(), property, std::nullopt, false, shadergraph::TextureDefault::White, false});
            if (!load || !load(it->second, img)) { if (on_missing) on_missing(property, it->second); issues.push_back(property + ": texture " + it->second + " did not load"); return 0; }
        }
        if (!builtin) {
            std::string why;
            if (!prepare_material_image(img, is_color, role, imp.compression, property, it->second, why, false, narrow_height)) { issues.push_back(std::move(why)); return 0; }
        }
        return add_material_image(textures, it->second, img, load_import, is_normal, store_key);
    };
    // the sampler of a slot's texture: its sampler state (the import defaults for none)
    auto sampler = [&](const MaterialTextureSlot& slot, std::size_t layer = 0) -> std::uint32_t {
        const std::string property = slot_key(slot, layer);
        const auto it = asset.textures.find(property);
        if (it == asset.textures.end() || it->second.empty()) return textures.material_sampler(assets::SamplerSettings{}, property);
        return textures.material_sampler(imported_sampler(it->second, load_import), it->second);
    };
    const MaterialFamily family = asset.family();
    static constexpr const MaterialTextureSlot& kSplat = texture_slot("_Splat", MaterialFamily::Terrain);
    static constexpr const MaterialTextureSlot& kNormal = texture_slot("_Normal", MaterialFamily::Terrain);
    static constexpr const MaterialTextureSlot& kMask = texture_slot("_Mask", MaterialFamily::Terrain);
    static constexpr const MaterialTextureSlot& kControl = texture_slot("_Control", MaterialFamily::Terrain);
    static constexpr const MaterialTextureSlot& kHoles = texture_slot("_TerrainHolesTexture", MaterialFamily::Terrain);
    std::vector<GpuTerrainLayer> layers;
    if (census_only) {
        if (family == MaterialFamily::Terrain) {
            const auto it = asset.textures.find(std::string(kHoles.name));
            if (it != asset.textures.end() && !it->second.empty() && (!resolves || resolves(it->second))) record.flags |= kTerrainHoles;
        } else if (family == MaterialFamily::Surface) {
            const std::uint32_t ref_bits = material_texture_variant_flags(asset, resolves);
            record.variant |= ref_bits;
            if ((ref_bits & kLitDetail) != 0) { record.flags |= kDetail; if (record.detail_albedo_scale != 1.0f) record.flags |= kDetailScaled; }
        }
    } else if (family == MaterialFamily::Terrain) {
        // texture arrays (one handle per draw, the layer chosen per pixel): splat (sRGB), normal, mask, control maps
        const std::size_t count = asset.terrain.layers.size();
        const std::string base(key);
        auto try_prederived_array = [&](std::string_view kind, std::uint32_t& out_handle, std::uint32_t* out_width, bool& pack_error) -> bool {
            const std::string arr_key = base + "#" + std::string(kind);
            if (const std::uint32_t existing = textures.find(arr_key)) {
                out_handle = existing;
                if (out_width != nullptr) *out_width = textures.size(arr_key)[0];
                return true;
            }
            if (!textures.terrain_array_source()) return false;
            std::vector<assets::TextureBlob> blobs;
            std::string derr;
            const TextureStore::DerivedTextureStatus st = textures.terrain_array_source()(key, kind, blobs, derr);
            if (st == TextureStore::DerivedTextureStatus::Bound && !blobs.empty()) {
                out_handle = textures.add_encoded_array(arr_key, blobs);
                if (out_width != nullptr) *out_width = blobs[0].width;
                return out_handle != 0;
            }
            if (st == TextureStore::DerivedTextureStatus::PackMissing || st == TextureStore::DerivedTextureStatus::Failed) {
                issues.push_back(std::string(kind) + ": " + derr);
                pack_error = true;
                return false;
            }
            return false;
        };
        bool any_normal_prop = false, any_mask_prop = false;
        for (std::size_t i = 0; i < count; ++i) {
            if (const auto it = asset.textures.find(slot_key(kNormal, i)); it != asset.textures.end() && !it->second.empty()) any_normal_prop = true;
            if (const auto it = asset.textures.find(slot_key(kMask, i)); it != asset.textures.end() && !it->second.empty()) any_mask_prop = true;
        }
        bool pre_pack_error = force_terrain_fallback;
        std::uint32_t pre_splat = 0, pre_normal = 0, pre_mask = 0, pre_control = 0, pre_control_w = 0;
        const bool have_pre_splat = pre_pack_error || count == 0 || try_prederived_array("splat", pre_splat, nullptr, pre_pack_error);
        const bool have_pre_normal = pre_pack_error || !any_normal_prop || try_prederived_array("normal", pre_normal, nullptr, pre_pack_error);
        const bool have_pre_mask = pre_pack_error || !any_mask_prop || try_prederived_array("mask", pre_mask, nullptr, pre_pack_error);
        const bool have_pre_control = pre_pack_error || try_prederived_array("control", pre_control, &pre_control_w, pre_pack_error);
        if (pre_pack_error) {
            for (std::size_t i = 0; i < count; ++i) {
                layers.push_back(terrain_layer_record(asset.terrain.layers[i], asset.terrain.terrain_size, false));
            }
            if (count > 0) {
                const std::vector<assets::Image> splat_fb(count, solid(4, 128, 128, 128, 255));
                const std::vector<assets::Image> normal_fb(count, solid(4, 128, 128, 255, 255));
                record.splat_array = textures.add_array(base + "#fallback-splat", splat_fb, true);
                record.normal_array = textures.add_array(base + "#fallback-normal", normal_fb, false, {}, assets::TextureRole::Normal);
            }
            const std::size_t groups = std::max<std::size_t>(1, (count + 3) / 4);
            std::vector<assets::Image> control_fb(groups);
            for (std::size_t g = 0; g < groups; ++g) control_fb[g] = g == 0 ? solid(4, 255, 0, 0, 0) : solid(4, 0, 0, 0, 0);
            record.control_array = textures.add_array(base + "#fallback-control", control_fb, false);
            record.control_size = 4;
        } else if (have_pre_splat && have_pre_normal && have_pre_mask && have_pre_control) {
            for (std::size_t i = 0; i < count; ++i) {
                const auto it = asset.textures.find(slot_key(kMask, i));
                const bool hm = it != asset.textures.end() && !it->second.empty();
                layers.push_back(terrain_layer_record(asset.terrain.layers[i], asset.terrain.terrain_size, hm));
            }
            record.splat_array = pre_splat;
            record.normal_array = pre_normal;
            if (any_mask_prop && pre_mask != 0) { record.mask_array = pre_mask; record.flags |= kMaskMap; }
            record.control_array = pre_control;
            record.control_size = pre_control_w;
        } else {
            auto load_layer = [&](const MaterialTextureSlot& slot, std::size_t layer, assets::Image& out, assets::MipSettings* mips = nullptr) {
                const std::string property = slot_key(slot, layer);
                const auto it = asset.textures.find(property);
                if (it == asset.textures.end() || it->second.empty()) return false;
                if (!load || !load(it->second, out)) { if (on_missing) on_missing(property, it->second); issues.push_back(property + ": texture " + it->second + " did not load"); return false; }
                MaterialTextureImport imp;
                const bool has_imp = load_import && load_import(it->second, imp);
                const assets::TextureRole eff_role = has_imp && imp.role == assets::TextureRole::Height ? assets::TextureRole::Height : slot.role;
                std::string why;
                if (!prepare_material_image(out, slot.srgb, eff_role, imp.compression, property, it->second, why)) { issues.push_back(std::move(why)); return false; }
                if (mips != nullptr && has_imp) { *mips = imp.mips; mips->edge_u = imp.sampler.wrap_u; mips->edge_v = imp.sampler.wrap_v; }
                return true;
            };
            std::vector<assets::Image> splat(count), normal(count), mask(count);
            std::vector<assets::MipSettings> splat_mips(count), normal_mips(count), mask_mips(count);
            std::vector<bool> has_mask(count, false);
            bool any_normal = false, any_mask = false;
            for (std::size_t i = 0; i < count; ++i) {
                if (!load_layer(kSplat, i, splat[i], &splat_mips[i])) splat[i] = solid(4, 128, 128, 128, 255);  // middle grey
                if (load_layer(kNormal, i, normal[i], &normal_mips[i])) any_normal = true; else normal[i] = solid(4, 128, 128, 255, 255);  // "bump"
                if (load_layer(kMask, i, mask[i], &mask_mips[i])) { any_mask = true; has_mask[i] = true; } else mask[i] = solid(4, 128, 128, 128, 128);  // "grey"
                layers.push_back(terrain_layer_record(asset.terrain.layers[i], asset.terrain.terrain_size, has_mask[i]));
            }
            const std::size_t groups = std::max<std::size_t>(1, (count + 3) / 4);
            std::vector<assets::Image> control(groups);
            for (std::size_t g = 0; g < groups; ++g) if (!load_layer(kControl, g, control[g])) control[g] = g == 0 ? solid(4, 255, 0, 0, 0) : solid(4, 0, 0, 0, 0);  // "red" for the first
            auto note_array_promotion = [&](const std::string& array_key, std::span<const assets::Image> arr, const MaterialTextureSlot& slot, bool existed) {
                if (existed) return;
                for (std::size_t i = 0; i < arr.size(); ++i) {
                    if (arr[i].format == assets::PixelFormat::RGBA8) continue;
                    const std::string prop = slot_key(slot, i);
                    const auto it = asset.textures.find(prop);
                    const std::string ref = it != asset.textures.end() ? it->second : std::string();
                    core::emit(core::Severity::Info, "renderer", "terrain array " + array_key + " uses " + std::string(rhi::format_name(textures.format(array_key))) + " because layer " + std::to_string(i) + " (" + prop + ": " + ref + ") is high precision");
                    return;
                }
            };
            if (count > 0) {
                record.splat_array = textures.add_array(base + "#splat", splat, true, splat_mips);
                if (any_normal) {
                    const bool existed = textures.find(base + "#normal") != 0;
                    record.normal_array = textures.add_array(base + "#normal", normal, false, normal_mips, assets::TextureRole::Normal);
                    note_array_promotion(base + "#normal", normal, kNormal, existed);
                }
                if (any_mask) {
                    const bool existed = textures.find(base + "#mask") != 0;
                    record.mask_array = textures.add_array(base + "#mask", mask, false, mask_mips);
                    note_array_promotion(base + "#mask", mask, kMask, existed);
                    record.flags |= kMaskMap;
                }
            }
            const bool control_existed = textures.find(base + "#control") != 0;
            record.control_array = textures.add_array(base + "#control", control, false);
            note_array_promotion(base + "#control", control, kControl, control_existed);
            record.control_size = control[0].width;
        }
        for (std::size_t i = 0; i < layers.size(); ++i)
            if (layers[i].has_mask != 0) layers[i].has_mask = mask_word(textures.mean(record.mask_array, static_cast<std::uint32_t>(i)).height_span * std::fabs(layers[i].mask_remap_scale[2]));
        std::uint32_t holes = 0;
        if (!pre_pack_error) if (const auto hit = asset.textures.find(std::string(kHoles.name)); hit != asset.textures.end() && !hit->second.empty()) {
            const std::string hkey = base + "#holes";
            if (const std::uint32_t existing = textures.find(hkey)) {
                holes = existing;
            } else if (textures.terrain_array_source()) {
                std::vector<assets::TextureBlob> hblobs;
                std::string herr;
                const TextureStore::DerivedTextureStatus hst = textures.terrain_array_source()(key, "holes", hblobs, herr);
                if (hst == TextureStore::DerivedTextureStatus::Bound && !hblobs.empty()) holes = textures.add_derived(hkey, hblobs[0]);
                else if (hst == TextureStore::DerivedTextureStatus::PackMissing || hst == TextureStore::DerivedTextureStatus::Failed) issues.push_back(std::string(kHoles.name) + ": " + herr);
                else holes = texture(kHoles);
            } else {
                holes = texture(kHoles);
            }
        }
        if (holes != 0) { record.holes_map = holes; record.flags |= kTerrainHoles; }
        // where the rain's puddles stand (manual 38, "Wetness"), in the slot of Lit's detail mask
        static constexpr const MaterialTextureSlot& kPuddles = texture_slot("_PuddleMap", MaterialFamily::Terrain);
        record.*(kPuddles.map) = texture(kPuddles);
        record.*(kPuddles.sampler) = sampler(kPuddles);
        // Layer samplers: each layer's own states, or sampler_layer's (layer 0's for a converted terrain).
        for (std::size_t i = 0; i < count; ++i) {
            const std::int32_t from = asset.terrain.layers[i].sampler_layer;
            const std::size_t n = from >= 0 && static_cast<std::size_t>(from) < count ? static_cast<std::size_t>(from) : i;
            layers[i].splat_sampler = sampler(kSplat, n);
            layers[i].normal_sampler = sampler(kNormal, n);
            layers[i].mask_sampler = sampler(kMask, n);
        }
        record.splat_sampler = sampler(kSplat);
        record.normal_sampler = sampler(kNormal);
        record.mask_sampler = sampler(kMask);
        assets::SamplerSettings alphamap, holes_s;
        alphamap.wrap_u = alphamap.wrap_v = alphamap.wrap_w = assets::TextureWrap::Clamp;
        holes_s = alphamap;
        holes_s.filter = assets::TextureFilter::Point;
        record.control_sampler = textures.material_sampler(alphamap, "TerrainData alphamaps");
        record.holes_sampler = textures.material_sampler(holes_s, "TerrainData holes");
    } else {
        // each map with its own texture's sampler state
        bool mask_loaded = false;
        for (const MaterialTextureSlot& s : kMaterialTextureSlots) {
            if (s.family != family || s.map == nullptr || !slot_in_use(s, asset, record.flags)) continue;
            std::uint32_t map = texture(s);
            if (s.map == &GpuMaterial::metallic_gloss_map) mask_loaded = map != 0;
            if (map == 0) map = stand_in(s);
            record.*(s.map) = map;
            record.*(s.sampler) = sampler(s);
        }
        // a render texture holds premultiplied alpha: the shader takes it straight after filtering, unless the material blends premultiplied
        const bool blends_premultiplied = (record.flags & kTransparent) != 0 && (family == MaterialFamily::Particles ? asset.particle.blend : asset.surface.blend) == BlendMode::Premultiply;
        if (const auto bm = asset.textures.find("_BaseMap"); record.base_map != 0 && !blends_premultiplied && bm != asset.textures.end() && textures.premultiplied(bm->second)) record.features |= GpuMaterial::kFeatureBaseMapPremultiplied;
        if (family == MaterialFamily::Surface) {
            if ((record.features & GpuMaterial::kFeatureParallaxMask) != 0) {
                // the white stand-in of a missing mask would be a raised height
                record.parallax_map = record.metallic_gloss_map == 0 || mask_loaded ? record.metallic_gloss_map : textures.fallback_mid_grey();
                record.parallax_sampler = record.metallic_gloss_sampler;
            }
            if (record.parallax_map != 0 && texture_format_channels(textures.format(textures.key_of(record.parallax_map))) == 1)
                record.features |= GpuMaterial::kFeatureParallaxRed;
            if (record.detail_albedo_map != 0 || record.detail_normal_map != 0) { record.flags |= kDetail; if (record.detail_albedo_scale != 1.0f) record.flags |= kDetailScaled; }  // a detail map switches the detail layer on
        }
    }
    // stochastic sampling blends around each map's mean, the import's linear mean colour (manual 15, "Stochastic sampling"); a map
    // whose mean the store does not hold (a texture drawn on the GPU) is named, and the material draws its plain tiling
    std::string no_mean;
    const auto mean_of_map = [&](std::uint32_t index, std::uint32_t slice, const char* property) {
        const TextureMean m = textures.mean(index, slice);
        if (!m.known && no_mean.empty()) {
            const auto it = asset.textures.find(property);
            no_mean = it != asset.textures.end() && !it->second.empty() ? it->second : std::string(textures.key_of(index));
        }
        return m;
    };
    if ((record.features & GpuMaterial::kFeatureStochastic) != 0) {
        record.stochastic[1] = stochastic_mean_rgb_word(mean_of_map(record.base_map, 0, "_BaseMap").rgba);
        record.stochastic[2] = stochastic_mean_rgba_word(mean_of_map(record.metallic_gloss_map, 0, "_MetallicGlossMap").rgba);
        // a normal map without a known mean keeps its lean
        if (const TextureMean normal = textures.mean(record.bump_map); record.bump_map != 0 && normal.known) record.stochastic_lean = stochastic_normal_word(normal.rgba);
        if (!no_mean.empty()) { record.features &= ~GpuMaterial::kFeatureStochastic; record.stochastic[0] = record.stochastic[1] = record.stochastic[2] = record.stochastic_lean = 0; }
    }
    if ((record.variant & kLitStochastic) != 0) {
        for (std::size_t i = 0; i < layers.size(); ++i) {
            const auto slice = static_cast<std::uint32_t>(i);
            layers[i].stochastic_diffuse_mean = stochastic_mean_rgb_word(mean_of_map(record.splat_array, slice, slot_key(kSplat, i).c_str()).rgba);
            layers[i].stochastic_mask_mean = stochastic_mean_rgba_word(mean_of_map(record.mask_array, slice, slot_key(kMask, i).c_str()).rgba);
            // a normal map without a known mean keeps its lean
            const TextureMean normal = textures.mean(record.normal_array, slice);
            if (record.normal_array != 0 && normal.known && layers[i].stochastic != 0) layers[i].stochastic = stochastic_layer_word(normal.rgba, layers[i].normal_scale);
        }
        if (!no_mean.empty()) { record.variant &= ~static_cast<std::uint32_t>(kLitStochastic); record.stochastic[0] = 0; }
    }
    if (!no_mean.empty()) issues.push_back("stochastic sampling of " + std::string(key) + " needs the mean colour of " + no_mean + ", which the texture store does not hold (manual 15, \"Stochastic sampling\"): the material draws its plain tiling");
    // the ground splat form draws through its own program and reads its block of globals
    const bool splat = family == MaterialFamily::Surface && asset.surface.ground_splat;
    if (family == MaterialFamily::Surface && asset.surface.world_grade) { record.world_grade = 1; materials.recompose_form_globals(); }
    if (splat) record.form_globals = materials.global_slot(kGroundSplatBlock, kGroundSplatSlots);
    materials.release_skin_slot_by_key(key);
    std::string bound_skin_profile_key;
    std::int8_t bound_skin_slot = -1;
    if (family == MaterialFamily::Surface && asset.surface.skin) {
        if (asset.surface.clear_coat || (record.flags & kClearCoat) != 0) {
            record.features &= ~GpuMaterial::kFeatureSkin;
            const std::string msg = "material " + std::string(key) + ": skin shading cannot be combined with clear coat";
            core::emit(core::Severity::Error, "renderer", msg);
            issues.push_back(msg);
        } else if (asset.shader != "Lit" && asset.shader != "ComplexLit") {
            record.features &= ~GpuMaterial::kFeatureSkin;
            const std::string msg = "material " + std::string(key) + ": skin shading applies to Lit materials only";
            core::emit(core::Severity::Error, "renderer", msg);
            issues.push_back(msg);
        } else {
            const std::string_view raw_profile = schema::intern_text(asset.surface.diffusion_profile);
            const std::string profile_key = raw_profile.empty() ? std::string("default") : std::string(raw_profile);
            const DiffusionProfile* known = materials.known_diffusion_profile(profile_key);
            DiffusionProfile resolved_profile;
            bool profile_ok = true;
            if (known != nullptr) {
                resolved_profile = *known;
            } else if (!raw_profile.empty()) {
                profile_ok = false;
                const std::string msg = "material " + std::string(key) + ": diffusion profile " + profile_key + " is not bound: drawing as Lit";
                core::emit(core::Severity::Error, "renderer", msg);
                issues.push_back(msg);
            }
            std::uint32_t slot_index = 0;
            if (!profile_ok || !materials.acquire_diffusion_slot(profile_key, resolved_profile, slot_index, key, &textures)) {
                record.features &= ~GpuMaterial::kFeatureSkin;
                write_skin_overlay(record, GpuSkinOverlay{});
            } else {
                const DiffusionProfileSlot* slot = materials.diffusion_profile_slot(slot_index);
                GpuSkinOverlay ov;
                // Thickness map from asset.textures["_ThicknessMap"], falling back to SurfaceMaterialProperties::thickness_map.
                std::string thick_ref;
                if (const auto tit = asset.textures.find("_ThicknessMap"); tit != asset.textures.end() && !tit->second.empty()) thick_ref = tit->second;
                else if (!asset.surface.thickness_map.empty()) thick_ref = std::string(schema::intern_text(asset.surface.thickness_map));
                if (!thick_ref.empty()) {
                    if (asset.textures.find("_ThicknessMap") != asset.textures.end()) {
                        ov.thickness_map = texture(texture_slot("_ThicknessMap"));
                        ov.thickness_sampler = sampler(texture_slot("_ThicknessMap"));
                    } else {
                        if (const std::uint32_t existing_t = textures.find(thick_ref)) {
                            ov.thickness_map = existing_t;
                        } else if (!census_only && load) {
                            assets::Image img;
                            if (load(thick_ref, img)) {
                                MaterialTextureImport imp;
                                if (load_import) (void)load_import(thick_ref, imp);
                                std::string why;
                                if (prepare_material_image(img, false, assets::TextureRole::Mask, imp.compression, "_ThicknessMap", thick_ref, why)) {
                                    ov.thickness_map = add_material_image(textures, thick_ref, img, load_import, false);
                                } else {
                                    issues.push_back(std::move(why));
                                }
                            } else {
                                if (on_missing) on_missing("_ThicknessMap", thick_ref);
                                issues.push_back("_ThicknessMap: texture " + thick_ref + " did not load");
                            }
                        }
                        ov.thickness_sampler = textures.material_sampler(imported_sampler(thick_ref, load_import), thick_ref);
                    }
                } else {
                    ov.thickness_sampler = record.sampler;
                }
                ov.lookup_texture = materials.skin_lookup_texture();
                ov.lookup_sampler = materials.skin_lookup_sampler();
                ov.slot = slot_index;
                ov.delta_mask = slot != nullptr ? slot->taps_high.delta_mask : 0u;
                ov.zero_distance = resolved_profile.is_zero_distance();
                ov.lobe_sharp = asset.surface.skin_lobe_sharp;
                ov.lobe_broad = asset.surface.skin_lobe_broad;
                ov.lobe_mix = asset.surface.skin_lobe_mix;
                const auto d = resolved_profile.effective_d();
                ov.d[0] = d[0]; ov.d[1] = d[1]; ov.d[2] = d[2];
                ov.transmission_tint[0] = resolved_profile.transmission_tint.x;
                ov.transmission_tint[1] = resolved_profile.transmission_tint.y;
                ov.transmission_tint[2] = resolved_profile.transmission_tint.z;
                ov.thickness_remap[0] = resolved_profile.thickness_remap.x;
                ov.thickness_remap[1] = resolved_profile.thickness_remap.y;
                record.features |= GpuMaterial::kFeatureSkin;
                write_skin_overlay(record, ov);
                bound_skin_profile_key = profile_key;
                bound_skin_slot = static_cast<std::int8_t>(slot_index);
            }
        }
    }
    const MaterialStencil st = asset.stencil();
    const std::uint32_t out_index = materials.add(key, record, splat ? kGroundSplatShader : std::string_view(asset.shader), asset.transparent(), asset.double_sided(), MaterialStore::kAnyWindow, layers, family == MaterialFamily::Terrain ? asset.terrain.basemap_resolution : 0u, nullptr, pack_stencil_state(st), st.ref);
    materials.set_skin_profile_slot(out_index, bound_skin_profile_key, bound_skin_slot);
    if (family != MaterialFamily::Terrain) {
        const auto bm = asset.textures.find("_BaseMap");
        const bool blends_premultiplied = (record.flags & kTransparent) != 0 && (family == MaterialFamily::Particles ? asset.particle.blend : asset.surface.blend) == BlendMode::Premultiply;
        materials.set_base_map_ref(out_index, MaterialStore::BaseMapRef{bm != asset.textures.end() ? bm->second : std::string(), blends_premultiplied});
    } else {
        materials.set_base_map_ref(out_index, {});
    }
    return out_index;
}

}  // namespace jage::renderer
