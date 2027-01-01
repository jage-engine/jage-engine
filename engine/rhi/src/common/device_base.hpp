#pragma once
// Shared backend machinery: handle pools, deferred destruction, bindless tables, pipeline cache paths, validation.
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstdint>
#include <span>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jage/rhi/device_class.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"
#include "common/external_faults.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/staging_pages.hpp"

namespace jage::rhi {

// Buffer slots shared by the parameter block, push block and bindless tables; Metal places vertex streams above.
constexpr std::uint32_t kParameterSlotLimit = 24;
// Texture slots: Metal texture indices, D3D12 t registers and u registers plus 64, Vulkan set-0 bindings.
constexpr std::uint32_t kParameterTextureSlotLimit = 128;

void note_pipeline_failure() noexcept;
// A backend calls this right before its driver makes or loads a pipeline: where a held make waits (pipeline_faults).
void pipeline_make_point();
// The same right before a flush of the pipeline cache writes.
void pipeline_store_point();
namespace pipeline_faults {
// Process-wide, the first make on any thread takes it: the next pipeline make of any device waits at its driver call until release_held_make.
void hold_next_make() noexcept;
// Whether a make waits at the hold now.
[[nodiscard]] bool make_held() noexcept;
// Lets a held make go on and drops a hold no make took yet.
void release_held_make();
// The same three for the next flush of a pipeline cache that has something to write.
void hold_next_store() noexcept;
[[nodiscard]] bool store_held() noexcept;
void release_held_store();
}  // namespace pipeline_faults
// A backend's pipeline create passes its result through this, which counts a failure.
inline PipelineHandle counted_pipeline(PipelineHandle h) noexcept {
    if (!h.valid()) note_pipeline_failure();
    return h;
}

// "create_graphics_pipeline sky" for an Error text, "create_graphics_pipeline" when the object has no name.
inline std::string call_on(std::string_view call, std::string_view name) {
    std::string text(call);
    if (!name.empty()) text.append(" ").append(name);
    return text;
}

// A description and the name it views: the view follows the string through every copy and move into a pool slot.
template <typename Desc>
struct NamedDesc {
    Desc desc{};
    std::string name;
    NamedDesc() = default;
    NamedDesc(const NamedDesc& o) : desc(o.desc), name(o.name) { desc.name = name; }
    NamedDesc(NamedDesc&& o) noexcept : desc(o.desc), name(std::move(o.name)) { desc.name = name; o.desc.name = {}; }
    NamedDesc& operator=(const NamedDesc& o) {
        if (this != &o) { desc = o.desc; name = o.name; desc.name = name; }
        return *this;
    }
    NamedDesc& operator=(NamedDesc&& o) noexcept {
        if (this != &o) { desc = o.desc; name = std::move(o.name); desc.name = name; o.desc.name = {}; }
        return *this;
    }
    ~NamedDesc() = default;
};

template <typename T>
class Pool {
public:
    struct Slot { T item{}; std::uint32_t generation = 1; bool alive = false, retired = false; };
    Handle allocate(T&& item) {
        std::lock_guard lock(mutex_);
        std::uint32_t index;
        if (!free_.empty()) { index = free_.back(); free_.pop_back(); }
        else { index = static_cast<std::uint32_t>(slots_.size()); slots_.emplace_back(); }
        Slot& s = slots_[index];
        s.item = std::move(item);
        s.alive = true;
        return Handle{index, s.generation};
    }
    // Marks the slot dead and returns the item for release; the slot is reused only after `recycle`.
    T* retire(Handle h) JAGE_LIFETIMEBOUND {
        std::lock_guard lock(mutex_);
        if (!check(h)) return nullptr;
        slots_[h.index].alive = false;
        slots_[h.index].retired = true;
        return &slots_[h.index].item;
    }
    void recycle(Handle h) { recycle_with(h, [](T&) {}); }
    template <typename Fn> void recycle_with(Handle h, Fn&& fn) {
        std::lock_guard lock(mutex_);
        if (h.index >= slots_.size() || slots_[h.index].alive) return;
        Slot& s = slots_[h.index];
        fn(s.item);
        if (++s.generation == 0) s.generation = 1;
        s.item = T{};
        s.retired = false;
        free_.push_back(h.index);
    }
    T* get(Handle h) noexcept JAGE_LIFETIMEBOUND {
        std::lock_guard lock(mutex_);
        return check(h) ? &slots_[h.index].item : nullptr;
    }
    const T* get(Handle h) const noexcept JAGE_LIFETIMEBOUND {
        std::lock_guard lock(mutex_);
        return check(h) ? &slots_[h.index].item : nullptr;
    }
    // The item alive or destroyed and not recycled yet: a device that runs its lists after submit still reads it.
    T* get_held(Handle h) noexcept JAGE_LIFETIMEBOUND {
        std::lock_guard lock(mutex_);
        if (h.generation == 0 || h.index >= slots_.size() || slots_[h.index].generation != h.generation) return nullptr;
        return slots_[h.index].alive || slots_[h.index].retired ? &slots_[h.index].item : nullptr;
    }
    bool alive(Handle h) const noexcept { std::lock_guard lock(mutex_); return check(h); }
    std::size_t live_count() const noexcept {
        std::lock_guard lock(mutex_);
        std::size_t n = 0;
        for (const Slot& s : slots_) if (s.alive) ++n;
        return n;
    }
    template <typename Fn> void each_held(Fn&& fn) const {  // every item alive or retired and not recycled yet
        std::lock_guard lock(mutex_);
        for (const Slot& s : slots_) if (s.alive || s.retired) fn(s.item, s.alive);
    }
    // Empties the pool and destroys no item: what they hold stays to the end of the process.
    void leave() {
        std::lock_guard lock(mutex_);
        (void)new std::deque<Slot>(std::move(slots_));
        slots_.clear();
        free_.clear();
    }
    template <typename Fn> void each_alive(Fn&& fn) {
        std::lock_guard lock(mutex_);
        for (std::size_t i = 0; i < slots_.size(); ++i) if (slots_[i].alive) fn(Handle{static_cast<std::uint32_t>(i), slots_[i].generation}, slots_[i].item);
    }

private:
    bool check(Handle h) const noexcept {
        return h.generation != 0 && h.index < slots_.size() && slots_[h.index].alive && slots_[h.index].generation == h.generation;
    }
    mutable std::mutex mutex_;
    std::deque<Slot> slots_;  // stable addresses: command lists hold item pointers across creates (deque never relocates on growth)
    std::vector<std::uint32_t> free_;
};

class IndexAllocator {
public:
    void reset(std::uint32_t capacity) { capacity_ = capacity; next_ = 0; free_.clear(); }
    std::uint32_t allocate() {
        std::lock_guard lock(mutex_);
        if (!free_.empty()) { const std::uint32_t i = free_.back(); free_.pop_back(); return i; }
        if (next_ >= capacity_) return kInvalidBindless;
        return next_++;
    }
    void release(std::uint32_t i) { if (i == kInvalidBindless) return; std::lock_guard lock(mutex_); free_.push_back(i); }
    std::uint32_t capacity() const noexcept { return capacity_; }
private:
    std::mutex mutex_;
    std::uint32_t capacity_ = 0, next_ = 0;
    std::vector<std::uint32_t> free_;
};

// Bindless table, thread-safe; `alias` adds an index elsewhere (manual 08, "Bindless windows").
// Table devices mirror globals into every window; texture slots do not and keep window primaries in pool windows.
class BindlessTable {
public:
    // `window_private`: the private entries a window hands out after the global range (the slots profile's 16; all by default).
    void reset(std::uint32_t capacity, std::uint32_t global, void* memory, std::uint32_t window_private = kBindlessWindowHandles, std::uint32_t window_handles = kBindlessWindowHandles, std::uint32_t window_first = 0);
    // Global spills into window 0 when full (not with window_first), Window takes the lowest window with room; kInvalidBindless if none.
    [[nodiscard]] std::uint32_t allocate(BindlessResidency residency);
    void write(std::uint32_t index, const void* entry8);   // the entry, mirrored when global
    [[nodiscard]] bool read(std::uint32_t index, void* entry8) const;  // the entry at `index` under the table's lock; false without memory
    // An index serving `window` (or kBindlessGlobalWindow) for the resource at `index`; reuses or makes an alias.
    [[nodiscard]] std::uint32_t alias(std::uint32_t index, std::uint32_t window);
    // A second primary with the bytes of `index`'s entry; kInvalidBindless when the table is full, `index` is free or the entries are texture slots.
    [[nodiscard]] std::uint32_t share(std::uint32_t index, BindlessResidency residency);
    // A further alias in `window` beside the ones the resource has there.
    [[nodiscard]] std::uint32_t alias_again(std::uint32_t index, std::uint32_t window);
    void release(std::uint32_t primary) { (void)release(primary, [] {}); }  // the primary index and its aliases
    // The same, with `before` run under the table's lock ahead of the release; false and no call when `primary` owns no entry (a rebind moved it).
    template <typename Fn> bool release(std::uint32_t primary, Fn&& before) {
        std::lock_guard lock(mutex_);
        if (primary >= capacity_ || owner_[primary] != primary) return false;
        before();
        release_owned(primary);
        return true;
    }
    // The entry a freed index holds from then on, mirrored when global; without one a freed entry keeps its bytes.
    void freed_entry(const void* entry8);
    void unalias(std::uint32_t alias);                      // an alias back to its window; nothing for a primary
    void release_window(std::uint32_t window);              // every alias of a window
    void global_aliases(std::uint32_t primary, std::vector<std::uint32_t>& out) const;  // appends the primary's aliases in the global range
    // `index` (a primary or an alias) and every alias of its primary move to the primary `to`; a moved primary is no longer freed by its texture.
    [[nodiscard]] bool rebind(std::uint32_t index, std::uint32_t to);
    [[nodiscard]] std::uint32_t free_in(std::uint32_t window) const;
    [[nodiscard]] std::uint32_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] std::uint32_t global() const noexcept { return global_; }
    [[nodiscard]] std::uint32_t windows() const noexcept;
    [[nodiscard]] std::uint32_t window_of(std::uint32_t index) const noexcept;  // kBindlessGlobalWindow below window_first
    [[nodiscard]] std::uint32_t window_base(std::uint32_t window) const noexcept { return first_ + window * stride_; }
    // Raised by every change of an entry or of who owns it.
    [[nodiscard]] std::uint64_t generation() const noexcept { return generation_.load(std::memory_order_acquire); }
private:
    std::uint32_t take_window(std::uint32_t w);
    std::uint32_t take_global();
    std::uint32_t take_pool();
    void put(std::uint32_t index);
    std::uint32_t make_alias(std::uint32_t primary, std::uint32_t window);
    void drop_alias(std::uint32_t a);
    void copy_entry(std::uint32_t from, std::uint32_t to);
    void store(std::uint32_t index, const void* entry8);
    void release_owned(std::uint32_t primary);
    [[nodiscard]] bool slots() const noexcept { return first_ > 0; }
    mutable std::mutex mutex_;
    std::uint32_t capacity_ = 0, global_ = 0, global_next_ = 0, window_private_ = kBindlessWindowHandles;
    std::uint32_t stride_ = kBindlessWindowHandles, first_ = 0;
    [[nodiscard]] std::uint32_t window_end(std::uint32_t w) const noexcept;
    void* memory_ = nullptr;
    std::uint8_t freed_[8] = {};
    bool freed_set_ = false;
    std::atomic<std::uint64_t> generation_{1};
    std::vector<std::uint32_t> global_free_;
    std::vector<std::uint32_t> window_next_;
    std::vector<std::vector<std::uint32_t>> window_free_;
    enum : std::uint8_t { kWindowEmpty, kWindowPool, kWindowAliases };
    std::vector<std::uint8_t> window_kind_;              // texture slots: what a window holds
    std::vector<std::uint32_t> window_live_;             // texture slots: entries in use per window
    std::vector<std::uint32_t> owner_;                   // per index: the primary index it names, kInvalidBindless when free
    std::vector<std::vector<std::uint32_t>> aliases_;    // per primary index: its alias indices
    std::vector<std::uint8_t> rebound_;                  // per primary index: a rebind made it the target, so it is never handed out
};

// What a frame still references: released when that frame's fences completed on every queue.
struct Deferred {
    enum Kind : std::uint8_t { Buffer, Texture, Sampler, Pipeline, QueryPool, Backend };
    Kind kind;
    Handle handle;
    std::uint64_t backend_token = 0;  // backend-owned payload for Kind::Backend
};

// What the made-ahead stock matches: the stages' derivation keys (ShaderDesc::code_hash, as a pipeline list records them) and every state
// field of pipeline_key, so a create takes only a pipeline listed for its own stages, never one of other stages that compile alike.
[[nodiscard]] std::uint64_t listed_pipeline_key(const GraphicsPipelineDesc& desc) noexcept;
[[nodiscard]] std::uint64_t listed_pipeline_key(const ComputePipelineDesc& desc) noexcept;

// Text: "jage-pipeline-keys 2 <archive size> <XXH64 hex> <device identity hex>\n", then one key per line, sorted.
[[nodiscard]] std::string stamped_pipeline_keys(std::span<const std::uint8_t> archive, const std::unordered_set<std::uint64_t>& keys, std::uint64_t identity);
// The keys of `text` when its stamp matches `archive` and `identity`; false (and `out` untouched) otherwise.
[[nodiscard]] bool read_stamped_pipeline_keys(std::string_view text, std::span<const std::uint8_t> archive, std::uint64_t identity, std::unordered_set<std::uint64_t>& out);
// The device and driver an archive was compiled for: the backend, the adapter, the driver or system build.
[[nodiscard]] std::uint64_t pipeline_device_identity(std::string_view backend, std::string_view device, std::string_view driver) noexcept;

// What the shared folder keeps and a start reads: the most recently used archives within a count, a size and an age. The archive that passes
// `bytes` still counts: one larger than them would else be made and written again at every start.
struct PipelineArchiveLimits {
    std::size_t count = 32;
    std::uint64_t bytes = 256ull << 20;
    std::int64_t max_age_ns = 30LL * 24 * 3600 * 1000000000LL;
};
inline constexpr std::uint64_t kPipelineKeyListBytes = 4ull << 20;
// An archive file whose key list beside it names the device's identity and the file's size; its bytes are not read yet.
struct PipelineArchiveEntry {
    std::string name, stem;
    std::uint64_t size = 0, hash = 0;
    std::int64_t modified_ns = 0;
    std::unordered_set<std::uint64_t> keys;
};
// The archives with `extension` in `dir` a start loads, most recently used first: regular files within the count and the bytes of `limits`
// whose key list (a regular file of at most kPipelineKeyListBytes) matches `identity`. Every other archive counts in `ignored`.
[[nodiscard]] std::vector<PipelineArchiveEntry> list_pipeline_archives(const std::string& dir, std::string_view extension, std::uint64_t identity, std::uint32_t& ignored,
                                                                    const PipelineArchiveLimits& limits = {});
// `bytes` are the archive the entry's key list was stamped for.
[[nodiscard]] bool pipeline_archive_matches(const PipelineArchiveEntry& entry, std::span<const std::uint8_t> bytes) noexcept;
// Marks archives as used now, so the shared folder keeps what was used last.
void touch_pipeline_archives(std::span<const std::string> paths);

// What a failed compile does next. The compiler service dying under the request (XPC_ERROR_CONNECTION_INTERRUPTED) is tried once more:
// a library the same, a pipeline without its binary archives or, where GPU validation leaves them out anyway, without that validation.
enum class CompileRetry : std::uint8_t { None, Same, WithoutArchives, WithoutValidation };
[[nodiscard]] CompileRetry compile_retry(std::string_view error, bool pipeline, bool gpu_validation = false) noexcept;

// A new archive stem "pipelines-<pid>-<n>" that no archive or key list in `dir` has: a process with a reused pid replaces no other's archive.
[[nodiscard]] std::string new_pipeline_archive_name(const std::string& dir, std::string_view extension);
// Why clear_at_creation refuses a texture of `d` and the state `after`; empty when it takes it.
[[nodiscard]] std::string clear_at_creation_refusal(const TextureDesc& d, ResourceState after);
// A SPIR-V module whose runtime descriptor arrays of `set` have the size of their binding in `counts` {binding, size}; empty with `error` when it cannot.
[[nodiscard]] std::vector<std::uint32_t> size_descriptor_arrays(std::span<const std::uint32_t> words, std::uint32_t set,
                                                                std::span<const std::pair<std::uint32_t, std::uint32_t>> counts, std::string& error);

// Age after which orphaned ".tmp-" files in a pipeline cache directory are pruned (1 hour).
inline constexpr std::int64_t kStalePipelineTempNs = 3600LL * 1000000000LL;
// `name` is a writer's archive with `extension` (".metallib", ".bin"), not a temp file.
[[nodiscard]] bool is_pipeline_archive(std::string_view name, std::string_view extension);
// Keeps `own` and the most recently used archives within `limits`; removes the rest, orphaned key lists and old temps. Returns the archives removed.
std::uint32_t prune_pipeline_archives(const std::string& dir, std::string_view own, std::string_view extension, const PipelineArchiveLimits& limits = {});

// The hash of a graphics pipeline's record in a pipeline list: both stages' derivation keys and every state field; 0 for a stage without a key.
[[nodiscard]] std::uint64_t graphics_record_hash(const GraphicsPipelineDesc& desc);

// Notes a LazyPipeline's description in described_pipelines: its record's hash, 0 for a stage without a key.
[[nodiscard]] std::uint64_t describe_ahead(const GraphicsPipelineDesc& d);
[[nodiscard]] std::uint64_t describe_ahead(const ComputePipelineDesc& d);
void note_described_made(const Device& device, std::uint64_t record, bool made);  // a LazyPipeline holds it, or holds it no more

// While one lives, create_shader on its thread takes no shader kept ahead: a replay's own stages leave play's to play.
class NoShaderTakenAhead {
public:
    explicit NoShaderTakenAhead(bool on) noexcept;
    ~NoShaderTakenAhead();
    NoShaderTakenAhead(const NoShaderTakenAhead&) = delete;
    NoShaderTakenAhead& operator=(const NoShaderTakenAhead&) = delete;

private:
    bool on_;
};

// The kind of the view set_parameter_texture makes of a resolved range: a cube's whole range reads as a cube, a part of it as a 2D array.
[[nodiscard]] core::TextureKind bound_texture_kind(const TextureDesc& d, BindingKind kind, const TextureRange& resolved) noexcept;

// A texture parameter a pipeline's stage reads or writes, with the kind its shader declares.
struct DeclaredParameterTexture {
    BindingKind kind = BindingKind::Texture;
    std::uint32_t slot = 0;
    core::TextureKind texture;
    std::string name;
    mutable std::uint8_t reported = 0;  // one error a pipeline and slot, set through an atomic_ref
};
[[nodiscard]] std::vector<DeclaredParameterTexture> declared_parameter_textures(std::span<const ShaderBinding> a, std::span<const ShaderBinding> b = {});
// A pipeline list holds no names and no kinds of textures: a pipeline made ahead takes them from the create it is handed to.
template <typename Pipelines>
PipelineHandle complete_ahead(Pipelines& pipelines, PipelineHandle h, std::string_view name, std::span<const ShaderBinding> a, std::span<const ShaderBinding> b = {}) {
    if (auto* p = pipelines.get(h); p != nullptr) {
        if (!name.empty()) p->name = std::string(name);
        p->declared_textures = declared_parameter_textures(a, b);
    }
    return h;
}

class DeviceBase : public Device {
public:
    explicit DeviceBase(const DeviceDesc& desc);
    [[nodiscard]] bool validation() const noexcept override { return validation_; }
    // False, with one error a pipeline and slot, for a texture of another kind than the pipeline's shader declares (manual 08).
    [[nodiscard]] bool check_texture_kind(std::string_view pipeline, std::span<const DeclaredParameterTexture> declared, BindingKind kind, std::uint32_t slot, const TextureDesc& d,
                                          const TextureRange& resolved) const;
    [[nodiscard]] bool supports_format(Format format, std::uint32_t usage) const noexcept final;
    [[nodiscard]] std::uint64_t frame_index() const noexcept override { return frame_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint32_t frames_in_flight() const noexcept override { return frames_in_flight_; }
    [[nodiscard]] bool in_frame() const noexcept override { return in_frame_.load(std::memory_order_relaxed); }
    [[nodiscard]] FrameStats frame_stats() const noexcept override;
    // After the frames in flight: an alias back to its window, a window's aliases freed (texture slots' window registry).
    void bindless_unalias(std::uint32_t alias) override;
    void bindless_window_release(std::uint32_t window) override;
    [[nodiscard]] UploadStats upload_stats() const noexcept override;
    void join_frame(std::uint64_t frame) noexcept override;
    void count_ui_uploads(std::uint64_t bytes) noexcept override { ui_upload_bytes_.fetch_add(bytes, std::memory_order_relaxed); }
    void count_ui_image_copies(std::uint64_t bytes, std::uint32_t copies, std::uint32_t deferred, std::uint32_t skipped) noexcept override {
        ui_image_copy_bytes_.fetch_add(bytes, std::memory_order_relaxed);
        ui_image_copies_.fetch_add(copies, std::memory_order_relaxed);
        ui_image_deferred_.fetch_add(deferred, std::memory_order_relaxed);
        ui_image_skipped_.fetch_add(skipped, std::memory_order_relaxed);
    }
    void set_frame_gpu_span_enabled(bool on) noexcept override {
        if (on) {
            frame_gpu_span_consumers_.fetch_add(1, std::memory_order_relaxed);
        } else {
            std::int32_t cur = frame_gpu_span_consumers_.load(std::memory_order_relaxed);
            while (cur > 0 && !frame_gpu_span_consumers_.compare_exchange_weak(cur, cur - 1, std::memory_order_relaxed)) {}
        }
    }
    [[nodiscard]] std::vector<MemoryUse> memory_by_name() const override;
    [[nodiscard]] MemoryTotals memory_totals() const noexcept override;
    [[nodiscard]] std::string pipeline_cache_directory() const override { return cache_dir_; }
    [[nodiscard]] const DeviceFacts& facts() const noexcept override { return facts_; }
    bool restrict_to_class(DeviceClass cls, std::string_view limit_profile, std::span<const std::string> off, std::string& error) override;
    [[nodiscard]] PipelineCacheStats pipeline_cache_stats() const noexcept override;

    void begin_frame() override;
    void end_frame() override;
    void reclaim_deferred() override;
    // Kept by its pipeline key for the first create of the same description; a second one of a key, or one of key 0, is destroyed.
    void keep_ahead(PipelineHandle h) final;
    // Kept by its derivation key, stage, entry and bindings for the first create_shader of the same; a second one of a key is destroyed.
    void keep_ahead(const ShaderDesc& desc, std::unique_ptr<ShaderObject> shader) final;
    [[nodiscard]] std::size_t kept_ahead() const noexcept final { return ahead_count_.load(std::memory_order_relaxed); }
    [[nodiscard]] bool holds_ahead(const GraphicsPipelineDesc& desc) const noexcept final;
    [[nodiscard]] bool holds_ahead(const ComputePipelineDesc& desc) const noexcept final;

protected:
    // Backend-specific format capability query; DeviceBase::supports_format checks the shared contract first.
    [[nodiscard]] virtual bool supports_format_backend(Format format, std::uint32_t usage) const noexcept = 0;
    // The backend's capabilities for restrict_to_class to change; null: the device stays in its own class.
    [[nodiscard]] virtual Capabilities* class_capabilities() noexcept { return nullptr; }
    [[nodiscard]] virtual std::span<const DeviceClass> runnable_classes() const noexcept;  // vk13-heap unless the backend runs more
    [[nodiscard]] virtual DeviceClass native_class() const noexcept { return DeviceClass::Heap; }
    DeviceFacts facts_;  // what the driver reported (manual 08, "Device classes"); empty on Metal and D3D12
    // The listed_pipeline_key the backend made the live pipeline `h` from; 0: dead, or this backend keeps none ahead.
    [[nodiscard]] virtual std::uint64_t made_key(PipelineHandle h) const noexcept { (void)h; return 0; }
    // The pipeline kept ahead for `key` (listed_pipeline_key), marked handed over on `counted`; invalid when none is kept: the backend makes it.
    [[nodiscard]] PipelineHandle take_ahead(std::uint64_t key, CompiledObject& counted);
    // The shader kept ahead for `desc`, marked handed over on `counted`; null when none is kept: the backend makes it.
    [[nodiscard]] std::unique_ptr<ShaderObject> take_ahead(const ShaderDesc& desc, CompiledObject& counted);
    // `desc` stands in DeviceDesc::proven_pipelines: the backend makes no driver object for it and drops what it would draw.
    [[nodiscard]] bool proven(const GraphicsPipelineDesc& desc);
    // Whether the backend makes no driver object for `desc` now: it is proven, or only listed, which `listed` and `counted` keep.
    [[nodiscard]] bool without_driver(const GraphicsPipelineDesc& desc, CompiledObject& counted, bool& listed);
    // Device::make_listed over a backend's pipelines: the object is made in a slot of its own and moves into the listed one.
    template <typename Pipelines>
    [[nodiscard]] bool make_listed_in(Pipelines& pipelines, PipelineHandle h, const GraphicsPipelineDesc& desc) {
        auto* p = pipelines.get(h);
        if (p == nullptr || !p->listed) return p != nullptr;
        GraphicsPipelineDesc now = desc;
        now.listed_only = false;
        const PipelineHandle made = create_graphics_pipeline(now);
        auto* m = pipelines.get(made);
        if (m == nullptr) return false;
        std::swap(*p, *m);
        destroy(made);
        return true;
    }
    // Device::unmake_listed over a backend's pipelines: `take` moves the driver's object out of the slot and answers whether there was one.
    template <typename Pipelines, typename Take>
    void unmake_listed_in(Pipelines& pipelines, PipelineHandle h, Take&& take) {
        auto* p = pipelines.get(h);
        if (p != nullptr && !p->listed && take(*p)) p->listed = true;
    }
    // Where `backend` keeps its compiled pipelines: DeviceDesc::pipeline_cache_directory, else its folder below pipeline_cache_root().
    [[nodiscard]] std::string pipeline_cache_folder(std::string_view backend) const;
    // Destroys what was kept and never taken; a backend's destructor calls it first.
    void drop_ahead();
    // Releases every frame record's and the current frame's deferred objects at once: only after the GPU finished all work.
    void release_all_deferred();
    // Creates with data: end_frame submits the pending batch before it takes the fence values, begin_frame reclaims finished batches.
    virtual void flush_uploads() {}
    virtual void reclaim_uploads() {}
    // The queues' newest submitted values; a backend whose creates submit from any thread reads them under its submit lock.
    virtual void submitted_values(std::uint64_t (&out)[static_cast<int>(QueueType::Count)]);
    // A CPU wait for the GPU that blocks: counted in FrameStats::gpu_waits on the frame's threads between begin_frame and end_frame.
    void count_gpu_wait() noexcept;
    [[nodiscard]] bool frame_gpu_span_active() const noexcept {
        return frame_gpu_span_latched_.load(std::memory_order_acquire);
    }
    void count_create_with_data(std::string_view name);  // counted, and named in the object journal as "create with data"
    void count_buffer_created() noexcept { frame_buffers_created_.fetch_add(1, std::memory_order_relaxed); }
    // One layer for a plain 2D and a 3D texture, one slice for everything but a 3D texture: a backend may drop the rest without a word.
    [[nodiscard]] bool check_texture_extent(const TextureDesc& d) const;
    [[nodiscard]] bool check_upload_state(const TextureDesc& d) const { return check_texture_extent(d) && check(d.upload_state == ResourceState::CopyDest || d.upload_state == ResourceState::ShaderRead, "create_texture: upload_state is CopyDest or ShaderRead"); }
    // clear_at_creation: a live texture (`d` null otherwise) the call takes, else a failed check naming why.
    [[nodiscard]] bool check_clear_at_creation(const TextureDesc* d, ResourceState after) const;
    // fill_buffer: a live Device buffer (`d` null otherwise) and a range of whole words inside it.
    [[nodiscard]] bool check_fill(const BufferDesc* d, std::uint64_t offset, std::uint64_t size) const;
    StagingPages fill_pages_;
    // The upload batches' counters, written by the backend under its upload lock and read by upload_stats on any thread.
    struct UploadCounters {
        std::atomic<std::uint64_t> pending{0}, in_flight{0}, peak{0}, reclaimed{0}, dropped{0}, batches{0}, cap_waits{0}, creates{0}, clears{0}, fills{0};
        void set_in_flight(std::uint64_t bytes) noexcept {
            in_flight.store(bytes, std::memory_order_relaxed);
            if (bytes > peak.load(std::memory_order_relaxed)) peak.store(bytes, std::memory_order_relaxed);
        }
    };
    UploadCounters uploads_;
    struct MemoryCounters {
        std::atomic<std::uint64_t> texture_bytes{0}, buffer_bytes{0}, deferred_bytes{0};
        std::atomic<std::uint32_t> textures{0}, buffers{0};
    };
    MemoryCounters memory_;
    // One held buffer or texture for DeviceBase::memory_by_name().
    struct MemoryResourceEntry {
        std::string_view name;
        std::uint64_t bytes = 0;
        std::uint64_t transient_reserved = 0;
        MemoryUse::Kind kind = MemoryUse::Kind::Texture;
        bool deferred = false;
    };
    using MemoryVisitFn = void (*)(void* ctx, const MemoryResourceEntry& entry);
    virtual void each_memory_resource(MemoryVisitFn visit, void* ctx) const { (void)visit; (void)ctx; }
    void account_texture_created(std::uint64_t bytes) noexcept {
        if (bytes != 0) memory_.texture_bytes.fetch_add(bytes, std::memory_order_relaxed);
        memory_.textures.fetch_add(1, std::memory_order_relaxed);
    }
    void account_texture_deferred(std::uint64_t bytes) noexcept {
        if (bytes != 0) {
            memory_.texture_bytes.fetch_sub(bytes, std::memory_order_relaxed);
            memory_.deferred_bytes.fetch_add(bytes, std::memory_order_relaxed);
        }
        memory_.textures.fetch_sub(1, std::memory_order_relaxed);
    }
    void account_texture_retired(std::uint64_t bytes) noexcept {
        if (bytes != 0) memory_.deferred_bytes.fetch_sub(bytes, std::memory_order_relaxed);
    }
    void account_buffer_created(std::uint64_t bytes) noexcept {
        if (bytes != 0) memory_.buffer_bytes.fetch_add(bytes, std::memory_order_relaxed);
        memory_.buffers.fetch_add(1, std::memory_order_relaxed);
    }
    void account_buffer_deferred(std::uint64_t bytes) noexcept {
        if (bytes != 0) {
            memory_.buffer_bytes.fetch_sub(bytes, std::memory_order_relaxed);
            memory_.deferred_bytes.fetch_add(bytes, std::memory_order_relaxed);
        }
        memory_.buffers.fetch_sub(1, std::memory_order_relaxed);
    }
    void account_buffer_retired(std::uint64_t bytes) noexcept {
        if (bytes != 0) memory_.deferred_bytes.fetch_sub(bytes, std::memory_order_relaxed);
    }
    void account_buffer_removed_live(std::uint64_t bytes) noexcept {
        if (bytes != 0) memory_.buffer_bytes.fetch_sub(bytes, std::memory_order_relaxed);
        memory_.buffers.fetch_sub(1, std::memory_order_relaxed);
    }
    // The backend releases the native object; DeviceBase recycles the slot afterwards.
    virtual void release_deferred(const Deferred& d) = 0;
    BindlessTable* texture_table_ = nullptr;  // the texture table bindless_unalias and bindless_window_release reach
    void release_one(const Deferred& d);
    void defer(Deferred d);
    // In validation mode a failed check is a diagnostic and the call returns without touching the GPU.
    bool fail(std::string_view what) const;
    bool check(bool ok, std::string_view what) const { return ok ? true : fail(what); }
    // The parameter-block cap (kMaxParameterBuffers) over one stage or both stages; an error in every mode.
    bool check_parameter_buffers(std::span<const ShaderBinding> a, std::span<const ShaderBinding> b, std::string_view what) const;
    // A table buffer holds every index its shader mask can form (whole constant-buffer windows too); the caller zeroes it.
    static constexpr std::uint64_t table_bytes(std::uint32_t table_entries) noexcept { return static_cast<std::uint64_t>(table_entries) * 8; }
    static_assert(kBindlessTableSamplers % kBindlessWindowHandles == 0 && kBindlessTableTextures % kBindlessWindowHandles == 0 && kBindlessTableBuffers % kBindlessWindowHandles == 0);

    bool validation_ = false;
    std::uint32_t frames_in_flight_ = 3;
    std::atomic<std::uint64_t> frame_{0};
    std::string cache_dir_;
    std::string name_;
    std::string pipeline_cache_dir_;  // owns what desc_.pipeline_cache_directory views
    std::string proven_file_;
    std::once_flag proven_read_;
    std::set<std::uint64_t> proven_;
    // The frame's counters: submit raises them on any thread that submits while another reads frame_stats(), so each is atomic.
    struct FrameCounters {
        std::atomic<std::uint64_t> frame{0}, deferred_destroys{0};
        std::atomic<std::uint32_t> command_lists{0}, draws{0}, dispatches{0}, render_encoders{0}, compute_encoders{0}, blit_encoders{0};
    };
    FrameCounters stats_;
    // A pipeline is made on a worker thread too (the renderer's pipeline worker): its counts are atomic, read into frame_stats().
    void count_pipeline_miss() noexcept {
        pipeline_misses_.fetch_add(1, std::memory_order_relaxed);
        cache_stats_.misses.fetch_add(1, std::memory_order_relaxed);
    }
    void count_archive_lookups(std::uint32_t n) noexcept { pipeline_archive_lookups_.fetch_add(n, std::memory_order_relaxed); }
    std::atomic<std::uint32_t> pipeline_misses_{0}, pipeline_archive_lookups_{0};
    std::atomic<std::uint32_t> gpu_waits_{0}, pacing_waits_{0}, frame_creates_{0}, frame_buffers_created_{0};
    std::atomic<std::uint64_t> frame_thread_{0}, joined_thread_{0}, ui_upload_bytes_{0};
    std::atomic<std::uint64_t> ui_image_copy_bytes_{0};
    std::atomic<std::uint32_t> ui_image_copies_{0}, ui_image_deferred_{0}, ui_image_skipped_{0};
    std::atomic<std::int32_t> frame_gpu_span_consumers_{0};
    std::atomic<bool> frame_gpu_span_latched_{false};
    std::atomic<bool> in_frame_{false};
    // The pipeline cache since the device was made, read from any thread through pipeline_cache_stats.
    struct AtomicCacheStats { std::atomic<std::uint32_t> archives{0}, ignored{0}, keys{0}, hits{0}, misses{0}, stored{0}, evicted{0}; };
    AtomicCacheStats cache_stats_;
    // A loaded archive of cache_dir_ with the keys it added; the index count_pipeline_hit takes.
    std::uint32_t add_loaded_archive(std::string_view file_name, std::size_t keys);
    // `key` was made from the loaded archive `archive`: a hit once per key, and the archive is used.
    void count_pipeline_hit(std::uint64_t key, std::uint32_t archive);
    // Marks the archives used since the last call on disk (touch_pipeline_archives).
    void touch_used_archives();
    std::mutex archive_use_mutex_;
    std::vector<std::string> loaded_archive_paths_;
    std::unordered_set<std::uint64_t> hit_keys_;
    std::unordered_set<std::uint32_t> used_archives_;
    DeviceDesc desc_;
    struct FrameRecord { std::uint64_t frame; std::uint64_t fence[static_cast<int>(QueueType::Count)]; std::vector<Deferred> deferred; };
    std::vector<FrameRecord> frames_;  // oldest first
    std::vector<Deferred> pending_;  // deferred in the current frame
    std::vector<std::vector<Deferred>> spare_deferred_;  // released frames' lists, emptied with their capacity kept
    std::vector<Deferred> release_scratch_;               // begin_frame's release list between frames
    std::uint64_t submitted_[static_cast<int>(QueueType::Count)] = {};
    mutable std::mutex frame_mutex_;

private:
    mutable std::mutex ahead_mutex_;
    std::unordered_multimap<std::uint64_t, PipelineHandle> ahead_;  // pipelines the loader made ahead, by listed_pipeline_key; each waits for a create
    std::atomic<std::size_t> ahead_count_{0};                   // lets a create skip the lock while nothing is kept
    std::unordered_map<std::string, std::unique_ptr<ShaderObject>> ahead_shaders_;  // shaders the loader made ahead, by ahead_shader_key
    std::atomic<std::size_t> ahead_shader_count_{0};
};

// Registers `device` with core::memory_report() using allocated_bytes() and memory_by_name(); counter_id 0 is unique per source.
[[nodiscard]] core::MemoryDeviceSource make_memory_device_source(Device* device, std::string_view source, core::DeviceMemoryModel memory_model, std::uint64_t counter_id = 0);

// A pipeline with capture_outputs on a device without vertex capture: an rhi error naming it, and true (the create returns no pipeline).
[[nodiscard]] bool refuse_capture_outputs(const GraphicsPipelineDesc& desc);

// Format tables shared by every backend.
struct FormatInfo { std::uint32_t bytes; bool depth; bool compressed; bool srgb; std::string_view name; std::uint32_t block_w = 1, block_h = 1; };
[[nodiscard]] const FormatInfo& format_info(Format f) noexcept;
[[nodiscard]] std::uint32_t vertex_format_size(VertexFormat f) noexcept;
// Row and slice sizes of one mip of a texture, tightly packed; a compressed format's rows are its block rows.
void mip_extent(const TextureDesc& d, std::uint32_t mip, std::uint32_t& w, std::uint32_t& h, std::uint32_t& depth) noexcept;
[[nodiscard]] std::uint64_t mip_bytes(const TextureDesc& d, std::uint32_t mip, std::uint32_t& row_pitch) noexcept;
// Array layers a TextureRange counts: a cube's faces included, one for a 3D texture.
[[nodiscard]] std::uint32_t texture_layers(const TextureDesc& d) noexcept;
// `in` with kRemaining resolved against `d`; false when it is empty or leaves the texture.
[[nodiscard]] bool resolve_range(const TextureDesc& d, const TextureRange& in, TextureRange& out) noexcept;
[[nodiscard]] bool whole_range(const TextureDesc& d, const TextureRange& resolved) noexcept;
// The storage formats every backend guarantees (manual 08, "Storage textures"): written, and with `read` read and written too; the null device answers this.
[[nodiscard]] bool storage_floor(Format format, bool read) noexcept;
// What every backend checks in set_parameter_texture (usage, one mip for storage, a writable format); empty when the binding is valid.
[[nodiscard]] std::string parameter_texture_error(const TextureDesc& d, BindingKind kind, const TextureRange& resolved);

// A non-engine buffer parameter a pipeline declares (neither gPush nor a bindless or slot table).
struct DeclaredParameterBuffer {
    BindingKind kind = BindingKind::ConstantBuffer;
    std::uint32_t slot = 0;
    std::string name;
};
[[nodiscard]] std::vector<DeclaredParameterBuffer> declared_parameter_buffers(std::span<const ShaderBinding> a, std::span<const ShaderBinding> b = {});
[[nodiscard]] inline bool declares(std::span<const DeclaredParameterBuffer> declared, BindingKind kind, std::uint32_t slot) noexcept {
    for (const DeclaredParameterBuffer& d : declared) if (d.kind == kind && d.slot == slot) return true;
    return false;
}

// Parameter buffers bound since the current pipeline was set, checked on draws and dispatches in validation mode, and the texture slots refused.
class ParameterBufferTracker {
public:
    void reset() noexcept { count_ = 0; refused_.reset(); any_refused_ = false; }
    // Passes on whether the slot's texture was taken; draws and dispatches are skipped while one is refused.
    bool texture(BindingKind kind, std::uint32_t slot, bool taken) noexcept {
        if (slot >= kParameterTextureSlotLimit || (taken && !any_refused_)) return taken;
        refused_.set(slot + (kind == BindingKind::StorageTexture ? kParameterTextureSlotLimit : 0u), !taken);
        any_refused_ = refused_.any();
        return taken;
    }
    [[nodiscard]] bool refused() const noexcept { return any_refused_; }
    void set(BindingKind kind, std::uint32_t slot) noexcept {
        for (std::size_t i = 0; i < count_; ++i)
            if (bound_[i].kind == kind && bound_[i].slot == slot) return;
        if (count_ < bound_.size()) bound_[count_++] = {kind, slot};
    }
    [[nodiscard]] bool has(BindingKind kind, std::uint32_t slot) const noexcept {
        for (std::size_t i = 0; i < count_; ++i)
            if (bound_[i].kind == kind && bound_[i].slot == slot) return true;
        return false;
    }
    [[nodiscard]] std::string unset_error(std::string_view call, std::string_view pipeline_name,
                                          std::span<const DeclaredParameterBuffer> declared) const;

private:
    struct Entry { BindingKind kind = BindingKind::ConstantBuffer; std::uint32_t slot = 0; };
    std::array<Entry, kParameterSlotLimit * 2> bound_{};
    std::size_t count_ = 0;
    std::bitset<kParameterTextureSlotLimit * 2> refused_;  // read slots, then written ones: OpenGL ES numbers the two apart
    bool any_refused_ = false;
};
// Tightly packed byte size of all mips, layers and samples of `desc` (for backends without a native allocation query).
[[nodiscard]] std::uint64_t computed_texture_bytes(const TextureDesc& desc) noexcept;
// Texel rows and columns as a copy counts them: blocks for a compressed format, rounded up at the mip's edge.
[[nodiscard]] inline std::uint32_t copy_rows(Format f, std::uint32_t texels) noexcept { const std::uint32_t b = format_info(f).block_h; return (texels + b - 1) / b; }
[[nodiscard]] inline std::uint32_t copy_columns(Format f, std::uint32_t texels) noexcept { const std::uint32_t b = format_info(f).block_w; return (texels + b - 1) / b; }

// A window surface as a swapchain is planned on it: Vulkan's surface capabilities in quarter turns.
constexpr std::uint32_t kMirroredTransform = 4;  // a transform with a mirror, which the compositor applies
struct SurfaceState {
    std::uint32_t width = 0, height = 0;  // the surface now; 0xFFFFFFFF: the swapchain's size decides
    std::uint32_t min_width = 1, min_height = 1, max_width = 0, max_height = 0;
    std::uint32_t min_images = 1, max_images = 0;  // max 0: no limit
    std::uint32_t transforms = 1;                  // bit n: the surface takes a turn of n quarters
    std::uint32_t current = 0;                     // the display's turn in quarters, or kMirroredTransform
};
struct SwapchainPlan {
    std::uint32_t transform = 0;  // the swapchain's transform in quarter turns, or kMirroredTransform: the surface's current one
    std::uint32_t turns = 0;      // the quarter turns each frame is drawn with
    std::uint32_t window_width = 0, window_height = 0;
    std::uint32_t width = 0, height = 0;  // the images; 0 while the window has no size
    std::uint32_t images = 0;
};
// The transform, size and image count of a swapchain asked for `width` x `height` and `images` images.
[[nodiscard]] SwapchainPlan plan_swapchain(const SurfaceState& surface, std::uint32_t width, std::uint32_t height, std::uint32_t images, bool pre_rotate) noexcept;

// The external platform's registration call, generated into the build tree; empty without one. Runs once.
void register_build_backends();
[[nodiscard]] std::string_view external_reference_suffix() noexcept;

// The calling thread's last device failure, cleared at the next attempt; `person` is what device_refusal() answers for it.
void note_native_device_failure(std::string reason, DeviceRefusal person = {});

// Factory entry points of the backends compiled into this binary.
std::unique_ptr<Device> create_null_device(const DeviceDesc& desc);
#if defined(__APPLE__)
std::unique_ptr<Device> create_metal_device(const DeviceDesc& desc);
#endif
#if defined(_WIN32)
std::unique_ptr<Device> create_d3d12_device(const DeviceDesc& desc);
#endif
#if defined(JAGE_RHI_GLES)
std::unique_ptr<Device> create_gles_device(const DeviceDesc& desc);
// The KHR_debug messages GL devices with validation reported, and those devices.
[[nodiscard]] ValidationCount gles_validation_count() noexcept;
#endif
#if defined(JAGE_RHI_WEBGPU)
std::unique_ptr<Device> create_webgpu_device(const DeviceDesc& desc);
#endif
#if defined(JAGE_RHI_VULKAN)
std::unique_ptr<Device> create_vulkan_device(const DeviceDesc& desc);
// Why this machine gave no Vulkan device, for the person in front of it; asks the loader again.
[[nodiscard]] std::string vulkan_absence_text();
// A Vulkan 1.3 device with a graphics and compute queue exists on this machine; probed once per process.
bool vulkan_device_present();
#endif

}  // namespace jage::rhi
