#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <functional>
#include <set>
#include <span>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/texture.hpp"
#include "jage/assets/texture_file.hpp"
#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/memory.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/schema/types.hpp"
#include "jage/renderer/water_material.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/load_uploads.hpp"
#include "jage/renderer/material_types.hpp"
#include "jage/renderer/skin.hpp"
#include "jage/renderer/runtime_texture.hpp"
#include "jage/renderer/window_registry.hpp"
#include "jage/shadergraph/codegen.hpp"
#include "jage/shadergraph/library.hpp"

// GPU stores: meshes (vertex and index buffer per LOD), bindless textures, material records.
namespace jage::jobs { class Counter; }
namespace jage::scene { struct Mat4; }

namespace jage::renderer {
struct GraphMaterialLayout;
class GeometryPool;
class SharedContent;
class TextureReads;
class LoaderThreads;
class Renderer;

// The vertex of every mesh; particles put the next flipbook frame in UV2 and the blend in TEXCOORD1.x (anim_blend).
struct GpuVertex { float px, py, pz; float nx, ny, nz; float tx, ty, tz, tw; float u0, v0; float u1, v1; std::uint32_t color; float anim_blend; };
static_assert(sizeof(GpuVertex) == 64, "GpuVertex is 64 bytes");
// Optional second vertex stream uploaded only when a mesh carries UV2 or UV3 (TEXCOORD2/3, 16 bytes a vertex).
struct GpuUv23 { float u2, v2, u3, v3; };
static_assert(sizeof(GpuUv23) == 16, "GpuUv23 is 16 bytes");

// What a mesh's optional second vertex stream holds: Custom (raw stride-matched bytes), Splat (4-component UV3), or Uv23 (UV2+UV3).
enum class ExtraStreamKind : std::uint8_t { None = 0, Custom = 1, Splat = 2, Uv23 = 3 };

struct MeshGeometry;
// The bytes of `count` indices in a buffer: whole words, as a buffer copy takes them.
[[nodiscard]] constexpr std::uint64_t index_bytes(std::uint64_t count, rhi::IndexType type) noexcept { return type == rhi::IndexType::UInt16 ? (count * 2 + 3) / 4 * 4 : count * 4; }
// `extra`: a second vertex stream (ExtraStreamKind), `extra_stride` bytes per vertex
// shadow: position and uv0 packed (20 bytes a vertex), the shadow pass's stream where a runtime mesh has one
struct GpuLod { rhi::BufferHandle vertices, indices; std::uint32_t index_count = 0, vertex_count = 0; std::uint32_t highest_index = 0xFFFFFFFFu; float screen_fraction = 1; rhi::BufferHandle extra; std::uint32_t extra_stride = 0; ExtraStreamKind extra_kind = ExtraStreamKind::None; rhi::BufferHandle shadow; bool owns_vertices = true, owns_indices = true, owns_extra = true;
               rhi::IndexType index_type = rhi::IndexType::UInt32;
               std::uint32_t page = 0xFFFFFFFFu; std::uint64_t vertex_offset = 0, index_offset = 0;
               [[nodiscard]] std::uint32_t index_stride() const noexcept { return index_type == rhi::IndexType::UInt16 ? 2u : 4u; }
               [[nodiscard]] std::uint64_t index_bytes() const noexcept { return renderer::index_bytes(index_count, index_type); } };  // highest_index: 0xFFFFFFFF where the store never saw the indices; page: its geometry pool page, both streams at their offsets
// A packed runtime mesh's vertex: where each attribute the shaders read lies in its stride; an absent one reads the default vertex.
struct GpuVertexAttribute { rhi::VertexFormat format = rhi::VertexFormat::Float3; std::uint32_t offset = 0; bool present = false; bool operator==(const GpuVertexAttribute&) const = default; };
struct GpuVertexLayout {
    std::uint32_t stride = 0;
    GpuVertexAttribute position, normal, tangent, uv0, uv1, color, uv2, uv3;
    bool operator==(const GpuVertexLayout&) const = default;
};
// Deterministic FNV-1a 64-bit hash of a GpuVertexLayout (matches core::hash_vertex_layout; 0 when stride == 0).
[[nodiscard]] std::uint64_t gpu_vertex_layout_hash(const GpuVertexLayout& layout) noexcept;
[[nodiscard]] std::atomic<std::uint64_t>& mesh_geometry_bytes() noexcept;  // the memory pool "mesh-geometry"
// The first LOD's positions and triangles on the CPU: what the scene clipmap voxelises (manual 15, "Scene clipmap").
struct MeshGeometry {
    std::vector<float> positions;  // xyz per vertex
    std::vector<std::uint32_t> indices;
    core::MemoryShare held = core::MemoryShare(mesh_geometry_bytes());
    void count() noexcept { held.set(sizeof *this + core::held_bytes(positions) + core::held_bytes(indices)); }
};
// An unavailable level yields first to a coarser one, then to a finer one.
template<class Ready>
[[nodiscard]] constexpr std::uint32_t resident_level(std::uint32_t wanted, std::uint32_t count, Ready ready) {
    if (wanted >= count) return 0xFFFFFFFFu;
    for (auto i = wanted; i < count; ++i) if (ready(i)) return i;
    for (auto i = wanted; i != 0; --i) if (ready(i - 1)) return i - 1;
    return 0xFFFFFFFFu;
}

// The original thresholds and numbers while the GPU table holds only resident levels.
struct GpuMesh;
struct PartialLevels {
    std::vector<float> fractions;
    std::vector<std::uint32_t> resident;
private:
    friend class MeshStore;
    friend class Renderer;
    friend void world_bounds(const scene::Mat4&, const GpuMesh&, float[4], float[4]) noexcept;
    schema::Vec3 lo{}, hi{};  // validation and conservative culling while a level is missing
};
struct GpuMesh {
    std::vector<GpuLod> lods;
    std::shared_ptr<const MeshGeometry> geometry;  // null: a mesh the clipmap cannot read (GPU-only vertices, skinned)
    std::uint32_t layout = 0;  // MeshStore::layout; 0: JAGE's 64-byte vertex
    schema::Vec3 bounds_center{};
    float bounds_radius = 0;
    schema::Vec3 bounds_min{}, bounds_max{};
    std::uint32_t draw_revision = 0;  // writes under the same handle, including meshes without a CPU copy
    std::uint64_t key_hash = 0;  // fnv1a64 of its key: the opaque order's mesh key
    std::uint64_t pose = 0;      // a digest of what its vertices were posed from; 0: no pose writes them
    std::shared_ptr<const PartialLevels> partial;
    struct LevelBox { schema::Vec3 lo, hi; };
    std::optional<LevelBox> wider;  // level zero still sets the switch distances
    [[nodiscard]] const schema::Vec3& cull_min() const noexcept { return wider ? wider->lo : bounds_min; }
    [[nodiscard]] const schema::Vec3& cull_max() const noexcept { return wider ? wider->hi : bounds_max; }
    // The chosen level or its coarser neighbour, then the nearest finer one.
    [[nodiscard]] std::uint32_t resident_slot(std::uint32_t wanted) const noexcept {
        if (lods.empty()) return 0xFFFFFFFFu;
        const auto last = static_cast<std::uint32_t>(lods.size() - 1);
        if (!partial) return std::min(wanted, last);
        const auto& levels = partial->resident;
        const auto it = std::lower_bound(levels.begin(), levels.end(), wanted);
        return it == levels.end() ? last : static_cast<std::uint32_t>(it - levels.begin());
    }
    [[nodiscard]] std::uint32_t level_number(std::uint32_t slot) const noexcept {
        if (!partial) return slot;
        return slot < partial->resident.size() ? partial->resident[slot] : static_cast<std::uint32_t>(partial->fractions.size());
    }
};

// What a level is found by while a pool shares: its bytes, those of its second stream, and how many of each.
struct PoolContent { std::uint64_t hash = 0; std::array<std::uint64_t, 3> sizes{}; bool operator==(const PoolContent&) const = default; };
// A block of the geometry pool that no level has yet.
struct PoolBlock {
    std::uint32_t page = 0xFFFFFFFFu;
    std::uint64_t offset = 0, vertex_bytes = 0, size = 0;  // the indices follow the vertices at offset + vertex_bytes
    rhi::BufferHandle buffer;
    std::uint8_t* mapped = nullptr;  // the block itself, written directly; null: the page lies in the device's memory, copies fill it
    LoadUploads::Ticket ticket;
    [[nodiscard]] bool valid() const noexcept { return page != 0xFFFFFFFFu; }
};
struct LoadedMesh;

// A mesh's handle: its 1-based slot in the low 18 bits, the slot's generation above; 0 is none (manual 15, "Mesh handles").
using MeshHandle = std::uint32_t;

class MeshStore {
public:
    static constexpr std::uint32_t kSlotBits = 18;
    static constexpr std::uint32_t kSlotMask = (1u << kSlotBits) - 1u;
    static constexpr std::uint32_t kGenMask = (1u << (32u - kSlotBits)) - 1u;
    [[nodiscard]] static constexpr std::uint32_t handle_slot(MeshHandle h) noexcept { return h & kSlotMask; }
    [[nodiscard]] static constexpr std::uint32_t handle_generation(MeshHandle h) noexcept { return h >> kSlotBits; }
    [[nodiscard]] static constexpr MeshHandle make_handle(std::uint32_t slot, std::uint32_t gen) noexcept { return (slot & kSlotMask) | ((gen & kGenMask) << kSlotBits); }
    explicit MeshStore(rhi::Device& device);
    ~MeshStore();
    void share(std::shared_ptr<GeometryPool> pool);  // the pool of Renderer::share_content, while the store holds no mesh yet
    // Uploads a mesh blob (every LOD) under a key; returns the mesh's handle (0 = none).
    [[nodiscard]] std::uint32_t add(std::string_view key, const assets::MeshBlob& blob);
    // A blob's levels interleaved into GPU vertices on any thread, then uploaded as they are (streamed assets: the job prepares).
    struct PreparedChain {
        std::string source;
        std::vector<float> fractions;
        schema::Vec3 lo{}, hi{};
    private:
        friend class MeshStore;
        schema::Vec3 first_lo{}, first_hi{};
    };
    struct PreparedLod {
        std::vector<GpuVertex> vertices;
        std::vector<GpuUv23> uv23;
        std::vector<std::uint32_t> indices;
        float screen_fraction = 1;
        schema::Vec3 bounds_min{}, bounds_max{};
        std::uint32_t level = 0xFFFFFFFFu;  // unnumbered levels append
        std::shared_ptr<const PreparedChain> chain;
    };
    [[nodiscard]] static std::vector<PreparedLod> prepare(const assets::MeshBlob& blob, std::size_t first = 0, std::string_view source = {});  // the levels from `first` on
    [[nodiscard]] static std::uint64_t upload_bytes(std::span<const PreparedLod> lods) noexcept;
    [[nodiscard]] std::uint32_t add_prepared(std::string_view key, std::span<const PreparedLod> lods);
    // On any thread: blocks reserved, bytes written or sent with `batch`, CPU copy and bounds made. Invalid on bad content, no room or device loss.
    [[nodiscard]] LoadedMesh load(LoadUploads::Batch& batch, std::span<const PreparedLod> lods, LoadUploads::Wait wait = LoadUploads::Wait::Yes) const;
    // The frame's thread takes it, once its ticket is Done (else 0, and `m` stays the caller's): the mesh that has the key already, or this one.
    [[nodiscard]] MeshHandle hand_over(std::string_view key, LoadedMesh&& m);
    [[nodiscard]] bool hand_over_levels(MeshHandle index, LoadedMesh&& m);  // as add_levels; false leaves `m` with the caller
    void give_up(LoadedMesh&& m) const;                                     // on any thread: a load nobody wants any more
    void drop(rhi::BufferHandle buffer, const LoadUploads::Ticket& ticket) const;  // on any thread: a buffer beside a load, once its copy ended
    bool add_levels(std::uint32_t index, std::span<const PreparedLod> levels);  // one publication, retaining the handle and whole bounds
    // A renderer draws all its parts at the level of the first: that one's switch where the last of them allows it, in the first one's size.
    void join_levels(std::span<const std::uint32_t> parts);
    [[nodiscard]] std::uint32_t add_primitive(std::string_view key, const assets::MeshPrimitive& primitive);  // LOD 0 only
    // a runtime mesh's second vertex stream (splat weights or UV2/UV3), shared by every level, not owned
    void set_runtime_extra(std::uint32_t index, rhi::BufferHandle extra, std::uint32_t stride, ExtraStreamKind kind = ExtraStreamKind::Custom);
    void set_runtime_shadow(std::uint32_t index, rhi::BufferHandle shadow);  // caller-owned, like the extra stream
    // The vertex layouts of packed runtime meshes, one id per distinct layout (never 0).
    [[nodiscard]] std::uint32_t add_layout(const GpuVertexLayout& layout);
    // Maps a stable layout hash (0 = standard 64-byte GpuVertex) to its registered MeshStore layout id; 0xFFFFFFFF if unknown.
    [[nodiscard]] std::uint32_t resolve_layout_hash(std::uint64_t hash) const noexcept;
    [[nodiscard]] std::uint32_t layout_count() const noexcept { return static_cast<std::uint32_t>(layouts_.size()); }
    [[nodiscard]] const GpuVertexLayout* layout(std::uint32_t id) const noexcept JAGE_LIFETIMEBOUND { return id > 0 && id <= layouts_.size() ? &layouts_[id - 1] : nullptr; }
    void set_runtime_layout(std::uint32_t index, std::uint32_t layout);
    void set_runtime_bounds(std::uint32_t index, const schema::Vec3& lo, const schema::Vec3& hi);
    void set_runtime_pose(std::uint32_t index, std::uint64_t pose);  // another digest than the last one's: a shadow kept of the mesh is drawn anew
    void set_geometry(std::uint32_t index, std::shared_ptr<const MeshGeometry> geometry);  // a runtime mesh's CPU copy for the clipmap
    // The entries whose bounds, geometry or pose alone changed since the last take, each once: what is made from them follows them, not every instance.
    [[nodiscard]] std::vector<MeshHandle> take_moved();
    // The watched entries whose levels, their fractions, index counts or layout changed, or that were released, since the last take, each once.
    void watch(MeshHandle handle) { if (Slot* const s = live_slot(handle)) s->watched = true; }
    [[nodiscard]] std::vector<MeshHandle> take_changed();
    // LOD 0 from ready vertices; `extra` is a second stream of `extra_stride` bytes per vertex (empty: zeros)
    [[nodiscard]] std::uint32_t add_vertices(std::string_view key, std::span<const GpuVertex> vertices, std::span<const std::uint32_t> indices, std::span<const std::uint8_t> extra = {}, std::uint32_t extra_stride = 0);
    // A runtime submesh at `index` (0: a new entry under `key`), its vertex buffer shared and released by the caller; returns the index.
    [[nodiscard]] std::uint32_t set_runtime(std::uint32_t index, std::string_view key, rhi::BufferHandle vertices, std::uint32_t vertex_count, std::span<const std::uint32_t> indices, const schema::Vec3& lo, const schema::Vec3& hi);
    // The same with LODs: each an index range and the screen fraction below which it draws (the first one's is unused).
    struct RuntimeLod { std::span<const std::uint32_t> indices; float screen_fraction = 1; };
    [[nodiscard]] std::uint32_t set_runtime(std::uint32_t index, std::string_view key, rhi::BufferHandle vertices, std::uint32_t vertex_count, std::span<const RuntimeLod> lods, const schema::Vec3& lo, const schema::Vec3& hi);
    // An entry whose vertex and index buffers the caller owns and writes (procedural draws: VFX), from byte offsets in them; 0 makes a new one.
    [[nodiscard]] std::uint32_t set_procedural(std::uint32_t index, std::string_view key, rhi::BufferHandle vertices, std::uint32_t vertex_count, rhi::BufferHandle indices, std::uint32_t index_count,
                                               std::uint64_t vertex_offset = 0, std::uint64_t index_offset = 0, rhi::IndexType index_type = rhi::IndexType::UInt32);
    [[nodiscard]] rhi::BufferHandle upload_vertices(std::span<const GpuVertex> vertices);
    [[nodiscard]] rhi::BufferHandle upload_stream(std::span<const std::uint8_t> bytes);  // a second vertex stream, caller-owned
    void set_runtime_vertices(std::uint32_t index, rhi::BufferHandle vertices, std::uint32_t vertex_count, const schema::Vec3& lo, const schema::Vec3& hi);  // keeps the index buffer
    void release(MeshHandle handle);  // destroys an entry's buffers and forgets its key; its handles name nothing, its slot goes to the next mesh
    bool remove(std::string_view key);  // releases the key's entry and forgets the key: a later add uploads anew
    void drop_payloads();  // every entry's own buffers and CPU copy go at once, its levels' counts stay: after the last frame of a census run
    [[nodiscard]] std::size_t live_count() const noexcept { return live_count_; }  // meshes held
    [[nodiscard]] std::size_t free_count() const noexcept { return free_.size(); }  // freed slots the next meshes take
    [[nodiscard]] std::size_t retired_count() const noexcept { return retired_; }  // slots whose generations ran out: never taken again
    [[nodiscard]] std::uint64_t stale_lookups() const noexcept { return stale_lookups_.load(std::memory_order_relaxed); }  // lookups a freed mesh's handle got nothing for
    [[nodiscard]] std::uint32_t max_vertex_count() const noexcept;  // the largest LOD's vertex count (the zero stream's size)
    [[nodiscard]] MeshHandle find(std::string_view key) const noexcept;
    [[nodiscard]] std::string_view key_of(MeshHandle handle) const noexcept JAGE_LIFETIMEBOUND {
        return mesh(handle) ? std::string_view(slots_[handle_slot(handle) - 1].key) : std::string_view{};
    }
    [[nodiscard]] const GpuMesh* mesh(MeshHandle handle) const noexcept JAGE_LIFETIMEBOUND {
        if (handle == 0) return nullptr;
        const std::uint32_t slot = handle_slot(handle);
        if (slot != 0 && slot <= slots_.size() && slots_[slot - 1].live && slots_[slot - 1].generation == handle_generation(handle)) return &slots_[slot - 1].mesh;
        stale_lookups_.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    template <class Fn>
    void for_each_live(Fn&& fn) const { for (const Slot& s : slots_) if (s.live) fn(s.mesh); }
    // A level's positions and triangles on the CPU: at once where its buffers are mapped, else from a copy the GPU makes, Pending until a later
    // call finds it done (`whole`: this call waits for it).
    enum class LodRead : std::uint8_t { None, Pending, Ready };
    [[nodiscard]] LodRead read_lod_triangles(MeshHandle mesh_index, std::uint32_t lod_index, std::vector<float>& positions, std::vector<std::uint32_t>& indices, bool whole = false);
    [[nodiscard]] std::size_t count() const noexcept { return slots_.size(); }  // slots: live, free and retired
    [[nodiscard]] std::uint64_t serial() const noexcept { return serial_; }  // changes with an entry's levels or bounds
    [[nodiscard]] static std::vector<GpuVertex> interleave(const assets::MeshPrimitive& p);
    [[nodiscard]] static std::vector<GpuUv23> interleave_uv23(const assets::MeshPrimitive& p);
    // The geometry pool (manual 15, "Geometry pool"): pages holding the vertices and indices of the levels the store uploads.
    [[nodiscard]] std::vector<rhi::BufferHandle> pages() const;
    [[nodiscard]] rhi::BufferHandle page(std::uint32_t index) const noexcept;  // the recording's, without a lock
    [[nodiscard]] std::uint64_t pool_bytes() const noexcept;       // the pages' size
    [[nodiscard]] std::uint64_t pool_used() const noexcept;        // bytes the live levels hold
    void pool_collect();  // once a frame: freed blocks back after the frames in flight, empty pages past the first of each index type released
    static constexpr std::uint64_t kPageBytes = 256ull << 20, kFirstPageBytes = 4ull << 20;
    static constexpr std::uint32_t kMaxUInt16Vertices = 65535u;
private:
    void release_lod(GpuLod& g);
    static bool prepare_levels(std::string_view key, GpuMesh& mesh, std::span<const PreparedLod> lods, PartialLevels& table);
    static bool valid_level(std::string_view key, const PreparedLod& lod, const GpuLod& counts, const PartialLevels* partial);
    static bool same_box(const PartialLevels& table, const PreparedChain& chain);
    bool place_levels(std::string_view key, std::span<const PreparedLod> levels, const PartialLevels* partial, std::vector<GpuLod>& placed);
    void place_lod(GpuLod& g, const PreparedLod& lod, std::vector<std::uint16_t>& u16_scratch);
    [[nodiscard]] bool publish(LoadedMesh& m);
    [[nodiscard]] MeshHandle keep(std::string_view key, GpuMesh&& m);
    rhi::Device& device_;
    std::shared_ptr<GeometryPool> pool_;
    struct Slot { GpuMesh mesh; std::string key; std::uint32_t generation = 0; bool live = false, moved = false, watched = false, changed = false; };  // generation above kGenMask: retired; moved: in moved_, changed: in changed_
    void note_moved(MeshHandle handle, Slot& slot) { if (!slot.moved) { slot.moved = true; moved_.push_back(handle); } }
    void note_changed(MeshHandle handle, Slot& slot) { if (slot.watched && !slot.changed) { slot.changed = true; changed_.push_back(handle); } }
    void set_bounds(MeshHandle handle, Slot& slot, const schema::Vec3& lo, const schema::Vec3& hi);
    [[nodiscard]] Slot* live_slot(MeshHandle handle) noexcept;
    [[nodiscard]] MeshHandle allocate_slot(std::string_view key, GpuMesh&& mesh);  // 0 and the mesh's levels released when no slot is left
    std::vector<Slot> slots_;
    std::vector<std::uint32_t> free_;
    std::size_t live_count_ = 0, retired_ = 0;
    bool full_told_ = false;
    mutable std::atomic<std::uint64_t> stale_lookups_{0};
    std::vector<GpuVertexLayout> layouts_;
    std::map<std::string, MeshHandle, std::less<>> by_key_;
    friend class HeadReads;
    [[nodiscard]] LoadedMesh load_named(std::string_view key, LoadUploads::Batch& batch, std::span<const PreparedLod> lods, LoadUploads::Wait wait) const;
    friend class Renderer;
    std::uint64_t serial_ = 0;
    std::vector<MeshHandle> moved_, changed_;
    struct LevelJoin {
        std::vector<MeshHandle> parts;
        std::vector<float> fractions;
    };
    std::map<MeshHandle, LevelJoin> joins_;
    std::map<MeshHandle, std::set<MeshHandle>> joined_by_;
    void refresh_join(MeshHandle first);
    void refresh_users(MeshHandle part);  // every join it is a part of
    void leave_join(MeshHandle first);
    template<class Levels>
    bool plan_levels(MeshHandle index, const Slot& slot, const Levels& levels, PartialLevels& table, std::vector<std::uint32_t>& positions) const;
    void finish_levels(MeshHandle index, GpuMesh& mesh, PartialLevels&& table);
    struct LodCopy { MeshHandle mesh = 0; std::uint32_t lod = 0; rhi::BufferHandle readback; std::uint64_t submit = 0; rhi::ReadbackTicket ticket; };
    std::vector<LodCopy> lod_copies_;  // read_lod_triangles: on their way
};

// A mesh a loader thread made (MeshStore::load): its bytes are in the pool or on their way, no store and no frame knows it.
struct LoadedMesh {
    struct Level {
        std::uint32_t level;
        float screen_fraction;
        std::shared_ptr<const MeshStore::PreparedChain> chain;
    };
    GpuMesh mesh;
    std::vector<Level> levels;  // original numbers and thresholds, before the resident table closes gaps
    std::vector<PoolBlock> blocks;      // one a level; invalid: a shared block or buffers of its own
    std::vector<PoolContent> contents;  // one a level
    LoadUploads::Ticket ticket;         // of all its copies
    [[nodiscard]] bool valid() const noexcept { return !mesh.lods.empty(); }
};

// The material samplers' rule, from RenderSettings (anisotropic_filtering, material_samplers_*).
struct MaterialSamplerRule {
    assets::AnisotropicFiltering filtering = assets::AnisotropicFiltering::Enable;
    bool mip0 = false;
    bool lod_bias = true;
    bool operator==(const MaterialSamplerRule&) const = default;
};

// A texture's mean linear colour (assets::texture_mean): the cooker's for a derivation, else its top image's (a container without one: its
// top level decoded at bind); white and unknown where neither exists (a texture drawn on the GPU, a cube without one).
struct TextureMean {
    float rgba[4] = {1, 1, 1, 1};
    bool known = false;
    float height_span = 1;  // of an array's layer: its blue channel's span (assets::channel_span)
};

class TextureStore {
public:
    explicit TextureStore(rhi::Device& device);
    ~TextureStore();
    // From now on an uploaded texture of kSharedFrom bytes and more exists once for all stores that share (Renderer::share_content); a store that
    // writes into one, or changes its mip limit, gets its own. What the store holds already stays its own.
    void share(std::shared_ptr<SharedContent> shared);
    static constexpr std::uint64_t kSharedFrom = 16u << 10;
    // remove() ends the texture-draw pairs that read the texture: their windows go back to the registry
    void set_window_registry(std::shared_ptr<WindowRegistry> registry) noexcept { window_registry_ = std::move(registry); }
    // Uploads RGBA8 pixels (one mip); returns the bindless index (0 = none, the white texture).
    [[nodiscard]] std::uint32_t add_rgba8(std::string_view key, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> rgba, bool srgb, rhi::BindlessResidency residency = rhi::BindlessResidency::Window);
    // A derivation's container: every mip (BC6H decoded to RGBA32F); cubes take each face's mip 0 (add_cube).
    [[nodiscard]] std::uint32_t add_blob(std::string_view key, const assets::TextureBlob& blob);
    using Bytes = std::span<const std::uint8_t>;
    // What a texture was made from, for the store's counters.
    struct TextureOrigin {
        bool derived = false, native = false;  // a derivation; in its own format
        rhi::Format unfiltered = rhi::Format::Unknown;             // the 16-bit format the device does not filter
        std::uint64_t source_bytes = 0, decoded_bytes = 0;         // a derivation's levels, and the texels decoded of the kept ones
        rhi::Format decoded_from = rhi::Format::Unknown;           // an array's layers the device lacks the format of, all_bytes as decoded
        std::uint64_t all_bytes = 0;
        bool packed = false;
    };
    // The levels of a texture as the device takes them, each layer's (a cube's face's) in turn, the mip limit's choice made: views into the source or `made`.
    struct TextureLevels {
        rhi::TextureDesc full;                          // of the whole chain
        std::uint32_t skip = 0;                         // the levels the limit leaves out
        rhi::Format spilled_as = rhi::Format::Unknown;  // these levels' block format where the kept ones are decoded
        std::vector<Bytes> levels;
        std::vector<std::vector<std::uint8_t>> made;
        std::vector<TextureMean> means;                 // of each layer, a cube's of all its faces
        TextureOrigin origin;
    };
    // On any thread; false for a source that does not decode or whose levels are no chain.
    [[nodiscard]] bool levels_of(const assets::TextureBlob& blob, TextureLevels& out) const;
    [[nodiscard]] bool levels_of(std::span<const assets::Image> mips, TextureLevels& out) const;
    // Unread: nobody asks for the array's means, so no layer is decoded for one its container lacks.
    enum class LayerMeans : std::uint8_t { Kept, Unread };
    [[nodiscard]] bool levels_of(std::span<const assets::TextureBlob> layers, std::uint32_t mip_limit, TextureLevels& out, LayerMeans means = LayerMeans::Kept) const;  // add_encoded_array's
    [[nodiscard]] bool levels_of(const std::array<assets::Image, 6>& faces, TextureLevels& out) const;                            // add_cube's
    [[nodiscard]] bool levels_of(const assets::Image& image, bool half, TextureLevels& out) const;                                // add_image's
    [[nodiscard]] bool levels_of(const assets::TextureFile& file, TextureLevels& out) const;
    std::uint32_t add_packed(std::string_view key, const assets::TextureFile& file, rhi::BindlessResidency residency = rhi::BindlessResidency::Window);
    // A texture a loader's thread made, its copies in that loader's batch or submitted: no frame and no key knows it.
    struct LoadedTexture {
        rhi::TextureDesc full;
        std::uint32_t skip = 0;
        rhi::Format spilled_as = rhi::Format::Unknown;
        rhi::TextureHandle texture;     // none where another renderer of the device holds the content: the hand-over takes that one
        LoadUploads::Ticket ticket;     // of its copies
        std::uint64_t content = 0, kept_bytes = 0;
        std::shared_ptr<const assets::TextureHead> source;
        std::vector<std::uint64_t> level_bytes;
        std::vector<std::vector<std::uint8_t>> left_out;
        std::vector<TextureMean> means;
        TextureOrigin origin;
        [[nodiscard]] bool valid() const noexcept { return kept_bytes != 0; }
    };
    // On any thread: the texture made and its copies recorded into `batch`; `own`: never another renderer's. Invalid: no room or no device.
    [[nodiscard]] LoadedTexture load(LoadUploads::Batch& batch, const TextureLevels& from, LoadUploads::Wait wait = LoadUploads::Wait::Yes, bool own = false) const;
    // Whether hand_over takes it: not one made for another mip limit, or whose content another renderer held and let go; it is loaded again.
    [[nodiscard]] bool takes(const LoadedTexture& t) const;
    // The frame's thread takes it under `key`, its ticket Done and named with LoadUploads::order_frame; 0 and `t` stays the caller's where it does not.
    std::uint32_t hand_over(std::string_view key, LoadedTexture&& t);
    // The next add under `key` takes this texture in place of the texels it is given, unless the store has the key; withdraw_offers gives back the rest.
    void offer(std::string_view key, LoadedTexture&& t) { offered_.emplace_back(key, std::exchange(t, {})); }
    [[nodiscard]] std::uint32_t find_offered(std::string_view key);  // find, or the texture offered for the key, which the store takes with this call
    void withdraw_offers();
    void end_hand_over();                       // after a step's last hand_over: what it took is readable from the next graphics submit on
    void give_up(LoadedTexture&& t) const;      // on any thread: it goes once its copies ended
    // A 2D texture from a mip chain (assets::build_mips): RGBA8 as RGBA8, RGBA16 as narrowest 16-bit UNORM (fallback RGBA16Float), RGBA32F as RGBA32Float.
    [[nodiscard]] std::uint32_t add_streamed_mips(std::string_view key, std::span<const assets::Image> mips);
    [[nodiscard]] std::uint32_t add_mips(std::string_view key, std::span<const assets::Image> mips, rhi::BindlessResidency residency = rhi::BindlessResidency::Window);
    [[nodiscard]] std::uint32_t mip_count(std::string_view key) const noexcept;  // the levels uploaded under a key, 0 when unknown
    // An image of any intermediate format: RGBA8 as RGBA8, RGBA16 and RGBA32F as RGBA32F (HDR skies); one mip.
    [[nodiscard]] std::uint32_t add_image(std::string_view key, const assets::Image& image, bool half = false, rhi::BindlessResidency residency = rhi::BindlessResidency::Window);  // half: RGBA16Float, filterable everywhere
    // A cube texture from six faces (+X, -X, +Y, -Y, +Z, -Z, assets::cube_faces): RGBA8 when all are RGBA8, else RGBA32F.
    [[nodiscard]] std::uint32_t add_cube(std::string_view key, const std::array<assets::Image, 6>& faces, rhi::BindlessResidency residency = rhi::BindlessResidency::Window);
    // A 2D texture array of layers with a full mip chain (RGBA8, narrowest 16-bit UNORM for 16-bit linear layers with RGBA16Float fallback, or RGBA16Float for float layers).
    [[nodiscard]] std::uint32_t add_array(std::string_view key, std::span<const assets::Image> layers, bool srgb, std::span<const assets::MipSettings> settings = {}, assets::TextureRole role = assets::TextureRole::Color, rhi::BindlessResidency residency = rhi::BindlessResidency::Window);
    // Canonical uncompressed array format add_array picks for `layers`, `srgb` and `role`.
    [[nodiscard]] static rhi::Format array_format_for(std::span<const assets::Image> layers, bool srgb, assets::TextureRole role = assets::TextureRole::Color) noexcept;
    // One slice's uncompressed mip chain, byte-for-byte add_array's; `cause` Derivation only for a cache derivation (it notes work).
    [[nodiscard]] static assets::TextureBlob build_array_slice_blob(const assets::Image& layer, std::uint32_t array_w, std::uint32_t array_h, rhi::Format array_format, const assets::MipSettings& settings, assets::TextureRole role, assets::MipBuildCause cause);
    // A 2D texture array from encoded layers of one format, size and mip count (impostor atlases and derived terrain arrays);
    // a format the device does not sample decodes to RGBA8 with a warning naming the textures and bytes decoded so far (decoded_textures).
    [[nodiscard]] std::uint32_t add_encoded_array(std::string_view key, std::span<const assets::TextureBlob> layers, LayerMeans means = LayerMeans::Kept);
    // add_encoded_array in two steps: the levels laid out in an upload buffer of their own, on any thread, for the limit mip_limit() gave the
    // frame thread; then the frame thread's texture and its copies. Null: the layers make no array.
    struct StagedArray;
    [[nodiscard]] std::shared_ptr<StagedArray> stage_encoded_array(std::span<const assets::TextureBlob> layers, std::uint32_t mip_limit, LayerMeans means = LayerMeans::Kept) const;
    [[nodiscard]] std::uint32_t add_encoded_array(std::string_view key, StagedArray& staged);
    // On any thread: its texture and the recorded copies too, so the frame thread's step submits them. A failure leaves both to that step.
    void record_staged_array(StagedArray& staged) const;
    // The frame thread of a device whose textures and lists belong to it, a call a frame until true: the texture, then about `bytes` of its
    // copies a call. add_encoded_array makes what is missing.
    [[nodiscard]] bool step_staged_array(StagedArray& staged, std::uint64_t bytes);
    struct Decoded { std::uint32_t textures = 0; std::uint64_t bytes = 0; };
    [[nodiscard]] Decoded decoded_textures() const noexcept { return decoded_; }
    // Every texture decoded to RGBA8 on the CPU, derivations and encoded arrays (sprite pages among them), and the bytes held of them.
    [[nodiscard]] Decoded decoded_held() const noexcept;
    // A 3D texture from RGBA8 texels, x fastest, then y, then the slices, one mip.
    [[nodiscard]] std::uint32_t add_volume(std::string_view key, std::uint32_t width, std::uint32_t height, std::uint32_t depth, std::span<const std::uint8_t> rgba, bool srgb, rhi::BindlessResidency residency = rhi::BindlessResidency::Window);
    // The renderer clears the new target. A change of size or device format replaces it.
    [[nodiscard]] std::uint32_t add_render_texture(std::string_view key, std::uint32_t width, std::uint32_t height, TextureFormat format = TextureFormat::RGBAFloat);
    // Keeps aliases and sampler settings when a premultiplied target takes the place of the texture.
    [[nodiscard]] std::uint32_t replace_with_render_target(std::string_view key, rhi::TextureHandle target, const rhi::TextureDesc& desc, std::vector<std::string>* aliases_out = nullptr);
    // A texture compute passes write: RGBA32Float, storage and sampled, in the Common state; 0 when the device writes no such texture.
    [[nodiscard]] std::uint32_t add_storage_texture(std::string_view key, std::uint32_t width, std::uint32_t height);
    bool remove(std::string_view key);  // destroys the texture (deferred) with its aliases and staged upload
    // The texture of `key` stays alive under `aside` alone, its index unchanged, and `key` is free for another; returns the aliases it had.
    std::vector<std::string> set_aside(std::string_view key, std::string_view aside);
    // While set, every key looked up goes to `read` and every key added to both (what a material's binding reads); nullptr stops.
    struct TouchLog { std::vector<std::string> read, added; };
    void set_touch_log(TouchLog* log) noexcept { touch_log_ = log; }
    // A tool's texture read in the place of what the keys of these names file (manual 15, "Tool textures"): find, size, format, mip_count, premultiplied
    // and texture answer with it, while what the store holds under the keys loads, streams and changes as before. A name covers the keys up to their `#`.
    struct StandIn { std::vector<std::string> names; rhi::TextureHandle texture; };
    [[nodiscard]] std::vector<std::string> set_stand_ins(std::span<const StandIn> now);  // all of them, the later over the earlier; returns the keys that read another texture now
    [[nodiscard]] std::vector<std::string> take_covered();  // the keys filed since under a stand-in
    [[nodiscard]] bool covers(std::string_view key) const noexcept { return cover(key) != nullptr; }
    [[nodiscard]] std::uint64_t stand_in_bytes() const noexcept;
    bool add_alias(std::string_view alias, std::string_view key);  // `alias` finds the texture of `key` until `key` is removed
    // Staged uploads (runtime textures): a new texture or every mip of an existing one of the same format and sizes, copied by record_uploads.
    [[nodiscard]] std::uint32_t add_staged(std::string_view key, std::span<const assets::Image> mips);
    [[nodiscard]] rhi::Format staged_format(const assets::Image& top) const noexcept;  // actual GPU format add_staged creates on this device
    [[nodiscard]] std::uint64_t upload_bytes_for(std::span<const assets::Image> mips) const noexcept;  // staged bytes for the format this device creates
    [[nodiscard]] static std::uint64_t upload_bytes(std::span<const assets::Image> mips, rhi::Format format) noexcept;
    [[nodiscard]] static std::uint64_t upload_bytes(std::span<const assets::Image> mips) noexcept;  // the texels a staged chain copies
    bool update(std::string_view key, std::span<const assets::Image> mips);  // false when the key, format or sizes do not match
    [[nodiscard]] rhi::Format runtime_format(TextureFormat format, bool linear, bool target) const noexcept;
    // A 2D texture filled from a tile, with no texels from the caller.
    [[nodiscard]] std::uint32_t add_filled(std::string_view key, std::uint32_t width, std::uint32_t height, std::uint32_t mips, rhi::Format format, std::array<std::uint8_t, 4> fill);
    // A block of a one-level texture from rows `row_bytes` apart, copied once into staging.
    bool update_region(std::string_view key, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height, const std::uint8_t* rows, std::size_t row_bytes, TextureFormat source);
    // What update_region and add_filled did: blocks staged, the bytes copied from callers, textures filled, the buffers held and their bytes.
    struct RegionStats { std::uint64_t uploads = 0, copied_bytes = 0, filled = 0, buffers = 0, buffer_bytes = 0; };
    [[nodiscard]] RegionStats region_stats() const noexcept { return region_stats_; }
    // Every texel of a texture add_filled made becomes `fill` again from the tile; what was staged for it is dropped.
    bool fill(std::string_view key, std::array<std::uint8_t, 4> fill);
    // update_region computes no mean: its caller hands in the one of the texels the texture now holds.
    void set_mean(std::string_view key, const TextureMean& mean);
    [[nodiscard]] bool has_staged() const noexcept { return !staged_.empty() || !staged_regions_.empty() || unrecorded_ != 0; }
    // Records the staged copies with their barriers (ending shader readable); the staging buffers go to `staging` for a deferred destroy.
    void record_uploads(rhi::CommandList& list, std::vector<rhi::BufferHandle>& staging);
    [[nodiscard]] rhi::TextureHandle texture(std::string_view key) const noexcept;
    [[nodiscard]] bool texture_type(std::string_view key, rhi::TextureType& out) const noexcept;
    [[nodiscard]] std::uint32_t find(std::string_view key) const noexcept;
    // find_material_texture for any thread, as the store stands after its owner's last change.
    [[nodiscard]] bool holds(const std::string& reference, int min_channels, std::string& store_key) const;
    // The texture reads of every loader that fills this store (src/texture_reads.hpp).
    [[nodiscard]] TextureReads& reads() const noexcept JAGE_LIFETIMEBOUND { return *reads_; }
    [[nodiscard]] std::string_view key_of(std::uint32_t index) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::array<std::uint32_t, 2> size(std::string_view key) const noexcept;  // width and height of mip 0, 0 when unknown
    [[nodiscard]] rhi::Format format(std::string_view key) const noexcept;  // GPU format of `key` or its alias, Unknown when absent
    [[nodiscard]] rhi::Format own_format(std::string_view key) const noexcept;  // of what the store holds, whatever a tool shows in its place
    [[nodiscard]] bool premultiplied(std::string_view key) const noexcept;  // the texture of `key` or of its alias holds premultiplied alpha
    [[nodiscard]] std::uint32_t white() const noexcept { return white_; }  // bindless index 0: the device's white texture, what a record's texture field 0 reads
    // The mean of a bound texture by bindless index, one a slice of an array; index 0 (no map) is white and known.
    [[nodiscard]] std::uint64_t mean_revision() const noexcept { return mean_revision_; }
    [[nodiscard]] TextureMean mean(std::uint32_t index, std::uint32_t slice = 0) const noexcept;
    [[nodiscard]] std::uint32_t fallback_flat_normal();  // non-zero global 1x1 linear (128,128,255,255) for a resolved normal map that failed to load
    [[nodiscard]] std::uint32_t fallback_white();        // non-zero global 1x1 linear (255,255,255,255) for a resolved occlusion/metallic map that failed to load
    [[nodiscard]] std::uint32_t fallback_mid_grey();     // non-zero global 1x1 linear (128,128,128,255) for a resolved parallax or detail albedo map that failed to load
    [[nodiscard]] std::uint32_t fallback_white_array();  // non-zero global 1x1x1 white array for unset or mismatched array slots
    [[nodiscard]] std::uint32_t fallback_white_cube();   // non-zero global 1x1 white cube for unset or mismatched cube slots
    [[nodiscard]] std::uint32_t fallback_white_volume(); // non-zero global 1x1x1 white 3D volume for unset or mismatched 3D slots
    [[nodiscard]] std::uint32_t sampler() const noexcept { return sampler_index_; }  // the engine's own: trilinear, repeat
    [[nodiscard]] std::uint32_t clamp_sampler() const noexcept { return clamp_sampler_index_; }  // trilinear, clamp to edge
    // The sampler object behind a bindless sampler index this store made; invalid for any other index.
    [[nodiscard]] rhi::SamplerHandle sampler_handle(std::uint32_t index) const noexcept;
    // A sampler by the import settings' numbers: filter (0 linear, 1 point, 2 trilinear) and wrap (0 repeat, 1 clamp, 2 mirror, 3 mirror once).
    [[nodiscard]] std::uint32_t sampler(std::uint32_t filter, std::uint32_t wrap);
    // An import setting's sampler state as a bindless sampler index (manual chapter 15, "Texture samplers").
    [[nodiscard]] std::uint32_t material_sampler(const assets::SamplerSettings& settings, std::string_view texture = {});
    // The sampler state a texture key was loaded with; a key never set has the import defaults.
    void set_sampler_settings(std::string_view key, const assets::SamplerSettings& settings) { texture_samplers_[std::string(key)] = settings; }
    [[nodiscard]] bool has_sampler_settings(std::string_view key) const noexcept { return texture_samplers_.contains(key); }
    [[nodiscard]] assets::SamplerSettings sampler_settings(std::string_view key) const { const auto it = texture_samplers_.find(key); return it == texture_samplers_.end() ? assets::SamplerSettings{} : it->second; }
    // Rebuilds the sampler cache for the states in `in_use`; returns (old, new) pairs for MaterialStore::remap_samplers.
    [[nodiscard]] std::vector<std::array<std::uint32_t, 2>> set_sampler_rule(const MaterialSamplerRule& rule, std::span<const std::uint32_t> in_use);
    [[nodiscard]] std::vector<std::array<std::uint32_t, 2>> set_anisotropic_filtering(assets::AnisotropicFiltering mode, std::span<const std::uint32_t> in_use) { MaterialSamplerRule r = rule_; r.filtering = mode; return set_sampler_rule(r, in_use); }
    [[nodiscard]] assets::AnisotropicFiltering anisotropic_filtering() const noexcept { return rule_.filtering; }
    [[nodiscard]] const MaterialSamplerRule& sampler_rule() const noexcept JAGE_LIFETIMEBOUND { return rule_; }
    [[nodiscard]] std::size_t material_sampler_count() const noexcept { return material_samplers_.size(); }  // states in the cache (refused ones included)
    [[nodiscard]] std::uint64_t refused_samplers() const noexcept { return refused_; }  // states the device refused, since the store was made
    [[nodiscard]] std::size_t count() const noexcept { return textures_.size(); }
    [[nodiscard]] std::size_t view_count() const noexcept { return key_by_index_.size(); }  // bindless views with a key
    // Top mips a chain bound from now on leaves out (the texture mip limit); bound chains follow through stage_mip_limit.
    void set_mip_limit(std::uint32_t levels) noexcept { mip_limit_ = levels; }
    [[nodiscard]] std::uint32_t mip_limit() const noexcept { return mip_limit_; }
    // The shader census draws for keys, not pictures: chains bound from now on hold their coarsest levels alone, whatever the limit, and keep none on disk.
    void set_coarsest_only(bool on) noexcept { coarsest_only_ = on; }
    // A running game's limit (manual 15, "The mip limit in a running game"): each bound chain gets a texture at `levels`.
    void stage_mip_limit(std::uint32_t levels);
    void attach_head(const std::string& key, assets::TextureHead head);
    [[nodiscard]] bool head_whole(const std::string& key) const;
    void want_head_detail(std::span<const std::pair<std::string, std::string>> uses, double height, bool near_view, bool together);
    std::uint64_t load_details(LoaderThreads& loaders, std::int64_t until = std::numeric_limits<std::int64_t>::max());
    [[nodiscard]] std::size_t loading_details() const;
    [[nodiscard]] bool head_pending(const std::string& key) const;
    void wait_mip_writes();  // drain cold-load writes outside the frame loop
    struct MipDemand {
        std::uint32_t index, pixels;
        std::uint8_t priority = 255;  // 255 visible, 1..254 guard band from far to near, 0 outside
        std::uint32_t cutout = 0;     // the texture whose alpha cuts this one out: held no coarser than this one; 0: none
    };
    [[nodiscard]] bool streaming_upload() const noexcept { return stream_pending_ && unrecorded_ != 0; }
    [[nodiscard]] bool only_streaming_upload() const noexcept {
        return streaming_upload() && staged_.empty() && staged_regions_.empty() && fresh_.empty();
    }
    struct MipView {
        std::uint64_t camera;
        std::span<const MipDemand> demands;
        std::uint64_t budget_bytes;
        std::uint32_t keep_frames;
    };
    struct StreamingStats {
        std::uint64_t resident_bytes = 0, full_bytes = 0, minimum_bytes = 0, budget_bytes = 0, transfer_bytes = 0;
        std::uint32_t chains = 0, pending = 0, rebound = 0, visible_changes = 0;
        std::int64_t preparation_ns = 0, creation_job_ns = 0;
        std::uint64_t reserved_bytes = 0;  // whole replacements, including cancelled copies still in flight
    };
    void stream_mips(std::span<const MipDemand> demands, std::uint64_t budget_bytes, std::uint32_t keep_frames);
    void stream_views(std::span<const MipView> views);
    void mip_deadline(std::int64_t until) noexcept { mip_until_ = until; }
    [[nodiscard]] StreamingStats streaming_stats() const noexcept { return stream_stats_; }
    [[nodiscard]] bool streaming_active() const noexcept { return streaming_ || restoring_ || stream_pending_; }
    void unstage_mip_limit(std::uint32_t committed_limit);  // cancels a staged limit, discarding every chain's next texture and restoring mip_limit_
    [[nodiscard]] std::uint32_t staged_mip_chains() const noexcept;  // chains holding a staged next texture or in-flight level read
    [[nodiscard]] bool mip_limit_read();   // the staged chains' left-out levels are read and their textures made
    [[nodiscard]] bool mip_limit_ready();  // mip_limit_read, and every staged texture's copies have completed on the GPU
    void wait_mip_limit();  // waits for the level reads and the copies (a fixed-step run)
    std::uint32_t commit_mip_limit();      // rebinds every ready texture in place, the old ones freed after the frames in flight
    void uploads_submitted(std::uint64_t graphics_value, bool accepted = true);  // the value of the list record_uploads filled
    void tick();  // per frame: read-back levels go to their files on a job, its buffers go when it is done
    struct MipLimitStats { std::uint32_t chains = 0, staged = 0, rebound = 0; std::uint64_t spilled_bytes = 0, read_back_bytes = 0, reread_bytes = 0; };
    [[nodiscard]] MipLimitStats mip_limit_stats() const noexcept;
    [[nodiscard]] std::uint64_t image_bytes_of(std::string_view key) const;  // of the texture under `key` or its alias, 0 for what image_bytes() leaves out
    [[nodiscard]] std::uint64_t image_bytes() const noexcept { return image_bytes_; }  // level bytes of the 2D, array and cube textures bound from images; volumes, render and staged textures left out
    [[nodiscard]] std::vector<rhi::TextureBarrier> pending_barriers();  // CopyDest -> ShaderRead for new uploads, consumed once
    [[nodiscard]] bool has_pending_barriers() const noexcept { return !fresh_.empty(); }
    // Outcome of asking the project's derived-texture source for one texture reference (manual 10, "Textures at bind").
    enum class DerivedTextureStatus : std::uint8_t { Bound, NotPlanned, PackMissing, ByPathRefused, Failed };
    // A project's derivation by reference, role and colour space; `rgb`: a normal map read as x, y, z; `from_material`: true for material loaders.
    using DerivedSource = std::function<DerivedTextureStatus(const std::string& reference, assets::TextureRole role, bool srgb, bool rgb, bool from_material, assets::TextureBlob& out, std::string& error)>;
    void set_derived_source(DerivedSource source) { derived_source_ = std::move(source); }
    [[nodiscard]] const DerivedSource& derived_source() const noexcept JAGE_LIFETIMEBOUND { return derived_source_; }
    using TerrainArraySource = std::function<DerivedTextureStatus(std::string_view material_key, std::string_view array_kind, std::vector<assets::TextureBlob>& out, std::string& error)>;
    void set_terrain_array_source(TerrainArraySource source) { terrain_array_source_ = std::move(source); }
    [[nodiscard]] const TerrainArraySource& terrain_array_source() const noexcept JAGE_LIFETIMEBOUND { return terrain_array_source_; }
    [[nodiscard]] std::shared_ptr<void>& derived_plan_cache() noexcept JAGE_LIFETIMEBOUND { return derived_plan_cache_; }
    // A 2D derivation in its own format where the device samples it with whole blocks, else its levels decoded (add_blob).
    [[nodiscard]] std::uint32_t add_derived(std::string_view key, const assets::TextureBlob& blob, std::shared_ptr<const assets::TextureHead> source = {});
    struct DerivedStats {
        std::uint32_t bound = 0, native = 0, decoded = 0;  // derivations bound; of them in their own format, decoded to RGBA
        std::uint64_t decoded_bytes = 0;  // the RGBA8 bytes held of the derivations decoded on the CPU: the levels the mip limit keeps
        std::uint32_t cache_hits = 0, derived = 0, prederived = 0, failed = 0;  // read from the cache, derived at bind, derived on jobs before it, refused
        std::uint64_t bytes = 0;  // the bound derivations' level bytes
        std::uint64_t plan_calls = 0;  // calls to plan_derived_texture attributed to this store
        std::int64_t derive_ns = 0, read_ns = 0;  // wall time of the bind's derivations and cache reads, and of the jobs' pass
    };
    [[nodiscard]] DerivedStats& derived_stats() noexcept JAGE_LIFETIMEBOUND { return derived_stats_; }
    // The pool behind upload and add_volume: bytes held now and at most, its buffers, its waits at the cap, requests over the cap alone, total uploads staged.
    struct StagingStats { std::uint64_t bytes = 0, peak = 0, buffers = 0, waits = 0, over_cap = 0, uploads = 0; };
    [[nodiscard]] StagingStats staging_stats() const noexcept { return staging_stats_; }
private:
    // `layers`: the mip chain of every layer, entry layer * desc.mips + mip
    std::uint32_t upload(std::string_view key, const rhi::TextureDesc& desc, std::span<const Bytes> layers);
    bool make_detail(const TextureLevels& from, LoadedTexture& made);
    [[nodiscard]] std::uint32_t mip_skip(std::uint32_t width, std::uint32_t height, std::size_t mips) const noexcept { return mip_skip_at(coarsest_only_ ? static_cast<std::uint32_t>(mips) : mip_limit_.load(), width, height, mips); }
    [[nodiscard]] static std::uint32_t mip_skip_at(std::uint32_t limit, std::uint32_t width, std::uint32_t height, std::size_t mips) noexcept;
    [[nodiscard]] rhi::Format resolve_unorm16_format(rhi::Format format);
    [[nodiscard]] rhi::Format resolve_float_format() const noexcept;
    std::uint32_t add_chain(std::string_view key, std::span<const assets::Image> mips, std::uint32_t skip, rhi::BindlessResidency residency = rhi::BindlessResidency::Window);  // the whole chain, `skip` levels left out
    // A chain under the limit, every level of every layer (layer * full.mips + mip); left-out levels go to files, as `spilled_as` blocks if set.
    std::uint32_t upload_chain(std::string_view key, const rhi::TextureDesc& full, std::span<const Bytes> levels, std::uint32_t skip, rhi::Format spilled_as = rhi::Format::Unknown,
                               std::shared_ptr<const assets::TextureHead> source = {});
    [[nodiscard]] static std::vector<Bytes> views(std::span<const std::vector<std::uint8_t>> levels) { return {levels.begin(), levels.end()}; }
    [[nodiscard]] static std::vector<Bytes> kept_of(const TextureLevels& from);  // the levels the limit keeps, each layer's in turn
    [[nodiscard]] static rhi::TextureDesc kept_levels(const rhi::TextureDesc& full, std::uint32_t skip) noexcept;  // the texture of the levels the limit keeps
    std::uint32_t add_levels(std::string_view key, const TextureLevels& from, std::shared_ptr<const assets::TextureHead> source = {});
    [[nodiscard]] bool decoded_levels(const assets::TextureBlob& blob, TextureLevels& out) const;
    [[nodiscard]] bool image_levels(std::span<const assets::Image> mips, std::uint32_t skip, TextureLevels& out) const;
    // One layer's bytes a level, and the bytes of the levels under `skip`, a level with every layer.
    static void split_chain(const rhi::TextureDesc& full, std::span<const Bytes> levels, std::uint32_t skip, rhi::Format spilled_as, std::vector<std::uint64_t>& level_bytes, std::vector<std::vector<std::uint8_t>>& left_out);
    void note_origin(std::uint32_t index, const TextureOrigin& origin);
    // What a texture of the store is filed under, its copies recorded: `index` the store's own of a shared one, `fresh` while it waits for its first barrier.
    std::uint32_t bind_upload(std::string_view key, rhi::TextureHandle t, const rhi::TextureDesc& desc, std::uint64_t bytes, std::uint32_t index, bool fresh);
    struct Cover { rhi::TextureHandle texture; rhi::TextureDesc desc; std::uint32_t index = 0; };
    std::map<std::string, Cover, std::less<>> covers_;  // by name
    std::vector<std::string> covered_;
    [[nodiscard]] const Cover* cover(std::string_view key) const noexcept;
    [[nodiscard]] std::uint32_t own_index(std::string_view key) const noexcept;  // of what the store holds under the key, whatever stands in for it
    void leave_cover(std::uint32_t index);
    void name_cover(const std::string& key, std::uint32_t own);
    [[nodiscard]] bool own_texture(std::string_view key);
    [[nodiscard]] std::uint32_t index_of(std::string_view key, rhi::TextureHandle t) const;  // what the store's materials read `key` under
    // The chain of a texture just bound: `left_out` holds the levels under `skip` for their files, one entry a level with every layer.
    std::uint32_t keep_chain(std::string_view key, const rhi::TextureDesc& full, const rhi::TextureDesc& desc, std::uint32_t skip, std::uint32_t index, rhi::Format spilled_as,
                             std::vector<std::uint64_t> level_bytes, std::vector<std::vector<std::uint8_t>> left_out,
                             std::shared_ptr<const assets::TextureHead> source = {});
    // The levels in one staging buffer, rows padded to 256 bytes and subresources at 512-byte offsets (D3D12's footprint rules).
    struct Sub { std::uint64_t offset; std::uint32_t pitch, width, height, layer, mip; bool slice; };  // slice: `layer` is a 3D texture's z
    rhi::BufferHandle make_staging(const rhi::TextureDesc& desc, std::span<const Bytes> layers, std::vector<Sub>& subs);
    static void write_levels(std::uint8_t* to, const rhi::TextureDesc& desc, std::span<const Bytes> levels, std::span<const Sub> subs);
    [[nodiscard]] static bool levels_whole(const rhi::TextureDesc& desc, std::span<const Bytes> levels, std::span<const Sub> subs) noexcept;  // every level holds the bytes its copy reads
    // The layout make_staging gives its levels; returns the bytes it takes.
    rhi::TextureHandle copy_texture(const rhi::TextureDesc& desc, std::span<const Bytes> levels, std::span<const Sub> subs,
                                    std::uint64_t total, bool readable, std::uint64_t& submit);
    static std::uint64_t staging_layout(const rhi::TextureDesc& desc, std::size_t levels, std::vector<Sub>& subs);
    // The store's own staging for upload and add_volume: buffers reused once their last copy completed, small uploads packed at 512-byte offsets,
    // at most kStagingCap bytes held; over the cap the oldest copy still running is waited for (manual 15).
    struct PoolStaging { rhi::BufferHandle buffer; std::uint64_t size = 0, used = 0, value = 0; };
    struct StagingSlice { std::size_t index = 0; std::uint64_t offset = 0; };
    [[nodiscard]] StagingSlice acquire_staging(std::uint64_t bytes);
    // `bytes` of levels laid out by staging_layout, copied into the pool's buffer at `slice`
    void fill_staging(StagingSlice slice, const rhi::TextureDesc& desc, std::span<const Bytes> layers, std::span<const Sub> subs, std::uint64_t bytes);
    static constexpr std::uint64_t kStagingCap = std::uint64_t{64} << 20;
    static constexpr std::uint64_t kStagingAlign = 512;
    std::vector<PoolStaging> staging_pool_;
    StagingStats staging_stats_;
    static void record_copies(rhi::CommandList& cl, rhi::TextureHandle t, rhi::BufferHandle staging, std::span<const Sub> subs, rhi::ResourceState before, rhi::ResourceState after, std::uint64_t base_offset = 0);
    struct Staged { rhi::TextureHandle texture; rhi::BufferHandle staging; std::vector<Sub> subs; rhi::ResourceState before; };
    std::vector<Staged> staged_;
    // Blocks and fills in call order, recorded after staged_; `slot` names the region buffer, kNoSlot a fill tile.
    struct RegionCopy { std::uint64_t offset = 0; std::uint32_t pitch = 0, x = 0, y = 0, width = 0, height = 0, mip = 0; };
    struct StagedRegion { rhi::TextureHandle texture; rhi::BufferHandle buffer; std::size_t slot = 0; rhi::ResourceState before = rhi::ResourceState::ShaderRead; std::vector<RegionCopy> copies; };
    static constexpr std::size_t kNoSlot = ~std::size_t{0};
    std::vector<StagedRegion> staged_regions_;
    // Upload buffers of update_region, reused once their copy completed and destroyed after kRegionIdleTicks ticks unused; never waited for.
    struct RegionBuffer { rhi::BufferHandle buffer; std::uint64_t size = 0, value = 0; std::uint32_t idle = 0; bool held = false, recorded = false; };
    std::vector<RegionBuffer> region_buffers_;
    static constexpr std::uint64_t kRegionKeep = std::uint64_t{64} << 20;
    static constexpr std::uint32_t kRegionIdleTicks = 240;
    void release_idle_region_buffers();
    [[nodiscard]] std::size_t acquire_region_buffer(std::uint64_t bytes);
    void drop_region(std::size_t entry);
    [[nodiscard]] rhi::ResourceState state_before_region(rhi::TextureHandle t);
    struct FillTile { rhi::BufferHandle buffer; rhi::Format format = rhi::Format::Unknown; std::array<std::uint8_t, 4> fill{}; std::uint32_t side = 0, pitch = 0; };
    std::vector<FillTile> fill_tiles_;
    [[nodiscard]] const FillTile* fill_tile(rhi::Format format, std::array<std::uint8_t, 4> fill);
    [[nodiscard]] StagedRegion fill_copies(rhi::TextureHandle t, const rhi::TextureDesc& desc, const FillTile& tile) const;
    RegionStats region_stats_;
    void record_regions(rhi::CommandList& list);
    // The store's upload lists, each begun again once its last submit completed
    struct UploadList { rhi::CommandList* list = nullptr; std::uint64_t value = 0; };
    std::vector<UploadList> upload_lists_;
    rhi::CommandList* begin_upload_list(std::string_view name);
    std::uint64_t submit_upload_list(rhi::CommandList* list);  // the graphics value of its copies
    std::uint64_t submit_copies(rhi::CommandList* list);       // an ended list
    std::vector<UploadList> recorded_lists_;                   // of record_staged_array, destroyed once completed
    std::uint64_t submit_recorded_list(rhi::CommandList* list);
    bool stage(rhi::TextureHandle t, const rhi::TextureDesc& desc, std::span<const assets::Image> mips, rhi::ResourceState before);
    // A bound chain: its whole chain, the levels its texture leaves out, the left-out levels [0, spilled) in files; `next` its texture at another limit.
    friend class StreamedAssets;
    struct CameraChange;
    std::vector<std::shared_ptr<CameraChange>> cancelled_;
    struct Chain {
        rhi::TextureDesc full;
        std::uint32_t index = 0, coarsest = 0;
        std::uint64_t total_bytes = 0, tail_bytes = 0, live_bytes = 0;
        std::uint32_t skip = 0, spilled = 0, serial = 0, next_skip = 0, encoded = 0;
        std::uint32_t pixels = 0, held_pixels = 0, target = 0;
        std::uint32_t cut_edge = 0, finest = 0;  // the finest colour this alpha cuts out; the finest skip its own cutout's alpha allows
        bool managed = false, cuts = false, requested_detail = false;
        [[nodiscard]] bool failed() const { return head_failed && head_failed->load(); }
        std::uint8_t priority = 0;
        std::uint32_t retry = 0;
        std::shared_ptr<jobs::Counter> writing;
        std::shared_ptr<std::atomic<bool>> head_failed;
        std::shared_ptr<const assets::TextureHead> source;
        bool first_view = false, warned_retry = false;
        std::vector<std::weak_ptr<std::function<void()>>> observers;
        void changed() {
            std::erase_if(observers, [](const auto& entry) {
                const auto observer = entry.lock();
                if (observer) (*observer)();
                return !observer;
            });
        }
        std::shared_ptr<CameraChange> change;
        struct View {
            std::uint64_t camera = 0;
            std::uint32_t pixels = 0, frames = 0, target = 0, charged = 0;
        };
        std::vector<View> views;
        std::uint32_t wanted = 0, largest = 0;
        std::uint8_t urgency = 0;
        std::size_t upload_slot = kNoSlot;
        std::vector<Sub> upload_subs;
        rhi::Format spilled_as = rhi::Format::Unknown;  // the block format of the spilled levels; Unknown: the texture's own bytes
        std::vector<std::uint64_t> level_bytes;  // one layer's bytes per level
        rhi::TextureHandle next;
        bool reading = false, recorded = false;
        std::uint64_t submitted = 0;
        std::vector<std::vector<std::uint8_t>> next_levels;  // levels [next_skip, skip), layer after layer, for the staging copy
        rhi::BufferHandle readback;                          // levels [spilled, next_skip) of the bound texture, to their files
        std::vector<Sub> readback_subs;
        rhi::LateReadback read;  // the readback's answer: the chain commits once it is in
    };
    struct FineTexture;
    std::map<std::string, std::shared_ptr<FineTexture>, std::less<>> fine_;
    void finish_rebind(const std::string& key, Chain& chain);
    void cancel_fine(const std::string* key = nullptr);
    void cancel_loads();
    void retry_texture(const std::string& key, Chain& chain);
    void source_failed(const std::string& key, Chain& chain, const std::string& reason);
    struct LevelFile {
        std::string key, path;
        std::uint32_t level = 0;
        std::vector<std::uint8_t> bytes;
        bool ok = false;
        rhi::Format decode = rhi::Format::Unknown;
        std::uint32_t width = 0, height = 0;
        std::shared_ptr<const assets::TextureHead> source;
        std::string error;
    };
    static bool decode_level(LevelFile& level);
    struct LevelJob {
        std::shared_ptr<jobs::Counter> done;
        std::shared_ptr<std::vector<LevelFile>> files;
    };
    Renderer* renderer_ = nullptr;
    std::shared_ptr<LoaderThreads> local_loaders_;
    LoaderThreads& mip_loaders();
    static void read_level_files(std::vector<LevelFile>& files);
    void start_change(const std::string& key, Chain& c, LoaderThreads& threads, std::uint64_t bytes);
    bool poll_changes();
    std::int64_t mip_until_ = std::numeric_limits<std::int64_t>::max();
    void reset_level_job();
    struct SpillJob { std::shared_ptr<jobs::Counter> done; rhi::BufferHandle buffer; std::shared_ptr<jobs::Counter> after{}; };  // `after`: what it waits for
    void discard_next(Chain& c);
    void forget_chain(std::string_view key);
    void release_chains();
    void record_chain_copies(rhi::CommandList& list, std::vector<rhi::BufferHandle>& staging);
    [[nodiscard]] std::string spill_path(std::uint32_t serial, std::uint32_t level);
    std::map<std::string, Chain, std::less<>> chains_;
    struct StreamSource {
        const std::string* key;
        Chain* chain;
        std::uint64_t full_bytes, tail_bytes;
        bool at_tail = false;
    };
    std::vector<StreamSource> stream_sources_;
    std::vector<std::uint32_t> source_by_index_;
    std::vector<SpillJob> spill_jobs_;
    void read_mip_levels(std::vector<LevelFile> files);
    void request_mips(const std::string& key, Chain& chain, std::uint32_t target, std::vector<LevelFile>& files);
    struct StreamChoice { const std::string* key; Chain* chain; std::uint32_t order; };
    std::vector<StreamChoice> stream_choices_;
    struct StreamCut { std::uint32_t colour, mask; Chain* colour_chain; Chain* mask_chain; };
    std::vector<StreamCut> stream_cuts_;
    StreamingStats stream_stats_;
    bool streaming_ = false, restoring_ = false, stream_pending_ = false, tier_pending_ = false;
    LevelJob level_job_;
    std::string spill_dir_;
    std::uint32_t chain_serial_ = 0, unrecorded_ = 0;
    using SpillFiles = std::vector<std::pair<std::string, std::vector<std::uint8_t>>>;
    std::shared_ptr<jobs::Counter> spill(std::string key, std::function<SpillFiles()> make, rhi::BufferHandle buffer = {});  // writes the files on a job, then frees `buffer`
    std::shared_ptr<std::atomic<bool>> spill_failed_ = std::make_shared<std::atomic<bool>>(false);
    MipLimitStats mip_stats_;
    void touched(std::string_view key, bool added = false) const {
        if (touch_log_ == nullptr) return;
        touch_log_->read.emplace_back(key);
        if (added) touch_log_->added.emplace_back(key);
    }
    TouchLog* touch_log_ = nullptr;
    rhi::Device& device_;
    std::shared_ptr<SharedContent> shared_;
    std::shared_ptr<WindowRegistry> window_registry_;
    std::vector<rhi::TextureHandle> textures_;
    Decoded decoded_;
    std::uint64_t decoded_held_bytes_ = 0;  // of decoded_: the levels the mip limit keeps
    void note_decoded(std::string_view key, rhi::Format format, std::uint64_t bytes);
    std::map<std::string, std::pair<rhi::TextureHandle, rhi::TextureDesc>, std::less<>> descs_;  // by key, for update
    std::map<std::string, std::vector<std::string>, std::less<>> aliases_;  // by key
    std::vector<rhi::TextureHandle> fresh_;
    std::vector<rhi::TextureHandle> handed_over_;  // of this step, still as the copy queue left them
    std::vector<std::pair<std::string, LoadedTexture>> offered_;
    struct GivenUp { LoadUploads::Ticket ticket; rhi::TextureHandle texture; };
    mutable std::mutex given_up_mutex_;
    mutable std::vector<GivenUp> given_up_;
    void free_given_up();
    // The bindless index of each key, its owner's thread's; `channels` tells any other thread what a key reads, 0 for none.
    class Keys {
    public:
        using Map = std::map<std::string, std::uint32_t, std::less<>>;
        [[nodiscard]] Map::const_iterator find(std::string_view key) const { return map_.find(key); }
        [[nodiscard]] Map::const_iterator begin() const noexcept { return map_.begin(); }
        [[nodiscard]] Map::const_iterator end() const noexcept { return map_.end(); }
        void set(std::string_view key, std::uint32_t index, int channels);
        void erase(std::string_view key);
        void rename(std::string_view key, const std::string& to);
        [[nodiscard]] int channels(std::string_view key) const;

    private:
        Map map_;
        mutable std::mutex mutex_;
        std::map<std::string, int, std::less<>> channels_;  // under the mutex
    };
    Keys by_key_;
    std::shared_ptr<TextureReads> reads_;
    std::unordered_map<std::uint32_t, std::string> key_by_index_;
    std::map<std::string, std::array<std::uint32_t, 2>, std::less<>> sizes_;
    std::map<std::string, std::uint32_t, std::less<>> mip_counts_;
    std::map<std::string, std::uint64_t, std::less<>> image_bytes_by_key_;
    friend class Renderer;
    std::vector<std::uint32_t> removed_indices_;
    std::uint64_t mean_revision_ = 0;
    std::map<std::uint32_t, std::vector<TextureMean>> means_;  // by bindless index, one a slice
    bool mean_supplied_ = false;  // the caller has the mean the image paths would compute
    void keep_means(std::uint32_t index, std::vector<TextureMean> means);
    std::uint64_t image_bytes_ = 0;
    // the loaders read both; what they made under another limit is made again
    std::atomic<std::uint32_t> mip_limit_{0};
    std::atomic<bool> coarsest_only_{false};
    rhi::SamplerHandle sampler_, clamp_sampler_;
    std::uint32_t sampler_index_ = 0, clamp_sampler_index_ = 0, white_ = 0;
    std::uint32_t fallback_flat_normal_ = 0, fallback_white_ = 0, fallback_mid_grey_ = 0;
    std::uint32_t fallback_white_array_ = 0, fallback_white_cube_ = 0, fallback_white_volume_ = 0;
    std::map<std::uint32_t, std::pair<rhi::SamplerHandle, std::uint32_t>> samplers_;  // the shader graph sampler states: filter * 4 + wrap
    struct CachedSampler { assets::SamplerSettings settings; MaterialSamplerRule rule; rhi::SamplerHandle handle; std::uint32_t index = 0; bool refused = false; };
    bool make_material_sampler(const assets::SamplerSettings& settings, std::string_view texture, CachedSampler& out);
    std::map<std::string, assets::SamplerSettings, std::less<>> texture_samplers_;  // per texture key, set_sampler_settings
    std::vector<CachedSampler> material_samplers_;  // the states materials asked for (a rule change that found no room keeps the previous rule's sampler)
    MaterialSamplerRule rule_;
    std::uint64_t refused_ = 0;
    DerivedSource derived_source_;
    TerrainArraySource terrain_array_source_;
    std::shared_ptr<void> derived_plan_cache_;
    DerivedStats derived_stats_;
    std::set<rhi::Format> unorm16_fallback_warned_;
};

// Layers of one encoded array on their way to the GPU: `buffer` holds the levels the limit keeps, until the store's call takes it.
struct TextureStore::StagedArray {
    explicit StagedArray(rhi::Device& d) : device(d) {}
    ~StagedArray() { discard_recorded(); if (buffer.valid()) device.destroy(buffer); }
    StagedArray(const StagedArray&) = delete;
    StagedArray& operator=(const StagedArray&) = delete;

    void discard_recorded() {
        if (copies != nullptr) device.destroy_command_list(std::exchange(copies, nullptr));
        if (texture.valid()) device.destroy(std::exchange(texture, {}));
        copied = 0;
        copied_rows = 0;
    }

    rhi::Device& device;
    rhi::BufferHandle buffer;
    rhi::TextureHandle texture;                            // record_staged_array's or step_staged_array's, with
    rhi::CommandList* copies = nullptr;                    // the ended list of the copies into it
    bool readable = false;                                 // that list, or the last step, leaves it shader readable, for the content renderers share
    std::size_t copied = 0;                                // the levels step_staged_array submitted, the rows of the next one and the last value
    std::uint32_t copied_rows = 0;
    std::uint64_t submitted = 0;
    rhi::TextureDesc full;
    std::uint32_t mip_limit = 0, skip = 0;
    std::vector<Sub> subs;
    std::vector<TextureMean> means;
    std::vector<std::uint64_t> level_bytes;                // one layer's bytes per level
    std::vector<std::vector<std::uint8_t>> left_out;       // the levels under `skip`, every layer of each
    std::uint64_t kept_bytes = 0, all_bytes = 0;
    std::uint64_t content = 0;                             // of the kept levels' bytes, 0 where the store shares nothing
    rhi::Format decoded_from = rhi::Format::Unknown;       // the format the device lacks
    rhi::Format unfiltered = rhi::Format::Unknown;         // the 16-bit format it does not filter: the texels are half floats
};
// The RHI sampler of an import setting's sampler state under a quality rule (manual chapter 15, "Texture samplers").
[[nodiscard]] rhi::SamplerDesc material_sampler_desc(const assets::SamplerSettings& settings, const MaterialSamplerRule& rule) noexcept;
[[nodiscard]] inline rhi::SamplerDesc material_sampler_desc(const assets::SamplerSettings& settings, assets::AnisotropicFiltering mode) noexcept { MaterialSamplerRule r; r.filtering = mode; return material_sampler_desc(settings, r); }

// The material record, mirrors Material in common.slang (manual chapter 15, "Material shader library").
struct GpuMaterial {
    float base_color[4] = {1, 1, 1, 1};
    float emission_color[4] = {0, 0, 0, 1};
    float metallic = 0, smoothness = kDefaultSmoothness, occlusion_strength = 1, normal_scale = 1;
    float alpha_cutoff = 0.5f;
    std::uint32_t flags = 0;
    std::uint32_t base_map = 0, metallic_gloss_map = 0, bump_map = 0, occlusion_map = 0, emission_map = 0, sampler = 0;
    float specular_color[4] = {0.2f, 0.2f, 0.2f, 1};
    float tiling_offset[4] = {1, 1, 0, 0};
    float stylised[4] = {0, 0, 0, 0};
    // Lit and Complex Lit: detail maps, parallax, clear coat
    std::uint32_t detail_albedo_map = 0, detail_normal_map = 0, detail_mask = 0, parallax_map = 0;
    float detail_albedo_scale = 1, detail_normal_scale = 1, parallax = 0.005f, clear_coat_mask = 0;
    float detail_tiling_offset[4] = {1, 1, 0, 0};
    float clear_coat_smoothness = 0;
    std::uint32_t clear_coat_map = 0;
    std::uint32_t features = 0;      // particles: the colour mode (0 multiply, 1 overlay, 2 colour, 3 add-subtract-difference); Lit: kFeatureKeepBackNormals
    static constexpr std::uint32_t kFeatureMotionReactive = 1u << 3;  // Lit: scale the reactive weight with the surface's motion
    static constexpr std::uint32_t kFeatureKeepBackNormals = 1u << 4;  // Lit: a double-sided back face keeps the front normal
    static constexpr std::uint32_t kFeatureAlphaGradient = 1u << 5;    // Lit family: alpha times the gradient along v (alpha_gradient)
    static constexpr std::uint32_t kFeatureBaseMapPremultiplied = 1u << 6;  // Lit and particles: the base map holds premultiplied alpha, read straight
    static constexpr std::uint32_t kFeatureParallaxRed = 1u << 7;           // Lit reads red on a one-channel height map.
    static constexpr std::uint32_t kFeatureAlphaToCoverage = 1u << 8;       // shader graph: the clip edge widened to one pixel for alpha to coverage
    static constexpr std::uint32_t kFeatureAdditiveBlend = 1u << 9;         // particles and graphs: additive transparent blend fades toward black in fog
    static constexpr std::uint32_t kFeatureSpecularOff = 1u << 10;          // terrain: suppress direct F0 and environment specular
    static constexpr std::uint32_t kFeatureSpriteArray = 1u << 11;          // sprites: the base map is an atlas's 2D array texture (sprite.slang)
    static constexpr std::uint32_t kFeatureStochastic = 1u << 12;           // Lit family: stochastic sampling, kLitStochastic (manual 15, "Stochastic sampling")
    static constexpr std::uint32_t kFeatureSkin = 1u << 13;                 // Lit family: skin shading overlay in particle and terrain-blend words (manual 15, "Skin shading")
    // every family: the temporal response and the reactive scale (set_temporal_response)
    static constexpr std::uint32_t kFeatureResponseShift = 14, kFeatureResponseMask = 7u << 14, kFeatureReactiveShift = 17, kFeatureReactiveMask = 255u << 17;
    static constexpr std::uint32_t kFeatureSixWaySmoke = 1u << 25;     // Particles Lit: six-way directional smoke lightmaps in detail_albedo_map/detail_normal_map
    static constexpr std::uint32_t kFeatureNoSnow = 1u << 26;          // the lying snow leaves the material bare (manual 38, "Lying snow"): read in the shader, so a script turns it without another form
    static constexpr std::uint32_t kFeatureNoWet = 1u << 27;           // the rain leaves the material dry (manual 38, "Wetness"), read in the shader as well
    static constexpr std::uint32_t kFeatureNoPuddles = 1u << 28;       // the rain's film alone, no puddle: for what moves
    static constexpr std::uint32_t kFeatureLeaf = 1u << 29;            // shader graph: subsurface "leaf", read by the renderer only (manual 15, "Cutouts in a soft sun shadow")
    static constexpr std::uint32_t kFeatureParallaxMask = 1u << 30;        // Lit: parallax_map is the metallic map, the height its blue (_HeightFromMask)
    static constexpr std::uint32_t kFeatureNoDepthNormals = 1u << 31;  // read by the renderer only: the material stays out of the depth-normals prepass
    std::uint32_t render_state = 0;  // blend factors, depth write, cull (make_render_state); 0: from the transparent and double-sided flags
    // particles: soft fade and camera fade as near and 1 / (far - near); color_add_sub_diff has no reader
    float soft_particle_fade[4] = {0, 0, 0, 0};
    float camera_fade[4] = {0, 0, 0, 0};
    float color_add_sub_diff[4] = {0, 0, 0, 0};
    float distortion_strength_scaled = 0.1f, distortion_blend = 0.5f;
    // terrain: _HeightTransition, _TerrainBasemapDistance, the layer records in the terrain layer buffer, the arrays
    float height_transition = 0, basemap_distance = 1000;
    std::uint32_t terrain_layer_first = 0, terrain_layer_count = 0, splat_array = 0, normal_array = 0;
    std::uint32_t mask_array = 0, control_array = 0, holes_map = 0, control_size = 0;  // control_size in the Lit family: set_parallax_place
    // The byte offset of the material's own record in the extension buffer (0xFFFFFFFF none), variant, render queue
    std::uint32_t extension = 0xFFFFFFFFu, variant = 0, queue = 0;
    float parallax_bias = 1.0f;  // Lit's one-step parallax: added to the view's z (manual 15, "Parallax bias")
    // Per-texture bindless samplers; kRecordSampler: use the record's `sampler` (MaterialStore::add resolves it).
    static constexpr std::uint32_t kRecordSampler = 0xFFFFFFFFu;
    std::uint32_t metallic_gloss_sampler = kRecordSampler, bump_sampler = kRecordSampler, occlusion_sampler = kRecordSampler, emission_sampler = kRecordSampler;
    std::uint32_t detail_albedo_sampler = kRecordSampler, detail_normal_sampler = kRecordSampler, detail_mask_sampler = kRecordSampler, parallax_sampler = kRecordSampler;
    std::uint32_t clear_coat_sampler = kRecordSampler, holes_sampler = kRecordSampler, splat_sampler = kRecordSampler, normal_sampler = kRecordSampler;
    std::uint32_t mask_sampler = kRecordSampler, control_sampler = kRecordSampler;
    // shader graphs: the first float4 slot of the material's property block (MaterialStore::graph_property_buffer)
    std::uint32_t graph_properties = 0;
    std::uint32_t form_globals = 0;  // Lit/GroundSplat: the first slot of its block of named globals (MaterialStore::compose_form_globals)
    std::uint32_t world_grade = 0;  // 1: WorldContrast's grade by rendering layer (a palette form)
    float alpha_gradient[3] = {1, 1, 1};  // kFeatureAlphaGradient: alpha at v 0, alpha at v 1, the scale
    float hc_ground[4] = {0, 0, 0, 0}, hc_track[4] = {0, 0, 0, 0};  // the globals _HcGroundGrade and _HcTrackGrade, copied in
    float wind[3] = {0, 0.4f, 1};  // Lit family's wind sway: _WindSway (0 off), _WindFrequency, _WindHeight
    float stochastic_lean = 0;     // Slang's wind.w: stochastic_normal_word of _BumpMap with kFeatureStochastic, 0 without
    float fog_max = 1.0f;  // Lit shader graphs: maximum fog opacity applied in sg_forward_lit (0..1)
    // stochastic sampling (Slang's fog_pad0 to 2, names kept so no program changes): the parameter word, the base and mask map means
    float stochastic[3] = {0, 0, 0};
    [[nodiscard]] bool sways() const noexcept { return wind[0] > 0.0f; }
    // _ParallaxSurface and _ParallaxRatio of a Lit record as two half floats in control_size, less their defaults 0.5 and 1, so a record without them holds 0
    void set_parallax_place(float surface, float ratio) noexcept { control_size = std::uint32_t{assets::half_from_float(surface - 0.5f)} | std::uint32_t{assets::half_from_float(ratio - 1.0f)} << 16; }
    [[nodiscard]] float parallax_surface() const noexcept { return 0.5f + assets::texture_half_value(static_cast<std::uint16_t>(control_size & 0xFFFFu)); }
    [[nodiscard]] float parallax_ratio() const noexcept { return 1.0f + assets::texture_half_value(static_cast<std::uint16_t>(control_size >> 16)); }
};
static_assert(sizeof(GpuMaterial) == 448, "GpuMaterial layout");
static_assert(offsetof(GpuMaterial, fog_max) == 432, "GpuMaterial fog_max offset");
static_assert(offsetof(GpuMaterial, stochastic_lean) == offsetof(GpuMaterial, wind) + 12, "GpuMaterial stochastic_lean is wind.w");
// The farthest a swaying vertex moves from its rest place, in metres: the culling margin of its instance (manual 15, "Wind sway").
[[nodiscard]] inline float wind_sway_reach(const GpuMaterial& m) noexcept { return m.sways() ? 1.5f * m.wind[0] : 0.0f; }
// Record flags: the features a material switches on (clear coat, detail maps, ...) and the shader family (kParticle, kTerrain, ...).
enum MaterialFlags : std::uint32_t {
    kAlphaClip = 1, kDoubleSided = 2, kSpecularWorkflow = 4, kTransparent = 8, kUnlit = 16, kOutline = 32, kSimpleLit = 64, kSpecularHighlightsOff = 128, kEnvironmentReflectionsOff = 256, kBakedLit = 512,
    kAlphaPremultiply = 1u << 10, kAlphaModulate = 1u << 11, kSmoothnessAlbedoAlpha = 1u << 12, kReceiveShadowsOff = 1u << 13, kClearCoat = 1u << 14, kDetail = 1u << 15, kDetailScaled = 1u << 16,
    kFlipbookBlending = 1u << 17, kSoftParticles = 1u << 18, kCameraFading = 1u << 19, kDistortion = 1u << 20, kHeightBlend = 1u << 21, kMaskMap = 1u << 22, kTerrainHoles = 1u << 23,
    kParticle = 1u << 24, kTerrain = 1u << 25, kSpecularColor = 1u << 26, kWater = 1u << 27,
    kShadowCastOff = 1u << 28,  // a shader graph material that casts no shadow
    kVertexTint = 1u << 29,     // the vertex colour tints the albedo by its alpha (a palette material)
    kUserValueFade = 1u << 30,  // the renderer's user value dissolves the instance in a 4 x 4 dither
    kWaterlineShadow = 1u << 31 // below the water plane the main light's shadow is the one where the view ray meets the plane
};
// The variant of Lit's specialised entries (manual chapter 15, "Low-profile lit path"); mirrors lit.slang's kLit constants.
enum LitVariant : std::uint32_t {
    kLitNormalMap = 1u << 0, kLitDetail = 1u << 1, kLitParallax = 1u << 2, kLitClearCoat = 1u << 3, kLitEmission = 1u << 4, kLitAlphaClip = 1u << 5, kLitStylised = 1u << 6,
    kLitPbr = 1u << 7, kLitSimple = 1u << 8, kLitBaked = 1u << 9, kLitUnlit = 1u << 10, kLitMaps = 1u << 11, kLitShadows = 1u << 12, kLitReflections = 1u << 13, kLitStochastic = 1u << 14, kLitSkin = 1u << 15,
    kLitLodFade = 1u << 16, kLitDebug = 1u << 17, kLitProbeBlend = 1u << 18, kLitDBuffer = 1u << 19,
    kLitReduced = 1u << 20, kLitShVertex = 1u << 21, kLitShMixed = 1u << 22, kLitVertexLights = 1u << 23, kLitPcf0 = 1u << 24, kLitPcf1 = 1u << 25,
    kLitTerrainMasks = 1u << 26,  // the world terrain's mask form: its fragment stages read the mask maps (manual 42, "Mask maps and the height blend")
    kLitSkinSplit = 1u << 27,     // screen-space skin pass: split diffuse targets and prepass slot in normal.a
    kLitShore = 1u << 28,         // the camera has a shore field: Lit's forward fragments read the swash (manual 37, "Shore surf")
    kLitGraphOpaque = 1u << 29,   // a mesh graph bucket that neither clips nor fades: its forward and depth-normals stages hold no discard
    kLitSnow = kLitGraphOpaque,   // every program but a graph: the frame has lying snow, the forward fragments compile with JAGE_SNOW (manual 38, "Lying snow")
    kLitGraphSingleProbe = kLitProbeBlend,  // a flat graph with probe blending off, zero keeps the general form
    kLitGraphSnow = kLitTerrainMasks,  // the graphs' bit of the same (Renderer::snow_bit)
    kLitWet = kLitTerrainMasks,   // Lit, Lit/GroundSplat, the impostors and the far proxies: the frame is wet, the forward fragments compile with JAGE_WET (manual 38, "Wetness")
    kLitTerrainRelief = kLitParallax,  // the world terrain's draws near the camera: every stage compiles with JAGE_TERRAIN_RELIEF (manual 42, "Relief")
    kLitTerrainReliefFlat = kLitDetail,  // beside it: the tier takes no step, the layers join by their heights and the patches lie flat (JAGE_RELIEF_FLAT)
    kLitGroundWet = kLitShore,    // the terrains' and the graphs' bit of the same (Renderer::wet_bit)
    kLitGraphCells = kLitStochastic,  // a mesh or plant graph that samples the terrain while a layer of it reads through cells: every stage compiles with JAGE_TERRAIN_SAMPLE_CELLS (manual 42, "Sampling the surface from a mesh graph")
    kLitBounce = 1u << 30,        // the frame has gi.bounce: every program's forward fragments compile with JAGE_GI_BOUNCE (manual 15)
    kLitSpecialised = 1u << 31,
    kLitTerrainGroups = kLitTerrainMasks,    // Terrain Lit's own reading of that bit: more than four layers, its forward fragments loop over the layer groups (manual 15, "Terrain Lit")
    kLitStraightEdges = kLitPcf0 | kLitPcf1,  // both kernels at once, which no frame fixes: the forward fragments compile the straight shadow edges' search (RenderSettings::shadow_straight_edges)
    kLitSunRead = kLitShVertex | kLitShMixed  // both probe forms at once, which no frame fixes: the forward fragments read the main light's shadow resolved before the pass (RenderSettings::sun_visibility)
};
[[nodiscard]] constexpr bool has_straight_edges(std::uint32_t variant) noexcept { return (variant & kLitStraightEdges) == kLitStraightEdges; }
// The variant with the plain shadow filter; a kernel fixed at compile time stays
[[nodiscard]] constexpr std::uint32_t without_straight_edges(std::uint32_t variant) noexcept { return has_straight_edges(variant) ? variant & ~static_cast<std::uint32_t>(kLitStraightEdges) : variant; }
[[nodiscard]] constexpr bool has_sun_read(std::uint32_t variant) noexcept { return (variant & kLitSunRead) == kLitSunRead; }
// The variant that searches the main light's shadow in every fragment; a probe form of its own stays
[[nodiscard]] constexpr std::uint32_t without_sun_read(std::uint32_t variant) noexcept { return has_sun_read(variant) ? variant & ~static_cast<std::uint32_t>(kLitSunRead) : variant; }
// The variant without the pairs that stand for defines
[[nodiscard]] constexpr std::uint32_t without_shadow_forms(std::uint32_t variant) noexcept { return without_straight_edges(without_sun_read(variant)); }
// A shadow caster's variant: without the frame's bits that name what the forward fragment lights with
[[nodiscard]] constexpr std::uint32_t lit_caster_variant(std::uint32_t variant) noexcept { return without_shadow_forms(variant) & ~static_cast<std::uint32_t>(kLitDebug | kLitBounce); }
// What the world terrain's forward fragments take of Lit's frame bits: the reduced lighting and its shadow kernel
inline constexpr std::uint32_t kTerrainFrameBits = kLitReduced | kLitPcf0 | kLitPcf1;
// The impostor program (impostor.slang): shader name and variant bits, plus the LitVariant bits it shares.
inline constexpr std::string_view kImpostorShader = "Impostor";
// The far-field proxies' shared material (hlod.slang): the surface in the vertices, the LitVariant bits Lit's lighting takes
inline constexpr std::string_view kHlodShader = "JAGE/FarFieldProxy";
// Sprites (sprite.slang, manual 46): the built-in unlit sprite material's shader, always transparent and two-sided
inline constexpr std::string_view kWorldTextShader = "JAGE/Text";
inline constexpr std::string_view kSpriteShader = "JAGE/Sprite-Unlit";
inline constexpr std::string_view kSpriteMaskShader = "JAGE/Sprite-Mask";  // the built-in material of SpriteMask (manual 46, "Sprite masks")
// The push block of the mesh passes: DrawPush (lit.slang), WaterPush and ImpostorPush are its first 32 bytes, SGPush and TerrainPush all of it
struct GpuDrawPush {
    std::uint32_t instance_base = 0, ssao = 0xFFFFFFFFu, ssao_sampler = 0, pad1 = 0;
    std::uint32_t material = 0, depth = 0xFFFFFFFFu, opaque = 0xFFFFFFFFu, view_or_sampler = 0;
    std::uint32_t draw_base = 0xFFFFFFFFu, draw_stride = 0, graph_instance_base = 0xFFFFFFFFu, samples = 0;  // samples: the forward pass's count, 0 elsewhere
};
static_assert(sizeof(GpuDrawPush) == 48 && sizeof(GpuDrawPush) % 16 == 0 && sizeof(GpuDrawPush) <= rhi::kMaxPushConstantBytes, "GpuDrawPush mirrors TerrainPush and SGPush");
static_assert(offsetof(GpuDrawPush, ssao) == 4 && offsetof(GpuDrawPush, material) == 16 && offsetof(GpuDrawPush, view_or_sampler) == 28 && offsetof(GpuDrawPush, draw_base) == 32 && offsetof(GpuDrawPush, draw_stride) == 36);
[[nodiscard]] inline std::span<const std::uint8_t> push_bytes(const GpuDrawPush& p) noexcept { return {reinterpret_cast<const std::uint8_t*>(&p), sizeof p}; }
// The world terrain (terrain_cdlod.slang, manual 15 "Terrain"): drawn by jage::terrain_render with a Lit-shaped record
inline constexpr std::string_view kTerrainShader = "JAGE/Terrain";
// The terrain's holes variant: the nodes that hold a cut quad, which discard it in every pass
inline constexpr std::string_view kTerrainHolesShader = "JAGE/TerrainHoles";
[[nodiscard]] inline bool is_terrain_graph_shader(std::string_view shader) noexcept {
    return shader.starts_with("TerrainGraph:") || shader.starts_with("TerrainGraphHoles:");
}
// A graph of the vegetation domain (manual 48, "Drawing"): drawn only by the vegetation cells
[[nodiscard]] inline bool is_vegetation_graph_shader(std::string_view shader) noexcept { return shader.starts_with("VegetationGraph:"); }
[[nodiscard]] inline bool is_graph_shader(std::string_view shader) noexcept {
    return shader.starts_with("ShaderGraph:") || is_terrain_graph_shader(shader) || is_vegetation_graph_shader(shader);
}
// Lit with the ground painted from four global layers by the vertex's splat weights (TEXCOORD3): a form's program (manual 15, "Game shaders")
inline constexpr std::string_view kGroundSplatShader = "Lit/GroundSplat";
// the named globals of its block, in slot order: four textures (three slots each), then one float4 each
inline constexpr std::string_view kGroundSplatGlobals[] = {"_PtSandMap", "_PtGrassMap", "_PtJungleMap", "_PtRockMap", "_PtSandColor", "_PtGrassColor", "_PtJungleColor", "_PtRockColor",
                                                           "_PtSandMean", "_PtGrassMean", "_PtJungleMean", "_PtRockMean", "_PtTiles", "_PtBlend", "_PtShade"};
inline constexpr std::uint32_t kGroundSplatSlots = 4 * 3 + 11;
inline constexpr std::string_view kGroundSplatBlock = "$ground-splat";  // the block's own global, composed each frame from the names
enum ImpostorVariant : std::uint32_t { kImpostorBlend = 1u << 0, kImpostorParallax = 1u << 1, kImpostorSphere = 1u << 2, kImpostorEmission = 1u << 3, kImpostorMarch = 1u << 4 };
// Stochastic sampling's record words (stochastic.slang): integers below 2^24 held in floats, so every backend reads a normal number.
// The parameters: jitter and band in 7 bits each, the rotation, the scale in sixteenths (manual 15, "Stochastic sampling").
[[nodiscard]] float stochastic_word(const StochasticSettings& s) noexcept;
// The largest jitter: beyond it the fourth nearest feature point may lie outside the 3 x 3 cells the shader searches.
inline constexpr float kStochasticMaxJitter = 0.85f;
// A colour mean: rgb, 8 bits each of the square root; a data mean: rgba, 6 bits each.
[[nodiscard]] float stochastic_mean_rgb_word(const float (&mean)[4]) noexcept;
[[nodiscard]] float stochastic_mean_rgba_word(const float (&mean)[4]) noexcept;
// A terrain layer's switch with the lean its cells take out: the mean direction of its normal map (stored 0 to 1, blue 0 for a
// two-channel map) under the layer's normal scale, xy at 12 bits each.
[[nodiscard]] float stochastic_layer_word(const float (&normal_mean)[4], float normal_scale) noexcept;
inline constexpr float kStochasticFlatNormal[4] = {0.5f, 0.5f, 1, 1};
// The lean of Lit's _BumpMap at a normal scale of 1, from its mean as stored: x from red times alpha, as unpack_normal reads it, and
// none under one step of 8 bits. The shader scales it with the record's normal_scale.
[[nodiscard]] float stochastic_normal_word(const float (&normal_mean)[4]) noexcept;
// The debug view of stochastic sampling's cells (manual 15, "Debug views")
inline constexpr std::uint32_t kStochasticDebugView = 27;
// Feature bits of a Lit-family record (model, maps, keywords); Unlit and Baked Lit carry no lighting bits.
[[nodiscard]] std::uint32_t lit_material_bits(const GpuMaterial& m) noexcept;

// Whether the shader has a shadow entry point: Unlit and Baked Lit have none, the particle shaders do.
[[nodiscard]] inline bool has_shadow_caster_pass(std::uint32_t flags) noexcept { return (flags & kBakedLit) == 0 && ((flags & kUnlit) == 0 || (flags & kParticle) != 0); }
// the flags a shader name implies (MaterialStore::add applies them)
[[nodiscard]] std::uint32_t shader_flags(std::string_view shader) noexcept;
// What a material gives the temporal method (manual 15, "Temporal anti-aliasing"); Auto: Surface when opaque or cut out, Reactive when blended.
enum class TemporalResponse : std::uint8_t { Auto = 0, Surface = 1, Reactive = 2, None = 4, SurfaceReactive = 5 };
// The response a record states and its reactive scale (0 to 1, kept in 255 steps).
void set_temporal_response(GpuMaterial& m, TemporalResponse response, float reactive_scale = 1.0f) noexcept;
[[nodiscard]] TemporalResponse temporal_response(const GpuMaterial& m) noexcept;
// A material file's `lying_snow` onto its record: false keeps the lying snow off it (manual 38, "Lying snow").
bool apply_lying_snow(const core::json::Value& material, GpuMaterial& record, std::string* error = nullptr);
// What the rain leaves on a material (manual 38, "Wetness"): nothing, its film, or the film and puddles.
enum class RainWetness : std::uint8_t { None = 0, Film = 1, Full = 2 };
[[nodiscard]] std::string_view rain_wetness_name(RainWetness w) noexcept;  // "none", "film", "full"
[[nodiscard]] std::optional<RainWetness> rain_wetness_from_name(std::string_view name) noexcept;
void set_rain_wetness(GpuMaterial& record, RainWetness w) noexcept;
[[nodiscard]] RainWetness rain_wetness_of(const GpuMaterial& record) noexcept;
// A material file's `rain_wetness` onto its record.
bool apply_rain_wetness(const core::json::Value& material, GpuMaterial& record, std::string* error = nullptr);
// auto, surface, reactive, none, surface_reactive: the names a material file states
[[nodiscard]] std::string_view temporal_response_name(TemporalResponse r) noexcept;
[[nodiscard]] bool parse_temporal_response(std::string_view name, TemporalResponse& out) noexcept;
// A material file's `temporal_response` and `reactive_scale` onto its record; false with the reason when a value is not one of the key's.
bool apply_temporal_response(const core::json::Value& material, GpuMaterial& record, std::string* error = nullptr);
[[nodiscard]] float reactive_scale(const GpuMaterial& m) noexcept;
[[nodiscard]] constexpr TemporalResponse resolved_temporal_response(TemporalResponse stated, bool blended) noexcept {
    return stated == TemporalResponse::Auto ? (blended ? TemporalResponse::Reactive : TemporalResponse::Surface) : stated;
}
// A packed render state with Auto resolved, as a pipeline key holds it.
[[nodiscard]] constexpr std::uint32_t resolved_render_state(std::uint32_t packed, bool blended) noexcept {
    return (packed & ~(7u << 27)) | (static_cast<std::uint32_t>(resolved_temporal_response(static_cast<TemporalResponse>((packed >> 27) & 7u), blended)) << 27);
}
// The render state packed into GpuMaterial::render_state (manual chapter 15, "The GPU record and render states").
struct RenderState {
    bool blend = false;
    rhi::BlendFactor src_color = rhi::BlendFactor::One, dst_color = rhi::BlendFactor::Zero, src_alpha = rhi::BlendFactor::One, dst_alpha = rhi::BlendFactor::Zero;
    bool depth_write = true;
    std::uint32_t cull = 2;
    std::uint32_t ztest = 0;  // 0: the pipeline's own depth test; else 1 + the compare function (Disabled 0 ... Always 8)
    bool alpha_to_coverage = false;  // the material's alpha to coverage switch
    TemporalResponse response = TemporalResponse::Auto;  // as the record states it: a pipeline's masks of the motion and depth targets follow it
};
[[nodiscard]] std::uint32_t make_render_state(const RenderState& s) noexcept;
[[nodiscard]] RenderState unpack_render_state(std::uint32_t packed) noexcept;
// the state of a record: its render_state, or (0) opaque or alpha blend from the transparent and double-sided flags
[[nodiscard]] RenderState material_render_state(const GpuMaterial& m) noexcept;
// whether a shader declares _BlendModePreserveSpecular (Lit, Complex Lit, Simple Lit, Particles Lit)
[[nodiscard]] bool has_preserve_specular(std::string_view shader) noexcept;
// The blend factors, depth write and cull mode of a surface type, blend mode and render face (manual 15, "The GPU record and render states").
[[nodiscard]] RenderState urp_render_state(SurfaceType surface, BlendMode blend, bool preserve_specular, RenderFace face) noexcept;
// The render state of a large-world shader's pass (manual chapter 15)
[[nodiscard]] RenderState water_render_state(const struct WaterSurfaceProperties& p) noexcept;
// Opaques above RenderQueue.GeometryLast draw between the depth and colour copies.
inline constexpr std::uint32_t kOpaqueQueueCutoff = 2500;
[[nodiscard]] constexpr bool material_is_after_depth_copy(bool transparent, std::uint32_t queue) noexcept { return !transparent && queue > kOpaqueQueueCutoff; }
struct MaterialStencil {
    StencilCompare compare = StencilCompare::Disabled;
    std::uint8_t ref = 0;
    std::uint8_t read_mask = 255;
    std::uint8_t write_mask = 255;
    StencilOp pass = StencilOp::Keep, fail = StencilOp::Keep, depth_fail = StencilOp::Keep;
};
// Packs stencil pipeline state into 29 bits (0: disabled or no-op); promotes Disabled compare to Always when any write op is active.
[[nodiscard]] std::uint32_t pack_stencil_state(const MaterialStencil& s) noexcept;
[[nodiscard]] rhi::StencilState unpack_stencil_state(std::uint32_t packed) noexcept;
// The packed state's fields again (its reference is not packed: 0); pack_stencil_state of the result gives `packed` back.
[[nodiscard]] MaterialStencil unpack_material_stencil(std::uint32_t packed) noexcept;
// A stencil test that lets every fragment through: none, or one that only writes.
[[nodiscard]] bool stencil_passes_all(std::uint32_t packed) noexcept;

// A terrain layer as terrain_lit.slang's TerrainLayerData reads it.
struct GpuTerrainLayer {
    float splat_st[4] = {1, 1, 0, 0};
    float diffuse_remap_scale[4] = {1, 1, 1, 1};
    float mask_remap_offset[4] = {0, 0, 0, 0};
    float mask_remap_scale[4] = {1, 1, 1, 1};
    float metallic = 0, smoothness = 0, normal_scale = 1, smoothness_source = 2;
    float has_mask = 0;  // 1 a mask map with heights, 2 one whose heights are level
    // the layer's own samplers or its sampler_layer's; kRecordSampler: the record's
    std::uint32_t splat_sampler = 0xFFFFFFFFu, normal_sampler = 0xFFFFFFFFu, mask_sampler = 0xFFFFFFFFu;
    float specular_off = 0;  // 1: suppress direct F0 and environment specular
    // stochastic sampling (Slang's pad0 to pad2): stochastic_layer_word when the layer takes it, its diffuse mean and its mask mean
    float stochastic = 0, stochastic_diffuse_mean = 0;
    float stochastic_mask_mean = 0;  // in the world terrain's layers the mask height on their own surface (TerrainLayer::level)
};
static_assert(sizeof(GpuTerrainLayer) == 112, "GpuTerrainLayer layout");
// Heights that span no more move a painted border by at most a thirty-second of its width: such a layer counts as level.
inline constexpr float kLevelHeights = 1.0f / 16.0f;
[[nodiscard]] constexpr float mask_word(float height_span) noexcept { return height_span > kLevelHeights ? 1.0f : 2.0f; }
// One terrain layer's shader record: repeats across the terrain, the offset in tiles, each remap as offset and range.
[[nodiscard]] GpuTerrainLayer terrain_layer_record(const TerrainLayerProperties& layer, const schema::Vec2& terrain_size, bool has_mask) noexcept;

// A material asset (materials/<name>.material.json): shader name, property block, textures by property name.
struct MaterialAsset {
    std::string name;
    std::string shader = "Lit";  // Lit, ComplexLit, SimpleLit, BakedLit, Unlit, ParticlesLit, ParticlesSimpleLit, ParticlesUnlit, TerrainLit, Decal, Toon, Flat, JAGE/Water (water_material.hpp)
    SurfaceMaterialProperties surface;
    ParticleMaterialProperties particle;
    TerrainMaterialProperties terrain;
    WaterSurfaceProperties water;           // JAGE/Water
    DecalMaterialProperties decal;          // Decal: URP's decal material (decals.hpp draws it)
    SkyboxMaterial skybox;                  // Skybox: JAGE's sky materials (environment.hpp)
    std::int32_t queue = -1;                // optional render queue override (-1: shader default)
    TemporalResponse temporal_response = TemporalResponse::Auto;  // what the material gives the temporal method (manual 15, "Temporal anti-aliasing")
    float reactive_scale = 1.0f;            // 0 to 1: scales the reactive value its fragments write
    bool lying_snow = true;                 // false: the lying snow leaves it bare (manual 38, "Lying snow")
    RainWetness rain_wetness = RainWetness::Full;  // what the rain leaves on it (manual 38, "Wetness")
    std::map<std::string, std::string> textures;  // property -> texture asset path, id or "guid:<unity guid>"
    [[nodiscard]] MaterialFamily family() const noexcept { return material_family(shader); }
    [[nodiscard]] bool transparent() const noexcept;
    [[nodiscard]] bool double_sided() const noexcept;
    [[nodiscard]] MaterialStencil stencil() const noexcept;
    // The GPU record of the properties (texture indices 0, the store fills them; keywords as flags).
    [[nodiscard]] GpuMaterial record() const;
    [[nodiscard]] core::json::Value to_json() const;
    [[nodiscard]] bool from_json(const core::json::Value& v, std::string& error);
    // A model's own material (its "material:<name>" sub-asset) as Lit, as Unlit with the base colour alone; the maps are model texture references (assets/model_material.hpp).
    [[nodiscard]] static MaterialAsset from_model_material(const assets::MaterialData& m, std::string_view model_path);
    // the shader's property block and its schema type name ("UrpSurfaceMaterial", "JageWaterMaterial", ...)
    [[nodiscard]] void* properties() noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const void* properties() const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::string_view schema_type() const noexcept;
    [[nodiscard]] std::int32_t render_queue() const noexcept;  // Geometry 2000, Transparent 3000, JAGE/Water 2990
    // The texture properties its shader reads, in binding order, then any other the file names (the Inspector's texture slots).
    [[nodiscard]] std::vector<std::string> texture_slots() const;
};

class MaterialStore {
public:
    explicit MaterialStore(rhi::Device& device) : device_(device), registry_(std::make_shared<WindowRegistry>(device)) {}
    ~MaterialStore();
    // The window registry of materials, decal materials and texture draws (manual 15, "Texture windows").
    [[nodiscard]] const std::shared_ptr<WindowRegistry>& window_registry() const noexcept { return registry_; }
    // `window`: the bindless window the material's textures are placed in (kAnyWindow: the lowest window with room); texture slots key the window by the texture set.
    static constexpr std::uint32_t kAnyWindow = 0xFFFFFFFFu;
    // A handle is a record slot and the slot's generation (manual 15, "Material handles"): a removed material's handles name nothing.
    static constexpr std::uint32_t kSlotBits = 20, kSlotMask = (1u << kSlotBits) - 1u, kGenerations = 1u << (32u - kSlotBits);
    static constexpr std::uint32_t kNoMaterial = 0xFFFFFFFFu;
    [[nodiscard]] static constexpr std::uint32_t gpu_index(std::uint32_t handle) noexcept { return handle & kSlotMask; }  // the record's slot in the buffers
    [[nodiscard]] std::uint32_t handle_at(std::uint32_t slot) const noexcept { return slot < generations_.size() && static_cast<std::uint32_t>(generations_[slot]) < kGenerations ? slot | (static_cast<std::uint32_t>(generations_[slot]) << kSlotBits) : kNoMaterial; }
    // a free slot's handle is live and names the default's record copy until a new key takes the slot under that same handle
    [[nodiscard]] bool live(std::uint32_t handle) const noexcept { return live_slot(handle) != kNoMaterial; }
    [[nodiscard]] std::uint64_t stale_lookups() const noexcept { return stale_lookups_.load(std::memory_order_relaxed); }  // lookups with a removed material's handle
    [[nodiscard]] std::size_t free_count() const noexcept { return free_.size(); }
    [[nodiscard]] std::size_t retired_count() const noexcept { return retired_; }  // slots whose generations ran out: never taken again
    [[nodiscard]] bool changing_water(std::uint32_t handle) const noexcept { return water_changes_.contains(handle); }
    // JAGE/Water passes its own record (`extension`), in a 16-byte aligned extension buffer slot.
    [[nodiscard]] std::uint32_t add(std::string_view key, const GpuMaterial& record, std::string_view shader, bool transparent, bool double_sided, std::uint32_t window = kAnyWindow, std::span<const GpuTerrainLayer> terrain_layers = {}, std::uint32_t basemap_resolution = 0, const MaterialRecord* extension = nullptr, std::uint32_t stencil_state = 0, std::uint8_t stencil_ref = 0);
    // Moves every sampler field of the records from an old bindless sampler index to its new one.
    void remap_samplers(std::span<const std::array<std::uint32_t, 2>> remap);
    // The store whose samplers the records name: on a texture slots device each texture field's sampler is bound with it (Device::set_table_sampler).
    void set_sampler_source(const TextureStore* textures) noexcept { sampler_source_ = textures; }
    [[nodiscard]] std::span<const std::uint32_t> texture_sources(std::uint32_t handle) const noexcept JAGE_LIFETIMEBOUND {
        const auto index = slot_of(handle);
        if (index >= texture_sources_.size()) return {};
        return texture_sources_[index];
    }
    // Adds the textures of texture_sources whose alpha cuts the material out; none without an alpha clip.
    void cutout_sources(std::uint32_t handle, std::vector<std::uint32_t>& out) const;
    // every sampler index the records hold (GpuMaterial's sampler fields and the large-world records'), sorted, unique
    [[nodiscard]] std::vector<std::uint32_t> sampler_indices() const;
    [[nodiscard]] std::uint32_t window(std::uint32_t handle) const noexcept { const std::uint32_t s = slot_of(handle); return s < windows_.size() ? windows_[s] : 0u; }
    void set_queue(std::uint32_t handle, std::uint32_t queue) { if (const std::uint32_t s = slot_of(handle); s < records_.size() && records_[s].queue != queue) { records_[s].queue = queue; revise(s); dirty_ = constants_dirty_ = true; } }  // the draw order's queue number
    void set_stencil(std::uint32_t handle, std::uint32_t packed_state, std::uint8_t ref) {
        if (const std::uint32_t s = slot_of(handle); s < stencil_states_.size() && (stencil_states_[s] != packed_state || stencil_refs_[s] != ref)) { stencil_states_[s] = packed_state; stencil_refs_[s] = ref; revise(s); }
    }
    [[nodiscard]] std::uint32_t stencil_state(std::uint32_t handle) const noexcept { const std::uint32_t s = slot_of(handle); return s < stencil_states_.size() ? stencil_states_[s] : 0u; }
    [[nodiscard]] std::uint8_t stencil_ref(std::uint32_t handle) const noexcept { const std::uint32_t s = slot_of(handle); return s < stencil_refs_.size() ? stencil_refs_[s] : 0u; }
    [[nodiscard]] std::string_view key_of(std::uint32_t handle) const noexcept JAGE_LIFETIMEBOUND { const std::uint32_t s = slot_of(handle); return s < keys_.size() ? keys_[s] : std::string_view{}; }
    [[nodiscard]] std::uint64_t order_of(std::uint32_t handle) const noexcept { const std::uint32_t s = slot_of(handle); return s < orders_.size() ? orders_[s] : 0u; }  // the opaque order's key: fnv1a64 of the key unless set_order gave another
    void set_order(std::uint32_t handle, std::uint64_t order) { if (const std::uint32_t s = live_slot(handle); s < orders_.size() && orders_[s] != order) { orders_[s] = order; queue_cull(s); } }
    [[nodiscard]] std::uint64_t revision(std::uint32_t handle) const noexcept { const std::uint32_t s = slot_of(handle); return s < revisions_.size() ? revisions_[s] : 0u; }  // changes when the stored record changes
    [[nodiscard]] std::uint64_t shadow_hash(std::uint32_t handle) const noexcept;  // hash of shadow-affecting fields so shading-only edits keep cached shadows
    [[nodiscard]] std::uint32_t find(std::string_view key) const noexcept;
    // Forgets a material: its record becomes the default's, its handles name nothing, its slot goes to the next new key; false for an unknown key or the default.
    bool remove(std::string_view key);
    [[nodiscard]] std::size_t live_count() const noexcept { return by_key_.size(); }  // keyed materials, the default among them
    [[nodiscard]] const GpuMaterial* record(std::uint32_t handle) const noexcept JAGE_LIFETIMEBOUND { const std::uint32_t s = slot_of(handle); return s < records_.size() ? &records_[s] : nullptr; }
    [[nodiscard]] std::string_view shader_of(std::uint32_t handle) const noexcept JAGE_LIFETIMEBOUND { const std::uint32_t s = slot_of(handle); return s < shaders_.size() ? shaders_[s] : std::string_view{}; }
    [[nodiscard]] bool transparent(std::uint32_t handle) const noexcept { const std::uint32_t s = slot_of(handle); return s < records_.size() && (records_[s].flags & kTransparent) != 0; }
    [[nodiscard]] bool double_sided(std::uint32_t handle) const noexcept { const std::uint32_t s = slot_of(handle); return s < records_.size() && (records_[s].flags & kDoubleSided) != 0; }
    [[nodiscard]] bool depth_normals(std::uint32_t handle) const noexcept { const std::uint32_t s = slot_of(handle); return s >= records_.size() || (records_[s].features & GpuMaterial::kFeatureNoDepthNormals) == 0; }
    [[nodiscard]] std::size_t count() const noexcept { return records_.size(); }  // slots: handle_at(0 .. count - 1) names each slot's occupant
    // Uploads the records when they changed; returns the buffer (storage, bindless not needed).
    [[nodiscard]] rhi::BufferHandle buffer();
    // The records at kConstantStride bytes each, bound per draw at the material's offset (Lit in the low profile).
    static constexpr std::uint32_t kConstantStride = 512;  // a multiple of 256: D3D12's and the console's constant-buffer offset alignment
    [[nodiscard]] rhi::BufferHandle constant_buffer();
    // the terrain layer records of every terrain material (storage; one default record when there are none)
    [[nodiscard]] rhi::BufferHandle terrain_layer_buffer();
    // the large-world records (gMaterialExtensions, read as float4 rows; 16 zero bytes when there are none)
    [[nodiscard]] rhi::BufferHandle extension_buffer();
    // Overwrites bytes of a material's own record in place, no texture or sampler field among them; false without a record or past its end.
    bool set_extension_bytes(std::uint32_t handle, std::uint32_t byte_offset, std::span<const std::uint8_t> bytes);
    [[nodiscard]] std::span<const std::uint8_t> extensions() const noexcept JAGE_LIFETIMEBOUND { return extensions_; }
    [[nodiscard]] std::span<const GpuTerrainLayer> terrain_layers() const noexcept JAGE_LIFETIMEBOUND { return terrain_layers_; }
    // Terrain base maps: albedo and smoothness in RGBA8, metallic in R8 at a quarter of the size.
    // `material`, `source` (handles): the material and the record the bake draws with, the material's without the base map targets; texture slots key its window by its own textures.
    struct BasemapBake { std::array<rhi::ResourceState, 2> states{rhi::ResourceState::Common, rhi::ResourceState::Common}; bool done = false; };  // set by the graph that draws it, also while another thread adds materials
    struct Basemap { std::uint32_t material = 0; rhi::TextureHandle albedo, metallic; std::uint32_t resolution = 0; std::shared_ptr<BasemapBake> bake = std::make_shared<BasemapBake>(); bool distance_restored = false; float saved_basemap_distance = 1000.0f; std::uint32_t source = 0xFFFFFFFFu; };
    [[nodiscard]] std::vector<Basemap>& basemaps() noexcept JAGE_LIFETIMEBOUND { return basemaps_; }
    void restore_basemap_distance(std::uint32_t material, float distance) { if (const std::uint32_t s = slot_of(material); s < records_.size()) { records_[s].basemap_distance = distance; revise(s); dirty_ = constants_dirty_ = true; } }
    [[nodiscard]] std::uint32_t default_material() { return handle_at(default_); }
    void ensure_default();
    // Shader graph material (manual chapter 21): record plus property block; `texture_words` index bindless texture ids.
    [[nodiscard]] std::uint32_t add_graph(std::string_view key, const GpuMaterial& record, std::string_view shader, bool transparent, bool double_sided, std::span<const std::uint32_t> block_words, std::span<const std::uint32_t> texture_words, std::span<const GpuTerrainLayer> terrain_layers = {}, std::uint32_t window_hint = kAnyWindow, std::span<const std::uint32_t> sampler_state_words = {}, std::uint32_t stencil_state = 0, std::uint8_t stencil_ref = 0);
    [[nodiscard]] std::span<const std::uint32_t> graph_upload_words();
    [[nodiscard]] rhi::BufferHandle graph_property_buffer();  // storage, float4 per slot (one zero slot when there are none)
    // Words of a graph material's property block from word `first` of it; false: no such block or past its end.
    bool set_graph_words(std::uint32_t index, std::uint32_t first, std::span<const std::uint32_t> words);
    [[nodiscard]] std::span<const std::uint32_t> graph_block_words(std::uint32_t index) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::span<const std::uint32_t> graph_texture_words(std::uint32_t index) const noexcept JAGE_LIFETIMEBOUND;
    // block-relative words of a graph material's Sampler State slots
    [[nodiscard]] std::span<const std::uint32_t> graph_sampler_state_words(std::uint32_t index) const noexcept JAGE_LIFETIMEBOUND;
    struct BaseMapRef { std::string key; bool blends_premultiplied = false; };
    struct GraphTextureRef { std::uint32_t word = 0; std::uint32_t fallback_index = 0; std::string key; rhi::TextureType expected_type = rhi::TextureType::Texture2D; };
    void set_base_map_ref(std::uint32_t index, BaseMapRef ref);
    void set_graph_texture_refs(std::uint32_t index, std::vector<GraphTextureRef> refs);
    void refresh_texture(std::string_view key, TextureStore& textures);
    void set_graph_layout(std::uint32_t index, std::shared_ptr<const GraphMaterialLayout> layout);
    struct GlobalTextureRead { std::string name; std::uint32_t word = 0, slots = 1; };  // a global texture property, its block word
    // the global textures a graph reads: their names on every device, on texture slots also in its window (manual 15)
    void set_global_texture_reads(std::uint32_t index, std::vector<GlobalTextureRead> reads);
    [[nodiscard]] const GraphMaterialLayout* graph_layout(std::uint32_t index) const noexcept JAGE_LIFETIMEBOUND;
    void copy_graph_variants(std::uint32_t from, std::uint32_t to);
    [[nodiscard]] std::span<const std::uint32_t> graph_properties() const noexcept JAGE_LIFETIMEBOUND { return graph_words_; }
    [[nodiscard]] std::uint64_t global_revision() const noexcept { return global_revision_; }
    [[nodiscard]] std::uint64_t graph_version() const noexcept { return graph_version_; }
    // The generated program of a graph shader name ("ShaderGraph:<hash>", "TerrainGraph:<hash>", "TerrainGraphHoles:<hash>").
    struct GraphShader {
        std::string source_path;
        std::uint32_t requirements = 0;
        std::string label;
        shadergraph::ShaderDomain domain = shadergraph::ShaderDomain::Mesh;
        std::array<std::uint32_t, 4> units{13, 0, 0, 1};
        std::vector<rhi::TextureType> texture_types{};
        std::array<bool, 4> sampler_texture_types{true, true, true, true};
    };
    void set_graph_shader(std::string shader, GraphShader info) {
        const auto it = graph_shaders_.find(shader);
        const bool had = it != graph_shaders_.end() && (it->second.requirements & shadergraph::kNeedsTerrainSample) != 0u;
        const bool has = (info.requirements & shadergraph::kNeedsTerrainSample) != 0u;
        ++graph_serial_;
        cull_graphs_.push_back(std::hash<std::string_view>{}(shader));
        if (it == graph_shaders_.end()) graph_shaders_.emplace(std::move(shader), std::move(info));
        else it->second = std::move(info);
        if (!had && has) ++terrain_sample_shaders_;
        else if (had && !has && terrain_sample_shaders_ != 0u) --terrain_sample_shaders_;
    }
    [[nodiscard]] const GraphShader* graph_shader(std::string_view shader) const noexcept JAGE_LIFETIMEBOUND { const auto it = graph_shaders_.find(shader); return it == graph_shaders_.end() ? nullptr : &it->second; }
    [[nodiscard]] std::uint64_t graph_serial() const noexcept { return graph_serial_; }  // changes with every set_graph_shader
    [[nodiscard]] std::uint32_t terrain_sample_shaders() const noexcept { return terrain_sample_shaders_; }
    // Texture slots (manual 42): the sampled terrain's layer array, colour map and image, each with its sampler, as table indices of
    // any window; a mesh material whose graph reads the sample takes them into its own window.
    void set_terrain_sample_textures(const std::array<std::uint32_t, 6>& textures);

    // Global properties (manual chapter 21): global_slot gives the first slot index, allocating `slots` on first use.
    [[nodiscard]] std::uint32_t global_slot(std::string_view name, std::uint32_t slots, std::span<const std::uint32_t> initial = {});
    void set_global(std::string_view name, std::span<const std::uint32_t> words);  // words rounded up to whole slots
    void clear_global(std::string_view name);  // back to the default the graph that reads it gives, 0 without one
    void mark_global_texture(std::string_view name);  // marks word 1 of the named global slot as a bindless sampler index
    // The global textures the program of material `index` reads (a graph's global texture properties, the ground splat form's maps).
    [[nodiscard]] std::span<const std::string> material_global_names(std::uint32_t handle) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::span<const std::uint32_t> global_words(std::string_view name) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::optional<std::uint32_t> find_global_slot(std::string_view name, std::uint32_t min_slots = 1) const noexcept;
    // Storage, float4 per slot: slot 0 the distance to the last frame's table behind this one as a number (0: no value changed), then the values.
    [[nodiscard]] rhi::BufferHandle graph_global_buffer();
    void step_globals();  // a frame of the frame camera begins: the values it kept become the last frame's
    void keep_globals();  // the frame camera draws with the values as they are
    [[nodiscard]] bool globals_step() const { return last_globals_.words != global_words_; }  // a value differs from the last frame's
    void recompose_form_globals() noexcept { composed_revision_ = 0; }  // a new form record takes the globals at the next frame
    void compose_form_globals();  // the Lit/GroundSplat block and the palette forms' world grade from their named globals, when one changed
    void set_global_keyword(std::string_view name, int value);
    [[nodiscard]] int global_keyword(std::string_view name, int fallback) const noexcept;
    [[nodiscard]] const std::map<std::string, int, std::less<>>& global_keywords() const noexcept JAGE_LIFETIMEBOUND { return global_keywords_; }
    // `select` gives the variant's shader name for the global keywords; refresh_graph_variants: true when one changed.
    using GraphVariantFn = std::function<std::string(MaterialStore&)>;
    struct KeywordDomain { std::string name; int values = 2, fallback = 0; };  // a global keyword of a graph: 0..values-1, `fallback` while unset
    void set_graph_variants(std::uint32_t material, GraphVariantFn select, std::vector<KeywordDomain> domains) {
        if (const std::uint32_t s = slot_of(material); s < records_.size()) { graph_variants_[s] = std::move(select); graph_variant_domains_[s] = std::move(domains); graph_variant_names_.erase(s); ++shader_departures_; }
    }
    // Changes when a material leaves a graph shader or its keyword variants change: the graph programs no material names may go.
    [[nodiscard]] std::uint64_t shader_departures() const noexcept { return shader_departures_; }
    // Every graph shader name a material draws with or a keyword selection of it already made, sorted and unique; it makes none.
    [[nodiscard]] std::vector<std::string> graph_shaders_in_use() const;
    bool refresh_graph_variants();
    // The shader names of every global keyword combination of every graph material (the shader census); the drawn selection stays.
    [[nodiscard]] std::vector<std::string> graph_variant_shaders();
    [[nodiscard]] std::vector<std::pair<std::uint32_t, std::string>> graph_variant_material_shaders();

    // Diffusion profiles and their 8 slots (manual 15, "Skin shading"); updating a bound profile refreshes every material record using it.
    void bind_diffusion_profile(std::string_view key, const DiffusionProfile& profile, TextureStore* textures = nullptr);
    void bind_diffusion_profile_alias(std::string_view alias, std::string_view canonical) { diffusion_.bind_alias(alias, canonical); }
    [[nodiscard]] const DiffusionProfile* known_diffusion_profile(std::string_view key) const noexcept JAGE_LIFETIMEBOUND { return diffusion_.find_known(key); }
    [[nodiscard]] bool acquire_diffusion_slot(std::string_view key, const DiffusionProfile& profile, std::uint32_t& out_slot, std::string_view material_key, TextureStore* textures = nullptr);
    void set_skin_profile_slot(std::uint32_t index, std::string_view profile_key, std::int8_t slot);
    void release_skin_slot(std::uint32_t handle);
    void release_skin_slot_by_key(std::string_view material_key);
    [[nodiscard]] const DiffusionProfileSlot* diffusion_profile_slot(std::uint32_t slot) const noexcept JAGE_LIFETIMEBOUND { return diffusion_.slot(slot); }
    [[nodiscard]] std::uint32_t diffusion_profile_count() const noexcept { return diffusion_.slot_count(); }
    [[nodiscard]] std::uint32_t skin_lookup_texture() const noexcept { return diffusion_.lookup_texture(); }
    [[nodiscard]] std::uint32_t skin_lookup_sampler() const noexcept { return diffusion_.lookup_sampler(); }
    [[nodiscard]] std::span<const std::uint8_t> skin_lookup_pixels() const noexcept JAGE_LIFETIMEBOUND { return diffusion_.lookup_pixels(); }
    void sync_skin_lookup(TextureStore& textures) { diffusion_.sync_lookup(textures); }
private:
    friend class Renderer;
    struct WaterChange {
        GpuMaterial record;
        std::vector<std::uint8_t> bytes;
        bool seen = false, asked = false, ready = false;
    };
    std::unordered_map<std::uint32_t, WaterChange> water_changes_;
    bool hold_water_ = false, water_pending_ = false;
    void begin_water_changes(bool threaded);
    // the live slot of a handle, else kNoMaterial; `slot_of` counts a removed material's handle as a stale lookup
    [[nodiscard]] std::uint32_t live_slot(std::uint32_t handle) const noexcept {
        const std::uint32_t s = handle & kSlotMask;
        return s < generations_.size() && static_cast<std::uint32_t>(generations_[s]) == (handle >> kSlotBits) ? s : kNoMaterial;
    }
    [[nodiscard]] std::uint32_t slot_of(std::uint32_t handle) const noexcept {
        const std::uint32_t s = live_slot(handle);
        if (s == kNoMaterial && (handle & kSlotMask) < generations_.size()) stale_lookups_.fetch_add(1, std::memory_order_relaxed);
        return s;
    }
    std::vector<std::uint16_t> generations_;  // per slot; kGenerations: retired
    mutable std::atomic<std::uint64_t> stale_lookups_{0};
    std::size_t retired_ = 0;
    void drop_skin_slot(std::uint32_t index);
    std::map<std::string, std::pair<std::uint32_t, std::uint32_t>, std::less<>> globals_;  // name -> first slot, slots
    std::map<std::string, std::vector<std::uint32_t>, std::less<>> global_initials_;  // the defaults of the globals a graph reads
    std::set<std::string, std::less<>> global_texture_names_;
    std::map<std::uint32_t, std::vector<std::string>> material_global_names_;  // material index -> the global textures its program reads
    std::vector<std::uint32_t> global_words_ = std::vector<std::uint32_t>(4, 0u);  // slot 0 heads the table
    struct GlobalTable {
        std::vector<std::uint32_t> words;
        std::map<std::string, std::pair<std::uint32_t, std::uint32_t>, std::less<>> runs;  // globals_ of that frame: a longer run moves to the end
    };
    GlobalTable kept_globals_, last_globals_;  // of the frame camera's newest frame, and of the one before the frame it draws
    struct OutgrownRun { std::string name; std::uint32_t first = 0, slots = 0; };
    std::vector<OutgrownRun> outgrown_;  // places a global left for a longer run: the materials built before read them
    rhi::BufferHandle global_buffer_;
    bool global_dirty_ = true;
    std::uint64_t global_revision_ = 1, composed_revision_ = 0;  // set_global calls; the ground splat block composed at
    std::map<std::string, int, std::less<>> global_keywords_;
    std::uint64_t global_keyword_version_ = 0, selected_version_ = 0;
    std::map<std::uint32_t, GraphVariantFn> graph_variants_;
    std::map<std::uint32_t, std::vector<KeywordDomain>> graph_variant_domains_;
    rhi::Device& device_;
    // a graph texture read with a Sampler State's sampler: block-relative words and, on texture slots, the twin index
    struct GraphTwin { std::uint32_t texture_word = 0, sampler_word = 0, sampler = 0, index = 0; bool operator==(const GraphTwin&) const = default; };
    [[nodiscard]] static std::vector<GraphTwin> graph_twin_requests(std::span<const std::uint32_t> words, std::span<const std::uint32_t> texture_words, std::span<const std::uint32_t> sampler_words);
    std::uint32_t place(GpuMaterial& record, std::uint32_t window, std::vector<std::uint32_t*> extra_fields, std::uint32_t& held, std::vector<std::uint32_t>& sources, std::span<GraphTwin> graph_twins = {}, std::string_view key = {}, const GraphShader* graph = nullptr);
    void hold(std::uint32_t index, std::uint32_t held, std::vector<std::uint32_t> sources);  // the slot's registry hold becomes `held`, its old one dropped
    std::shared_ptr<WindowRegistry> registry_;
    std::vector<GpuMaterial> records_;
    std::vector<std::uint32_t> windows_;
    std::vector<std::vector<std::uint32_t>> texture_sources_;
    std::unordered_map<std::uint32_t, std::set<std::uint32_t>> texture_materials_;
    std::vector<std::uint32_t> held_;  // per material: the window it holds in the registry, kAnyWindow none
    std::vector<std::uint64_t> revisions_;
    std::vector<std::uint32_t> cull_changes_;
    std::vector<std::uint8_t> cull_queued_;
    std::vector<std::uint64_t> cull_graphs_;
    void queue_cull(std::size_t slot) {
        if (slot >= cull_queued_.size()) cull_queued_.resize(slot + 1);
        if (cull_queued_[slot] == 0) {
            cull_queued_[slot] = 1;
            cull_changes_.push_back(static_cast<std::uint32_t>(slot));
        }
    }
    void revise(std::size_t slot) {
        ++revisions_[slot];
        queue_cull(slot);
    }
    std::vector<std::string> shaders_;
    std::vector<std::string> keys_;
    std::vector<std::uint64_t> orders_;  // per slot: order_of
    std::vector<std::string> skin_profile_keys_;
    std::vector<std::int8_t> skin_profile_slots_;
    DiffusionProfileStore diffusion_;
    std::vector<std::uint32_t> stencil_states_;
    std::vector<std::uint8_t> stencil_refs_;
    std::vector<GpuTerrainLayer> terrain_layers_;
    std::vector<std::array<std::uint32_t, 3>> layer_twins_;  // per layer on texture slots: the index of its splat, normal and mask array with its own sampler (0: the record's)
    std::vector<std::uint8_t> extensions_;
    std::vector<std::uint32_t> extension_slots_;  // per material: the bytes of its slot in extensions_ (0: none)
    std::vector<std::vector<std::uint32_t>> extension_samplers_;  // per material: the byte offsets of its record's sampler fields
    std::vector<std::vector<std::array<std::uint32_t, 2>>> extension_pairs_;  // per material: the byte offsets of a texture field and its sampler field
    const TextureStore* sampler_source_ = nullptr;
    std::uint32_t pair_table_samplers(std::uint32_t index);  // the material's distinct textures
    void slot_limit_error(std::string_view key, std::uint32_t textures);
    [[nodiscard]] std::uint32_t slot_limit_reached(std::string_view key);  // an Error; kNoMaterial
    void pair_global_sampler(std::string_view name);
    std::vector<Basemap> basemaps_;
    void attach_bake_source(std::uint32_t material);  // the base map bake's own record of a terrain material, keyless
    void release_slot(std::uint32_t index);  // a slot becomes the default's record and free
    std::map<std::string, std::uint32_t, std::less<>> by_key_;
    std::set<std::uint32_t> free_;  // removed slots, the lowest taken first
    std::uint32_t take_free_slot(std::string_view key);  // a removed slot for a new key, else records_.size()
    void drop_extension(std::uint32_t index);
    void set_material_global_names(std::uint32_t handle, std::vector<std::string> names);
    void drop_graph(std::uint32_t index);
    rhi::BufferHandle buffer_, layer_buffer_, extension_buffer_, constant_buffer_;
    std::size_t uploaded_ = 0;
    std::uint32_t default_ = 0;
    bool dirty_ = true, layers_dirty_ = true, extensions_dirty_ = true, constants_dirty_ = true;
    std::vector<std::uint32_t> graph_words_;
    std::vector<std::uint32_t> graph_slot_words_;
    std::uint64_t graph_slot_version_ = 0;
    std::map<std::uint32_t, std::pair<std::uint32_t, std::uint32_t>> graph_blocks_;  // material index -> first word and word count of its property block
    std::map<std::uint32_t, std::vector<std::uint32_t>> graph_samplers_;  // material index -> the words of graph_words_ that hold its texture samplers
    std::map<std::uint32_t, std::vector<std::uint32_t>> graph_texture_words_;  // material index -> block-relative texture handle word offsets
    std::map<std::uint32_t, std::vector<std::uint32_t>> graph_sampler_states_;  // material index -> block-relative Sampler State words
    std::map<std::uint32_t, std::vector<GraphTwin>> graph_twins_;
    std::map<std::string, std::string, std::less<>> twin_warnings_;
    std::map<std::uint32_t, BaseMapRef> base_map_refs_;  // material index -> _BaseMap texture key for late render-texture refresh
    std::map<std::uint32_t, std::vector<GraphTextureRef>> graph_texture_refs_;  // material index -> graph texture slots for late render-texture refresh
    std::map<std::uint32_t, std::shared_ptr<const GraphMaterialLayout>> graph_layouts_;  // material index -> declared graph property layout
    struct GlobalReads { std::vector<GlobalTextureRead> reads; std::vector<std::uint32_t> slots, primaries, aliases, samplers; bool ground = false; };
    std::map<std::uint32_t, GlobalReads> global_reads_;  // texture slots: material -> its global textures
    void place_global_reads(std::uint32_t index);
    void write_global_reads(GlobalReads& g);
    void compose_ground_splat(std::span<std::uint32_t> out, const std::uint32_t* aliases) const;
    std::map<std::string, GraphShader, std::less<>> graph_shaders_;
    std::uint64_t graph_serial_ = 0;
    std::uint32_t terrain_sample_shaders_ = 0;
    std::array<std::uint32_t, 6> terrain_sample_textures_{};
    void take_terrain_sample_textures(GpuMaterial& record, std::string_view shader) const;
    rhi::BufferHandle graph_buffer_;
    bool graph_dirty_ = true;
    std::uint64_t graph_version_ = 1;
    std::uint64_t shader_departures_ = 0;
    std::map<std::uint32_t, std::vector<std::string>> graph_variant_names_;  // material index -> the variant names its selection gave so far
    void note_variant_name(std::uint32_t index, const std::string& name);
    void note_shader_leaves(std::uint32_t index, std::string_view next) noexcept { if (index < shaders_.size() && shaders_[index] != next && is_graph_shader(shaders_[index])) ++shader_departures_; }
};

// Loads a texture reference ("textures/x.png", an asset id, "guid:<unity guid>") into an intermediate image; false when it cannot.
using MaterialTextureLoader = std::function<bool(const std::string& reference, assets::Image& out)>;
// Called when a material lookup (texture slot or shader graph) cannot resolve or read its referenced asset.
using MaterialAssetMissing = std::function<void(std::string_view slot, std::string_view reference)>;
// A texture's import settings; without them the import defaults (Box mips to 1x1, Bilinear, Aniso 1, Repeat).
struct MaterialTextureImport {
    assets::MipSettings mips;
    bool normal_map = false;
    // the colour space the texture samples in (Unity's sRGBTexture): 1 sRGB, 0 linear, -1 unknown (the property decides)
    std::int8_t srgb = -1;
    assets::SamplerSettings sampler;  // the texture's sampler state (filter mode, aniso level, mip bias, wrap modes)
    std::uint32_t max_size = 0;       // the desktop profile's Max Size (assets::TextureFormatSettings); 0: the image's size
    assets::TextureCompression compression = assets::TextureCompression::Normal;
    assets::TextureRole role = assets::TextureRole::Color;
};
using MaterialTextureImportLoader = std::function<bool(const std::string& reference, MaterialTextureImport& out)>;
// Colour maps narrow 16-bit images to 8-bit and refuse float images naming property, file and format; data maps follow assets::texture_precision_format.
[[nodiscard]] bool prepare_material_image(assets::Image& img, bool is_color, assets::TextureRole role, assets::TextureCompression compression, std::string_view property, std::string_view reference, std::string& issue, bool rgb_normal = false, bool narrow_height = false);
// Channels readable from a GPU texture format (1 for single-channel, 2 for two-channel, 4 otherwise).
[[nodiscard]] int texture_format_channels(rhi::Format format) noexcept;
// Finds an existing entry for `reference` with at least `min_channels`, or writes the key under which to store a wider upload.
[[nodiscard]] std::uint32_t find_material_texture(const TextureStore& textures, const std::string& reference, int min_channels, std::string& store_key);
// A material texture image with the mip chain its import settings ask for (the import defaults without them).
[[nodiscard]] std::uint32_t add_material_image(TextureStore& textures, const std::string& reference, const assets::Image& img, const MaterialTextureImportLoader& load_import, bool normal_map = false, std::string_view store_key = {});
// The store's derivation of a material texture (TextureStore::set_derived_source); sets `pack_error` when a built pack lacks or corrupts a required material blob.
[[nodiscard]] std::uint32_t add_derived_texture(TextureStore& textures, const std::string& reference, bool srgb, bool normal, bool rgb_normal, bool from_material, bool& pack_error, std::string& error, bool height = false, std::string_view store_key = {}, bool* by_path_refused = nullptr);
[[nodiscard]] std::uint32_t add_derived_texture(TextureStore& textures, const std::string& reference, bool srgb, bool normal, bool rgb_normal = false);
// The sampler state of a texture reference's import settings (the import defaults without them).
[[nodiscard]] assets::SamplerSettings imported_sampler(const std::string& reference, const MaterialTextureImportLoader& load_import);
// Loads a texture file (.texture: 2D, 3D or cube texels with their sampler state); false when the reference names none.
using MaterialTextureAssetLoader = std::function<bool(const std::string& reference, assets::TextureFile& out)>;
// The colour space of a loaded picture that is not floating point (manual chapter 10); its pixels come from assets::read_texture_pixels.
void apply_texture_settings(assets::Image& img, const core::json::Value& settings);
// The material-side import settings (mips, normal role, colour space, sampler, desktop Max Size); false on a malformed key.
[[nodiscard]] bool texture_import_from_settings(const core::json::Value& settings, MaterialTextureImport& out);
// Reads a .texture file for a loader; one that does not read is a warning naming the file and its defect.
[[nodiscard]] bool load_texture_file(const std::string& path, assets::TextureFile& out);
// A .texture file's import settings for a loader: its header's sampler state; silent, load_texture_file names a bad file.
[[nodiscard]] bool texture_file_import(const std::string& path, MaterialTextureImport& out);
// Resolves whether a texture reference names an existing asset without reading or decoding image bytes.
using MaterialTextureResolver = std::function<bool(const std::string& reference)>;
// Lit texture-dependent variant bits (kLitNormalMap, kLitParallax, kLitMaps, kLitDetail) derived from present, resolvable texture references.
[[nodiscard]] std::uint32_t material_texture_variant_flags(const MaterialAsset& asset, const MaterialTextureResolver& resolves = {});
// Adds a material asset to the stores; `issues` names textures that do not load (they read as the property's default).
// When `census_only` is true, no GPU textures are uploaded and texture-dependent Lit variant bits come from `material_texture_variant_flags`.
[[nodiscard]] std::uint32_t add_material_asset(MaterialStore& materials, TextureStore& textures, std::string_view key, const MaterialAsset& asset, const MaterialTextureLoader& load, std::vector<std::string>& issues, const MaterialTextureAssetLoader& load_asset = {}, const MaterialTextureImportLoader& load_import = {}, const MaterialAssetMissing& on_missing = {}, bool force_terrain_fallback = false, const MaterialTextureResolver& resolves = {}, bool census_only = false);
// whether a texture property holds colour (sRGB) data: base, emission and terrain layer maps
[[nodiscard]] bool material_texture_is_color(std::string_view property) noexcept;
// What of a model material Lit approximates: a sampled map on a second UV set, a texture rotation, a map whose transform is not the first map's.
[[nodiscard]] std::vector<std::string> model_material_issues(const assets::MaterialData& m);

// The engine's built-in textures by reference ("builtin:Default-Particle", a soft round particle); false otherwise.
[[nodiscard]] bool unity_builtin_texture(std::string_view reference, assets::Image& out);
// a URP shader's library twin by its Unity name ("Universal Render Pipeline/Lit" is "Lit"), and back; empty for another
[[nodiscard]] std::string_view urp_library_shader(std::string_view unity_name) noexcept;
[[nodiscard]] std::string_view urp_unity_shader(std::string_view library_name) noexcept;

}  // namespace jage::renderer
