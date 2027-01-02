#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"

#include <algorithm>
#include <bit>
#include <mutex>
#include <new>
#include <optional>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "chunk_serial.hpp"
#include "command_order.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/memory.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::ecs {
namespace {
std::atomic<std::uint64_t> g_next_world_id{1};
std::atomic<std::uint64_t> g_next_chunk_serial{1};
// a plain array, so a World that outlives the static destructors still finds its hooks
WorldDestroyHook g_destroy_hooks[kMaxWorldDestroyHooks] = {};
unsigned g_destroy_hook_count = 0;
EntityInstantiateHook g_instantiate_hooks[kMaxEntityHooks] = {};
unsigned g_instantiate_hook_count = 0;
EntityDestroyHook g_entity_destroy_hooks[kMaxEntityHooks] = {};
unsigned g_entity_destroy_hook_count = 0;
WorldPlaybackHook g_playback_hooks[kMaxWorldPlaybackHooks] = {};
unsigned g_playback_hook_count = 0;

// Byte ranges (offset, size) of `t`'s fields, nested flattened; false for buffers or unknown types.
bool field_spans(const schema::Type& t, std::uint32_t base, std::vector<std::pair<std::uint32_t, std::uint32_t>>& out) {
    for (const schema::Field& f : t.fields) {
        if (f.kind == schema::Kind::Buffer) return false;
        if (f.kind == schema::Kind::Struct) {
            const schema::Type* nested = schema::find_type(f.type);
            if (nested == nullptr) return false;
            for (std::uint32_t i = 0; i < f.count; ++i)
                if (!field_spans(*nested, base + f.offset + i * f.size, out)) return false;
        } else {
            out.emplace_back(base + f.offset, f.size * f.count);
        }
    }
    return true;
}

// A small value copied with a constant size where one fits (the common component sizes), memcpy otherwise.
// a value set at playback whose references name entities the same scope created: they name the created entities
void resolve_placeholders(const Archetype& a, const Archetype::Column& col, std::uint8_t* value, const std::function<std::uint64_t(std::uint64_t)>& fix) {
    if (!a.has_entity_refs() || col.schema == nullptr) return;
    visit_entity_refs(*col.schema, value, [&](schema::EntityRef& r) { r.id = fix(r.id); });
}

void copy_value(std::uint8_t* dst, const std::uint8_t* src, std::size_t n) noexcept {
    switch (n) {
        case 4: std::memcpy(dst, src, 4); return;
        case 8: std::memcpy(dst, src, 8); return;
        case 12: std::memcpy(dst, src, 12); return;
        case 16: std::memcpy(dst, src, 16); return;
        case 24: std::memcpy(dst, src, 24); return;
        case 32: std::memcpy(dst, src, 32); return;
        default: std::memcpy(dst, src, n); return;
    }
}

// The job worker a recording thread owns: 0 for the main thread, while the pool is stopped and for a thread beside the pool.
unsigned worker_slot() {
    const unsigned w = jobs::current_worker();
    if (w != ~0u) return w;
    if (jobs::started() && !jobs::beside_pool()) core::emit(core::Severity::Fatal, "ecs", "command recording from a thread outside the running job pool (record from the main thread or a job)");
    return 0;
}
}  // namespace

namespace {
std::vector<std::pair<TypeId, TypeId>>& implications() {
    static std::vector<std::pair<TypeId, TypeId>> rules;
    return rules;
}
}  // namespace

void imply_component(TypeId when, TypeId also) {
    auto& rules = implications();
    if (std::find(rules.begin(), rules.end(), std::make_pair(when, also)) == rules.end()) rules.emplace_back(when, also);
}

namespace {
std::vector<TypeId>& prefab_markers() {
    static std::vector<TypeId> markers;
    return markers;
}
}  // namespace

void mark_prefab_component(TypeId type) {
    auto& m = prefab_markers();
    if (std::find(m.begin(), m.end(), type) == m.end()) m.push_back(type);
}

bool is_prefab_component(TypeId type) noexcept {
    const auto& m = prefab_markers();
    return std::find(m.begin(), m.end(), type) != m.end();
}

namespace {
std::vector<TypeId>& disabled_markers() {
    static std::vector<TypeId> markers;
    return markers;
}
}  // namespace

void mark_prefab_disabled_component(TypeId type) {
    mark_prefab_component(type);
    auto& m = disabled_markers();
    if (std::find(m.begin(), m.end(), type) == m.end()) m.push_back(type);
}

bool is_prefab_disabled_component(TypeId type) noexcept {
    const auto& m = disabled_markers();
    return std::find(m.begin(), m.end(), type) != m.end();
}

void add_implied(std::vector<TypeId>& types) {
    for (const auto& [when, also] : implications()) {
        if (std::find(types.begin(), types.end(), when) == types.end() || std::find(types.begin(), types.end(), also) != types.end()) continue;
        types.push_back(also);
        // a row that fits only without the implied component keeps fitting: the component is left out
        std::size_t bytes = 0;
        for (const TypeId t : types) if (const schema::Type* st = schema::find_type(t)) bytes += st->size;
        if (chunk_capacity(types.size(), bytes) == 0) types.pop_back();
    }
}

std::uint64_t detail::next_chunk_serial() noexcept { return g_next_chunk_serial.fetch_add(1, std::memory_order_relaxed); }

bool World::in_command_scope() const {
    const unsigned slot = recording_slot();
    return slot < buffers_.size() && buffers_[slot]->scoped();
}

unsigned World::recording_slot() const {
    const unsigned w = worker_slot();
    const unsigned driven = driver_.load(std::memory_order_relaxed);
    if (driven <= 1) return w;  // not driven, or by worker 0
    const unsigned driver = driven - 1;
    if (w == driver) return 0;
    return w == 0 ? driver : w;
}

WorldDriver::WorldDriver(World& w) noexcept : world_(w) {
    const unsigned worker = jobs::current_worker();
    const unsigned mine = (worker == ~0u ? 0u : worker) + 1;
    unsigned expected = 0;
    if (w.driver_.compare_exchange_strong(expected, mine, std::memory_order_acq_rel)) { outer_ = true; return; }
    if (expected != mine) core::emit(core::Severity::Fatal, "ecs", "a world is driven by two threads at once (one WorldDriver per world at a time)");
}

WorldDriver::~WorldDriver() {
    if (outer_) world_.driver_.store(0, std::memory_order_release);
}

// Archetype

Archetype::Archetype(World& w, std::span<const TypeId> types, std::span<const SharedValue> shared) : world_(w) {
    std::vector<TypeId> sorted(types.begin(), types.end());
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    shared_.assign(shared.begin(), shared.end());
    std::sort(shared_.begin(), shared_.end(), [](const SharedValue& a, const SharedValue& b) { return a.type < b.type; });
    std::size_t row_bytes = 0;
    for (const TypeId t : sorted) {
        const schema::Type* st = schema::find_type(t);
        if (st == nullptr) {
            core::emit(core::Severity::Error, "ecs", "archetype names a component type the schema registry does not know");
            continue;
        }
        // the field ranges, sorted and merged: one range [0, size) is a dense type (no padding)
        std::vector<std::pair<std::uint32_t, std::uint32_t>> spans;
        const bool flat = st->trivial && field_spans(*st, 0, spans);
        std::sort(spans.begin(), spans.end());
        std::vector<std::pair<std::uint32_t, std::uint32_t>> merged;
        for (const auto& s : spans) {
            if (!merged.empty() && merged.back().first + merged.back().second == s.first) merged.back().second += s.second;
            else merged.push_back(s);
        }
        const bool dense = flat && merged.size() == 1 && merged[0].first == 0 && merged[0].second == st->size;
        bool zero = st->trivial;  // rows past a chunk's count are zero, so an all-zero default needs no copy
        for (std::uint32_t b = 0; zero && b < st->size; ++b) zero = static_cast<const std::uint8_t*>(st->defaults)[b] == 0;
        columns_.push_back(Column{t, st, 0, st->size, st->trivial, dense, st->relocatable, zero});
        columns_.back().writes = &w.writes_[t];
        field_spans_.push_back(flat && !dense ? std::move(merged) : std::vector<std::pair<std::uint32_t, std::uint32_t>>{});
        row_bytes += st->size;
        if (!st->trivial) trivial_ = false;
        if (!st->relocatable) relocatable_ = false;
        for (const schema::Field& f : st->fields)
            if (f.kind == schema::Kind::EntityRef || f.element == schema::Kind::EntityRef || f.kind == schema::Kind::Struct || f.element == schema::Kind::Struct) has_refs_ = true;
    }
    // 0: the row fits no chunk and archetype_for refuses the archetype
    capacity_ = chunk_capacity(columns_.size(), row_bytes);
    words_ = (capacity_ + 63) / 64;
    for (Column& c : columns_)
        if (c.schema->enableable) c.enable_slot = static_cast<std::int32_t>(enableable_++);
    std::uint32_t offset = 0;
    for (Column& c : columns_) {
        offset = (offset + 15u) & ~15u;
        c.offset = offset;
        offset += c.size * capacity_;
    }
}

int Archetype::column_index(TypeId type) const noexcept {
    for (std::size_t i = 0; i < columns_.size(); ++i)
        if (columns_[i].type == type) return static_cast<int>(i);
    return -1;
}

void* Archetype::cell(std::uint32_t chunk, int column, std::uint32_t row) noexcept JAGE_LIFETIMEBOUND {
    const Column& c = columns_[static_cast<std::size_t>(column)];
    return chunks_[chunk]->data + c.offset + static_cast<std::size_t>(c.size) * row;
}

namespace {
std::atomic<std::uint64_t> g_ecs_chunk_bytes{0};
}  // namespace

JAGE_MEMORY_POOL("ecs-chunks", "ecs", "committed pages of live ECS chunk slabs (mapped path)", core::MemoryKind::Committed,
                 []() noexcept -> std::uint64_t { return g_ecs_chunk_bytes.load(std::memory_order_relaxed); });

void Archetype::reserve_slots(std::uint32_t chunks) {
    if (chunks <= slab_chunks_) return;
    // Reserved address space: slots cost commit and memory only when claimed, so growth is rare and forks are cheap.
    std::uint32_t grown = std::max({chunks, slab_chunks_ * 2, kReservedSlots});
    std::shared_ptr<std::uint8_t> next;
    std::vector<std::uint64_t> committed;
    std::shared_ptr<std::atomic<std::uint64_t>> next_counter;
    if (void* base = platform::reserve_address_space(std::size_t{grown} * kChunkSize)) {
        next_counter = std::shared_ptr<std::atomic<std::uint64_t>>(new std::atomic<std::uint64_t>(0), [](std::atomic<std::uint64_t>* p) {
            const std::uint64_t b = p->load(std::memory_order_relaxed);
            if (b != 0) g_ecs_chunk_bytes.fetch_sub(b, std::memory_order_relaxed);
            delete p;
        });
        next.reset(static_cast<std::uint8_t*>(base), [grown, next_counter](std::uint8_t* p) { (void)next_counter; platform::release_address_space(p, std::size_t{grown} * kChunkSize); });
        committed.assign((grown + 63) / 64, 0);
    } else {
        grown = std::max(chunks, slab_chunks_ * 2);
        // calloc: bake() writes whole chunks, so unused bytes must be zero; heap_in_use already counts it.
        auto* block = static_cast<std::uint8_t*>(std::calloc(grown, kChunkSize));
        if (block == nullptr) core::emit(core::Severity::Fatal, "ecs", "out of memory growing an archetype's chunk slab");
        next.reset(block, [](std::uint8_t* p) { std::free(p); });
        committed.assign((grown + 63) / 64, ~std::uint64_t{0});
    }
    std::swap(committed_, committed);
    std::uint8_t* const block = next.get();
    slab_chunks_ = grown;
    std::shared_ptr<std::uint8_t> old = std::exchange(slab_, std::move(next));
    slab_committed_ = std::move(next_counter);
    committed_slots_ = committed_[0] == 0 ? 0 : grown;  // a heap block is committed whole
    for (std::size_t i = 0; i < chunks_.size(); ++i) {
        Chunk& ch = *chunks_[i];
        if (!ch.owned) continue;
        commit_slot(static_cast<std::uint32_t>(i));
        std::uint8_t* to = block + i * kChunkSize;
        std::memcpy(to, ch.data, kChunkSize);
        // values that are not relocatable move through the schema
        if (!relocatable_)
            for (const Column& c : columns_) {
                if (c.relocatable) continue;
                for (std::uint32_t r = 0; r < ch.count; ++r) {
                    const std::size_t at = c.offset + static_cast<std::size_t>(c.size) * r;
                    c.schema->copy(to + at, ch.data + at);
                    c.schema->destroy(ch.data + at);
                }
            }
        ch.data = to;
        ++world_.chunk_moves_;
    }
}

void Archetype::commit_slot(std::uint32_t chunk) {
    if (committed(chunk)) return;
    if (!platform::commit_pages(slab_.get() + std::size_t{chunk} * kChunkSize, kChunkSize))
        core::emit(core::Severity::Fatal, "ecs", "out of memory committing a chunk slot");
    committed_[chunk / 64] |= std::uint64_t{1} << (chunk % 64);
    ++committed_slots_;
    if (slab_committed_ != nullptr) slab_committed_->fetch_add(kChunkSize, std::memory_order_relaxed);
    g_ecs_chunk_bytes.fetch_add(kChunkSize, std::memory_order_relaxed);
}

std::uint8_t* Archetype::claim_slot(std::uint32_t chunk) JAGE_LIFETIMEBOUND {
    reserve_slots(chunk + 1);
    std::uint8_t* slot = slab_.get() + static_cast<std::size_t>(chunk) * kChunkSize;
    if (committed(chunk)) std::memset(slot, 0, kChunkSize);  // the slot of a popped chunk still holds its bytes
    else commit_slot(chunk);                                        // a fresh commit reads as zero
    return slot;
}

void Archetype::zero_past_count(Chunk& ch) noexcept {
    if (ch.count == capacity_) return;
    for (const Column& c : columns_)
        std::memset(ch.data + c.offset + static_cast<std::size_t>(c.size) * ch.count, 0, static_cast<std::size_t>(c.size) * (capacity_ - ch.count));
}

void Archetype::copy_to_slot(std::uint32_t chunk) {
    Chunk& ch = *chunks_[chunk];
    // the phase pre-pass copies the chunks of declared writes on the driving thread; anything else is outside the contract
    const std::lock_guard<std::mutex> lock(world_.writable_mutex_);
    if (ch.owned) return;
    if (world_.recording_slot() != 0)
        core::emit(core::Severity::Error, "ecs", "an undeclared write copies a mapped chunk on a worker that does not drive the world");
    reserve_slots(static_cast<std::uint32_t>(chunks_.size()));
    commit_slot(chunk);
    std::uint8_t* slot = slab_.get() + static_cast<std::size_t>(chunk) * kChunkSize;
    std::memcpy(slot, ch.data, kChunkSize);
    ch.data = slot;
    zero_past_count(ch);  // a baked file of an older build may hold stale rows past the count
    ch.owned = true;
    --mapped_;
    ++world_.chunk_moves_;
    ch.backing.reset();  // a forked chunk no longer reads the snapshot's image
}

std::shared_ptr<const void> Archetype::chunk_storage(std::uint32_t chunk) const noexcept {
    const Chunk& ch = *chunks_[chunk];
    if (ch.owned) return slab_;
    return ch.backing;
}

void Archetype::start_chunk(Chunk& ch, std::uint32_t slot) {
    ch.serial = detail::next_chunk_serial();
    ch.data = claim_slot(slot);
    ch.owned = true;
    ch.entities.resize(capacity_);
    ch.versions.assign(columns_.size(), world_.tick());
    ch.write_stamps.assign(columns_.size(), 1);
    ch.enabled.assign(words_, ~std::uint64_t{0});
    ch.component_bits.assign(std::size_t{enableable_} * words_, ~std::uint64_t{0});
    ch.enabled_version = world_.tick();
    ch.enabled_stamp = 1;
}

Archetype::Chunk& Archetype::new_chunk() JAGE_LIFETIMEBOUND {
    auto ch = std::make_unique<Chunk>();
    start_chunk(*ch, static_cast<std::uint32_t>(chunks_.size()));
    chunks_.push_back(std::move(ch));
    return *chunks_.back();
}

std::uint32_t Archetype::empty_chunk(std::uint32_t from) {
    while (from < chunks_.size() && chunks_[from]->count != 0) ++from;
    if (from >= chunks_.size()) { new_chunk(); return static_cast<std::uint32_t>(chunks_.size()) - 1; }
    Chunk& ch = *chunks_[from];
    if (!ch.owned) --mapped_;
    ch.backing.reset();
    start_chunk(ch, from);
    return from;
}

std::uint32_t Archetype::add_row(Entity e) {
    // the lowest chunk with a free row, so emptied chunks fill again before a new one is made
    std::uint32_t ci = std::min(free_hint_, static_cast<std::uint32_t>(chunks_.size()));
    while (ci < chunks_.size() && chunks_[ci]->count == capacity_) ++ci;
    if (ci == chunks_.size()) new_chunk();
    free_hint_ = ci;
    make_writable(ci);
    note_rows();
    Chunk& ch = *chunks_[ci];
    const std::uint32_t row = ch.count++;
    ch.entities[row] = e;
    const std::uint32_t tick = world_.tick();
    for (std::size_t k = 0; k < columns_.size(); ++k) {
        const Column& c = columns_[k];
        if (!c.zero_default) {
            std::uint8_t* p = ch.data + c.offset + static_cast<std::size_t>(c.size) * row;
            if (c.trivial) std::memcpy(p, c.schema->defaults, c.size);
            else c.schema->copy(p, c.schema->defaults);
        }
        stamp(ch, k, tick);
    }
    ch.enabled[row / 64] |= (std::uint64_t{1} << (row % 64));
    ++ch.enabled_stamp;
    for (std::uint32_t k = 0; k < enableable_; ++k) ch.component_bits[std::size_t{k} * words_ + row / 64] |= (std::uint64_t{1} << (row % 64));
    ++entities_;
    return (ci << 16) | row;
}

void Archetype::remove_row(std::uint32_t ci, std::uint32_t row, Entity* moved) {
    make_writable(ci);
    Chunk& ch = *chunks_[ci];
    const std::uint32_t last = ch.count - 1;
    *moved = kNullEntity;
    count_row_change();
    for (std::size_t k = 0; k < columns_.size(); ++k)
        if (!columns_[k].trivial) columns_[k].schema->destroy(cell(ci, static_cast<int>(k), row));
    if (row != last) {
        Entity* ents = ch.entities.data();
        ents[row] = ents[last];
        *moved = ents[row];
        for (std::size_t k = 0; k < columns_.size(); ++k) {
            void* dst = cell(ci, static_cast<int>(k), row);
            void* src = cell(ci, static_cast<int>(k), last);
            // a relocated value's old bytes are zeroed below, so its heap block has one owner
            if (columns_[k].relocatable) std::memcpy(dst, src, columns_[k].size);
            else { columns_[k].schema->copy(dst, src); columns_[k].schema->destroy(src); }
        }
        const bool en = (ch.enabled[last / 64] >> (last % 64)) & 1u;
        if (en) ch.enabled[row / 64] |= (std::uint64_t{1} << (row % 64)); else ch.enabled[row / 64] &= ~(std::uint64_t{1} << (row % 64));
        for (std::uint32_t k = 0; k < enableable_; ++k) {
            std::uint64_t* bits = ch.component_bits.data() + std::size_t{k} * words_;
            if ((bits[last / 64] >> (last % 64)) & 1u) bits[row / 64] |= (std::uint64_t{1} << (row % 64)); else bits[row / 64] &= ~(std::uint64_t{1} << (row % 64));
        }
    }
    ch.enabled[last / 64] |= (std::uint64_t{1} << (last % 64));
    for (std::uint32_t k = 0; k < enableable_; ++k) ch.component_bits[std::size_t{k} * words_ + last / 64] |= (std::uint64_t{1} << (last % 64));
    // Rows past a chunk's count stay zero, so whole-column reads see only live values.
    for (std::size_t k = 0; k < columns_.size(); ++k) std::memset(cell(ci, static_cast<int>(k), last), 0, columns_[k].size);
    ++ch.enabled_stamp;
    --ch.count;
    --entities_;
    if (ci < free_hint_) free_hint_ = ci;
    while (chunks_.size() > 1 && chunks_.back()->count == 0) {  // trailing empty chunks go, their slots stay committed for reuse
        if (!chunks_.back()->owned) --mapped_;
        chunks_.pop_back();
    }
}

// ChunkView

std::span<const Entity> ChunkView::entities() const noexcept {
    return {archetype->chunks_[chunk_index]->entities.data(), count};
}
void* ChunkView::column(TypeId type) noexcept {
    const int c = archetype->column_index(type);
    if (c < 0) return nullptr;
    archetype->make_writable(chunk_index);
    archetype->stamp(*archetype->chunks_[chunk_index], static_cast<std::size_t>(c), archetype->world_.tick());
    return archetype->cell(chunk_index, c, 0);
}
const void* ChunkView::column_read(TypeId type) const noexcept {
    const int c = archetype->column_index(type);
    return c < 0 ? nullptr : archetype->cell(chunk_index, c, 0);
}
namespace {
// The rows of a chunk view's word that meet its filter; the entity bit counts when `entity` is set; rows past the count 0.
std::uint64_t row_bits(const Archetype& a, const std::uint64_t* entity_words, const std::uint64_t* bits, const RowFilter* f, std::uint32_t count, std::uint32_t word, bool entity) noexcept {
    if (std::uint64_t{word} * 64 >= count) return 0;
    std::uint64_t w = entity ? entity_words[word] : ~std::uint64_t{0};
    if (f != nullptr) {
        const std::size_t stride = a.bit_words();
        for (const std::uint32_t slot : f->on) w &= bits[slot * stride + word];
        for (const std::uint32_t slot : f->off) w &= ~bits[slot * stride + word];
        if (!f->any.empty()) {
            std::uint64_t any = 0;
            for (const std::uint32_t slot : f->any) any |= bits[slot * stride + word];
            w &= any;
        }
    }
    const std::uint32_t rows = count - word * 64;
    return rows >= 64 ? w : w & ((std::uint64_t{1} << rows) - 1);
}
}  // namespace

std::uint64_t ChunkView::row_word(std::uint32_t word) const noexcept {
    const Archetype::Chunk& ch = *archetype->chunks_[chunk_index];
    return row_bits(*archetype, ch.enabled.data(), ch.component_bits.data(), filter, count, word, !include_disabled);
}
bool ChunkView::component_enabled(std::uint32_t row, TypeId type) const noexcept {
    const int c = archetype->column_index(type);
    if (c < 0) return false;
    const std::int32_t slot = archetype->columns_[static_cast<std::size_t>(c)].enable_slot;
    if (slot < 0) return true;
    return ((archetype->component_bits(chunk_index, static_cast<std::uint32_t>(slot))[row / 64] >> (row % 64)) & 1u) != 0;
}
bool ChunkView::set_component_enabled(std::uint32_t row, TypeId type, bool on) noexcept {
    const int c = archetype->column_index(type);
    if (c < 0 || archetype->columns_[static_cast<std::size_t>(c)].enable_slot < 0) return false;
    Archetype::Chunk& ch = *archetype->chunks_[chunk_index];
    std::uint64_t& word = ch.component_bits[static_cast<std::size_t>(archetype->columns_[static_cast<std::size_t>(c)].enable_slot) * archetype->words_ + row / 64];
    const std::uint64_t next = on ? word | (std::uint64_t{1} << (row % 64)) : word & ~(std::uint64_t{1} << (row % 64));
    if (next != word) archetype->stamp(ch, static_cast<std::size_t>(c), archetype->world_.tick());
    word = next;
    return true;
}
std::uint32_t ChunkView::enabled_version() const noexcept { return archetype->chunks_[chunk_index]->enabled_version; }
std::uint64_t ChunkView::enabled_stamp() const noexcept { return archetype->chunks_[chunk_index]->enabled_stamp; }

std::uint64_t ChunkView::chunk_serial() const noexcept { return archetype->chunks_[chunk_index]->serial; }

void World::guard_writes(std::span<const TypeId> types) noexcept {
    const std::size_t n = std::min(types.size(), guarded_.size());
    for (std::size_t i = 0; i < n; ++i) guarded_[i] = types[i];
    guard_reported_.store(false, std::memory_order_relaxed);
    guarded_count_.store(static_cast<std::uint32_t>(n), std::memory_order_relaxed);
}

void World::check_guarded_write(TypeId type, const schema::Type* schema) noexcept {
    const std::uint32_t n = std::min<std::uint32_t>(guarded_count_.load(std::memory_order_relaxed), static_cast<std::uint32_t>(guarded_.size()));
    for (std::uint32_t i = 0; i < n; ++i) {
        if (guarded_[i] != type) continue;
        if (guard_reported_.exchange(true, std::memory_order_relaxed)) return;
        core::emit(core::Severity::Error, "ecs", (schema != nullptr ? std::string(schema->name) : std::string("a component")) + " written on thread " + std::to_string(platform::current_thread_id()) +
                                                     " while the transform pass reads it: writes to components the transform pass reads must not run concurrently with it");
        return;
    }
}

std::uint64_t World::writes(TypeId type) const noexcept {
    const auto it = writes_.find(type);
    return it != writes_.end() ? it->second.count.load(std::memory_order_relaxed) : 0;
}

std::uint32_t ChunkView::change_version(TypeId type) const noexcept {
    const int c = archetype->column_index(type);
    return c < 0 ? 0 : archetype->chunks_[chunk_index]->versions[static_cast<std::size_t>(c)];
}
std::uint64_t ChunkView::write_stamp(TypeId type) const noexcept {
    const int c = archetype->column_index(type);
    return c < 0 ? 0 : archetype->chunks_[chunk_index]->write_stamps[static_cast<std::size_t>(c)];
}
void ChunkView::mark_changed(TypeId type) noexcept {
    const int c = archetype->column_index(type);
    if (c >= 0) archetype->stamp(*archetype->chunks_[chunk_index], static_cast<std::size_t>(c), archetype->world_.tick());
}
std::uint64_t ChunkView::shared_value(TypeId type) const noexcept {
    for (const SharedValue& s : archetype->shared_) if (s.type == type) return s.value;
    return 0;
}

// Query

Query::Query(World& world, QueryDesc desc) : world_(world), desc_(std::move(desc)) {}

namespace {
// The enable slot of a type in an archetype: -1 without a bit, -2 absent.
std::int32_t slot_of(const Archetype& a, TypeId t) noexcept {
    const int c = a.column_index(t);
    return c < 0 ? -2 : a.columns()[static_cast<std::size_t>(c)].enable_slot;
}
bool carries(const Archetype& a, TypeId type) noexcept {
    for (const SharedValue& s : a.shared()) if (s.type == type) return true;
    return false;
}
bool is_enableable(TypeId t) noexcept {
    const schema::Type* st = schema::find_type(t);
    return st != nullptr && st->enableable;
}
}  // namespace

void Query::match() {
    if (archetype_count_seen_ != world_.archetypes_.size() || structure_seen_ != world_.structure_) {
        matched_.clear();
        filters_.clear();
        for (const auto& a : world_.archetypes_) {
            bool ok = true;
            RowFilter f;
            for (const TypeId t : desc_.all) {
                const std::int32_t s = slot_of(*a, t);
                ok = ok && s != -2;
                if (s >= 0) f.on.push_back(static_cast<std::uint32_t>(s));
            }
            for (const TypeId t : desc_.present) ok = ok && a->has(t);
            for (const TypeId t : desc_.absent) ok = ok && !a->has(t);
            // a component without a bit is never off
            for (const TypeId t : desc_.disabled) {
                const std::int32_t s = slot_of(*a, t);
                ok = ok && s >= 0;
                if (s >= 0) f.off.push_back(static_cast<std::uint32_t>(s));
            }
            for (const TypeId t : desc_.none) {
                const std::int32_t s = slot_of(*a, t);
                ok = ok && s != -1;
                if (s >= 0) f.off.push_back(static_cast<std::uint32_t>(s));
            }
            if (!desc_.any.empty()) {
                bool held = false, always = false;
                for (const TypeId t : desc_.any) {
                    const std::int32_t s = slot_of(*a, t);
                    held = held || s != -2;
                    always = always || s == -1;
                    if (s >= 0) f.any.push_back(static_cast<std::uint32_t>(s));
                }
                ok = ok && held;
                if (always) f.any.clear();
            }
            for (const TypeId t : desc_.shared_types) ok = ok && carries(*a, t);
            for (const SharedValue& s : desc_.shared) {
                bool found = false;
                for (const SharedValue& as : a->shared()) if (as.type == s.type && as.value == s.value) found = true;
                ok = ok && found;
            }
            if (!ok) continue;
            matched_.push_back(a.get());
            filters_.push_back(std::move(f));
        }
        archetype_count_seen_ = static_cast<std::uint32_t>(world_.archetypes_.size());
        structure_seen_ = world_.structure_;
    }
}

bool Query::rows_changed(std::uint64_t since, RowChange& out) {
    if (world_.replaced_at_ > since) {
        out = RowChange{RowChangeKind::Replace, 0, kNullEntity};
        return true;
    }
    match();
    const Archetype* first = nullptr;
    for (const Archetype* a : matched_)
        if (a->row_change_ > since && (first == nullptr || a->row_change_ < first->row_change_)) first = a;
    if (first == nullptr) return false;
    out = first->change_;
    return true;
}

void Query::refresh() {
    match();
    views_.clear();
    for (std::size_t i = 0; i < matched_.size(); ++i) {
        Archetype* a = matched_[i];
        const RowFilter* f = filters_[i].empty() ? nullptr : &filters_[i];
        for (std::uint32_t c = 0; c < a->chunk_count(); ++c)
            if (a->chunk_rows(c) > 0) views_.push_back(ChunkView{a, c, a->chunk_rows(c), f, desc_.include_disabled});
    }
}

namespace {
// The rows of a query's chunk as bits, word by word: the entity bit unless the query includes disabled entities.
template <typename Fn> void each_row_word(const ChunkView& v, bool include_disabled, Fn&& fn) {
    const Archetype& a = *v.archetype;
    const std::uint64_t* ent = a.entity_bits(v.chunk_index);
    const std::uint64_t* bits = a.enableable_count() == 0 ? nullptr : a.component_bits(v.chunk_index, 0);
    const std::uint32_t words = (v.count + 63) / 64;
    for (std::uint32_t w = 0; w < words; ++w) fn(w, row_bits(a, ent, bits, v.filter, v.count, w, !include_disabled));
}
}  // namespace

std::size_t Query::entity_count() {
    refresh();
    std::size_t n = 0;
    for (const ChunkView& v : views_) {
        if (desc_.include_disabled && v.filter == nullptr) { n += v.count; continue; }
        each_row_word(v, desc_.include_disabled, [&](std::uint32_t, std::uint64_t rows) { n += static_cast<std::size_t>(std::popcount(rows)); });
    }
    return n;
}

bool Query::any() {
    refresh();
    for (const ChunkView& v : views_) {
        if (desc_.include_disabled && v.filter == nullptr) return true;
        bool found = false;
        each_row_word(v, desc_.include_disabled, [&](std::uint32_t, std::uint64_t rows) { found = found || rows != 0; });
        if (found) return true;
    }
    return false;
}

void Query::set_shared_filter(std::span<const SharedValue> values) {
    if (values.empty()) desc_.shared.clear();
    for (SharedValue v : values) {
        auto& filters = desc_.shared;
        const auto it = std::find_if(filters.begin(), filters.end(), [v](SharedValue f) { return f.type == v.type; });
        if (it == filters.end()) filters.push_back(v);
        else it->value = v.value;
    }
    archetype_count_seen_ = ~std::uint32_t{0};
}

bool Query::between_steps(const char* op) const {
    // a thread outside the running pool has no recording slot and is no main thread; one beside the pool drives its own world
    bool scoped = (jobs::current_worker() == ~0u && jobs::started() && !jobs::beside_pool()) || world_.recording_slot() != 0;
    for (const std::unique_ptr<CommandBuffer>& b : world_.buffers_) scoped = scoped || b->scoped();
    if (scoped) core::emit(core::Severity::Error, "ecs", std::string(op) + ": a query operation runs on the main thread between steps; a system records commands");
    return !scoped;
}

void Query::set_enabled(bool on) {
    if (!between_steps("set_enabled")) return;
    refresh();
    const std::uint32_t tick = world_.tick();
    for (const ChunkView& v : views_) {
        Archetype::Chunk& ch = *v.archetype->chunks_[v.chunk_index];
        bool touched = false;
        each_row_word(v, desc_.include_disabled, [&](std::uint32_t w, std::uint64_t rows) {
            if (rows == 0) return;
            const std::uint64_t next = on ? ch.enabled[w] | rows : ch.enabled[w] & ~rows;
            touched = touched || next != ch.enabled[w];
            ch.enabled[w] = next;
        });
        if (touched) v.archetype->stamp_enabled(ch, tick);
    }
}

std::size_t Query::set_component_enabled(TypeId type, bool on) {
    if (!between_steps("set_component_enabled")) return 0;
    refresh();
    const std::uint32_t tick = world_.tick();
    std::size_t rows_seen = 0;
    bool any_bit = false;
    for (const ChunkView& v : views_) {
        Archetype& a = *v.archetype;
        const int c = a.column_index(type);
        if (c < 0 || a.columns_[static_cast<std::size_t>(c)].enable_slot < 0) continue;
        any_bit = true;
        Archetype::Chunk& ch = *a.chunks_[v.chunk_index];
        std::uint64_t* bits = ch.component_bits.data() + static_cast<std::size_t>(a.columns_[static_cast<std::size_t>(c)].enable_slot) * a.words_;
        bool touched = false;
        each_row_word(v, desc_.include_disabled, [&](std::uint32_t w, std::uint64_t rows) {
            rows_seen += static_cast<std::size_t>(std::popcount(rows));
            const std::uint64_t next = on ? bits[w] | rows : bits[w] & ~rows;
            touched = touched || next != bits[w];
            bits[w] = next;
        });
        if (touched) a.stamp(ch, static_cast<std::size_t>(c), tick);
    }
    if (!any_bit && !is_enableable(type)) core::emit(core::Severity::Error, "ecs", "set_component_enabled: the component type is not enableable (declare it with enableable())");
    return rows_seen;
}

namespace {

template <class Removed>
std::size_t erase_destroyed_links(World& w, Entity parent, Removed removed) {
    Children* c = w.get<Children>(parent);
    if (c == nullptr) return 0;
    const auto examined = c->entities.size();
    auto& refs = c->entities;
    refs.erase(std::remove_if(refs.begin(), refs.end(), removed), refs.end());
    if (c->entities.empty()) w.remove(parent, type_id<Children>());
    return examined;
}

struct DestroyedChildren {
    std::vector<Entity> parents;
    std::unordered_set<std::uint64_t> seen_parents;
    std::unordered_set<std::uint64_t> children;

    void record(const World& w, Entity child) {
        const Entity parent = parent_of(w, child);
        if (!parent.valid()) return;
        children.insert(child.id());
        if (seen_parents.insert(parent.id()).second) parents.push_back(parent);
    }

    std::size_t unlink(World& w) const {
        std::size_t examined = 0;
        for (const Entity parent : parents)
            examined += erase_destroyed_links(w, parent, [&](schema::EntityRef ref) { return children.contains(ref.id); });
        return examined;
    }
};

}  // namespace

std::size_t Query::destroy_entities() {
    if (!between_steps("destroy_entities")) return 0;
    refresh();
    World& w = world_;
    DestroyedChildren links;
    std::size_t destroyed = 0;
    std::vector<Entity> rows;
    std::size_t view = 0;
    for (std::size_t i = 0; i < matched_.size(); ++i) {
        Archetype& a = *matched_[i];
        // this archetype's views, in chunk order
        const std::size_t first = view;
        while (view < views_.size() && views_[view].archetype == &a) ++view;
        bool whole = true;
        rows.clear();
        for (std::size_t k = first; k < view; ++k)
            each_row_word(views_[k], desc_.include_disabled, [&](std::uint32_t word, std::uint64_t bits) {
                const std::uint32_t in_word = std::min<std::uint32_t>(64, views_[k].count - word * 64);
                if (bits != (in_word == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << in_word) - 1)) whole = false;
                for (; bits != 0; bits &= bits - 1) rows.push_back(a.chunks_[views_[k].chunk_index]->entities[word * 64 + static_cast<std::uint32_t>(std::countr_zero(bits))]);
            });
        if (rows.empty()) continue;
        if (a.has(type_id<Parent>()))
            for (const Entity e : rows) links.record(w, e);
        if (!whole || rows.size() != a.entities_) {
            for (const Entity e : rows) w.destroy_row(e);
            destroyed += rows.size();
            continue;
        }
        if (g_entity_destroy_hook_count != 0)
            for (const Entity e : rows)
                for (unsigned h = 0; h < g_entity_destroy_hook_count; ++h) g_entity_destroy_hooks[h](w, e);
        // every row goes: the state per-row destroys in this order leave, without the swaps
        for (const Entity e : rows) {
            w.free_.push_back(e.index);
            w.locations_[e.index] = World::Location{};
        }
        w.alive_ -= rows.size();
        destroyed += rows.size();
        for (std::uint32_t ci = 0; ci < a.chunk_count(); ++ci) {
            Archetype::Chunk& ch = *a.chunks_[ci];
            if (ch.count == 0) continue;
            if (ci == 0) a.make_writable(0);
            if (ch.owned)
                for (std::size_t k = 0; k < a.columns_.size(); ++k) {
                    const Archetype::Column& col = a.columns_[k];
                    if (!col.trivial) for (std::uint32_t r = 0; r < ch.count; ++r) col.schema->destroy(a.cell(ci, static_cast<int>(k), r));
                    std::memset(ch.data + col.offset, 0, static_cast<std::size_t>(col.size) * ch.count);
                }
            std::fill(ch.enabled.begin(), ch.enabled.end(), ~std::uint64_t{0});
            std::fill(ch.component_bits.begin(), ch.component_bits.end(), ~std::uint64_t{0});
            ++ch.enabled_stamp;
            ch.count = 0;
        }
        a.entities_ = 0;
        a.free_hint_ = 0;
        w.change_ = RowChange{RowChangeKind::Destroy, 0, rows.front()};
        a.count_row_change();
        while (a.chunks_.size() > 1) {
            if (!a.chunks_.back()->owned) --a.mapped_;
            a.chunks_.pop_back();
        }
    }
    w.destroy_links_examined_ += links.unlink(w);
    return destroyed;
}

std::vector<TypeId> Query::read_set() const {
    std::vector<TypeId> r(desc_.all);
    r.insert(r.end(), desc_.any.begin(), desc_.any.end());
    r.insert(r.end(), desc_.present.begin(), desc_.present.end());
    r.insert(r.end(), desc_.disabled.begin(), desc_.disabled.end());
    // an enableable type in `none` is read: its bits decide the rows
    for (const TypeId t : desc_.none) if (is_enableable(t)) r.push_back(t);
    return r;
}
std::vector<TypeId> Query::write_set() const { return {}; }

// CommandBuffer

CommandKey CommandBuffer::current_key() const noexcept {
    if (scoped()) return key_;
    // outside every scope: the main thread records in group 0, a worker behind every keyed record
    return slot_ == 0 ? CommandKey{world_->epoch_, 0, 0} : CommandKey{world_->epoch_, kLooseGroup, slot_};
}

std::uint32_t CommandBuffer::current_scope() {
    std::uint32_t& s = scoped() ? scope_ : loose_scope_;
    if (s == kNoScope || s >= scope_placeholders_.size()) {
        if (scope_placeholders_.size() >= kMaxScopes) core::emit(core::Severity::Fatal, "ecs", "more than 2 097 152 command scopes on one job worker between two playbacks");
        s = static_cast<std::uint32_t>(scope_placeholders_.size());
        scope_placeholders_.push_back(0);
    }
    return s;
}

void CommandBuffer::open_segment() {
    const CommandKey key = current_key();
    const std::uint32_t scope = current_scope();
    if (segments_.empty() || segments_.back().scope != scope || segments_.back().key != key)
        segments_.push_back(Segment{key, scope, static_cast<std::uint32_t>(ops_.size())});
    open_ = true;
}

void CommandBuffer::push(const Record& r) {
    // the open segment stays valid until a scope opens or closes; else the epoch moves it
    if (!open_ || (!scoped() && segments_.back().key.epoch != world_->epoch_)) open_segment();
    ops_.push_back(r);
}

std::uint32_t CommandBuffer::append(const void* bytes, std::size_t size) {
    const auto off = static_cast<std::uint32_t>(data_.size());
    if (size != 0) data_.insert(data_.end(), static_cast<const std::uint8_t*>(bytes), static_cast<const std::uint8_t*>(bytes) + size);
    return off;
}

Entity CommandBuffer::create(std::span<const TypeId> types) {
    const std::uint32_t scope = current_scope();
    const std::uint32_t n = scope_placeholders_[scope]++;
    // the generation names the scope (worker slot and scope index), the index the create within it
    const Entity placeholder{0xFFFFFFFFu - n, kPlaceholder | (static_cast<std::uint32_t>(slot_) << kScopeBits) | scope};
    std::uint32_t off = last_types_;
    const bool same = last_types_ != kNoScope && last_types_size_ == types.size_bytes() && std::size_t{last_types_} + last_types_size_ <= data_.size() &&
                      (types.empty() || std::memcmp(data_.data() + last_types_, types.data(), types.size_bytes()) == 0);
    if (!same) {
        off = append(types.data(), types.size_bytes());
        last_types_ = off;
        last_types_size_ = static_cast<std::uint32_t>(types.size_bytes());
    }
    push(Record{Op::Create, false, placeholder, 0, off, static_cast<std::uint32_t>(types.size_bytes()), 0});
    return placeholder;
}
void CommandBuffer::destroy(Entity e) { push(Record{Op::Destroy, false, e, 0, 0, 0, 0}); }
void CommandBuffer::add(Entity e, TypeId type) { push(Record{Op::Add, false, e, type, 0, 0, 0}); }
void CommandBuffer::remove(Entity e, TypeId type) { push(Record{Op::Remove, false, e, type, 0, 0, 0}); }
void CommandBuffer::set(Entity e, TypeId type, const void* value, std::size_t size) {
    const schema::Type* st = schema::find_type(type);
    if (st == nullptr || st->trivial || st->size != size) { set_trivial(e, type, value, size); return; }
    // copied into an owned block: the caller's object may be gone at playback
    Owned o{st, std::make_unique<std::uint8_t[]>(size)};
    st->copy(o.bytes.get(), value);
    owned_.push_back(std::move(o));
    push(Record{Op::Set, true, e, type, static_cast<std::uint32_t>(owned_.size() - 1), static_cast<std::uint32_t>(size), 0});
}
void* CommandBuffer::set_in_place(Entity e, TypeId type) JAGE_LIFETIMEBOUND {
    const schema::Type* st = schema::find_type(type);
    if (st == nullptr || st->trivial || st->defaults == nullptr) return nullptr;
    Owned o{st, std::make_unique<std::uint8_t[]>(st->size)};
    st->copy(o.bytes.get(), st->defaults);
    void* p = o.bytes.get();
    owned_.push_back(std::move(o));
    push(Record{Op::Set, true, e, type, static_cast<std::uint32_t>(owned_.size() - 1), st->size, 0});
    return p;
}
void CommandBuffer::set_trivial(Entity e, TypeId type, const void* value, std::size_t size) {
    const std::uint32_t off = append(value, size);
    push(Record{Op::Set, false, e, type, off, static_cast<std::uint32_t>(size), 0});
}
void CommandBuffer::set_enabled(Entity e, bool enabled) { push(Record{Op::Enable, enabled, e, 0, 0, 0, 0}); }
void CommandBuffer::set_shared(Entity e, SharedValue sv) { push(Record{Op::Shared, false, e, sv.type, 0, 0, sv.value}); }
void CommandBuffer::remove_shared(Entity e, TypeId type) { push(Record{Op::Shared, true, e, type, 0, 0, 0}); }
void CommandBuffer::note_instantiated(Entity placeholder, Entity source) { instantiated_sources_[placeholder.id()] = source; }
void CommandBuffer::set_component_enabled(Entity e, TypeId type, bool enabled) { push(Record{Op::EnableComponent, enabled, e, type, 0, 0, 0}); }
void CommandBuffer::clear() noexcept {
    for (Owned& o : owned_) o.type->destroy(o.bytes.get());
    owned_.clear();
    ops_.clear();
    data_.clear();
    segments_.clear();
    scope_placeholders_.clear();
    instantiated_sources_.clear();
    scope_ = kNoScope;
    loose_scope_ = kNoScope;
    open_ = false;
    last_types_ = kNoScope;
    last_types_size_ = 0;
}

CommandScope::CommandScope(World& world, std::uint32_t group, std::uint64_t item) : buffer_(&world.command_slot(world.recording_slot())) {
    CommandBuffer& b = *buffer_;
    saved_key_ = b.key_;
    saved_scope_ = b.scope_;
    saved_scoped_ = b.scoped();
    b.key_ = CommandKey{world.epoch_, group, item};
    b.scope_ = CommandBuffer::kNoScope;  // a placeholder scope of its own, allocated on the first recording
    b.set_scoped(true);
    b.open_ = false;
}

CommandScope::~CommandScope() {
    CommandBuffer& b = *buffer_;
    b.key_ = saved_key_;
    b.scope_ = saved_scope_;
    b.set_scoped(saved_scoped_);
    b.open_ = false;
}

// Live World handle registry: lock-free atomic reads without dereferencing the pointer, immortal id slots for ABA-free C# checks.
namespace {
// The id and the row changes, as C# reads them; the rest keeps one world's writes off another's line.
struct LiveSlot {
    std::atomic<std::uint64_t> id{0};
    std::atomic<std::uint64_t> row_changes{0};
    std::array<std::uint64_t, 14> apart{};
};
static_assert(sizeof(std::atomic<std::uint64_t>) == sizeof(std::uint64_t) && sizeof(LiveSlot) == 128);

struct LiveWorldRegistry {
    static constexpr std::size_t kInline = 16;
    static constexpr std::size_t kHashCap = 4096;
    static constexpr std::size_t kHashMask = kHashCap - 1;
    static constexpr std::size_t kBlockSlots = 512;
    static constexpr std::size_t kMaxBlocks = 64;

    std::mutex mutex;
    std::atomic<std::uint64_t> seq{0};
    std::atomic<std::uint32_t> live_count{0};
    std::atomic<bool> overflow_active{false};
    std::array<std::atomic<std::uintptr_t>, kInline> inline_ptrs{};
    std::array<std::atomic<std::uint32_t>, kInline> inline_slots{};
    std::array<std::atomic<std::uintptr_t>, kHashCap> hash_ptrs{};
    std::array<std::atomic<std::uint32_t>, kHashCap> hash_slots{};
    std::array<LiveSlot, kBlockSlots> block0{};
    std::array<std::atomic<LiveSlot*>, kMaxBlocks> blocks{};
    std::vector<std::pair<std::uintptr_t, std::uint32_t>> live_list;
    std::unordered_map<std::uintptr_t, std::uint32_t> overflow;
    std::vector<std::uint32_t> free_slots;
    std::uint32_t next_slot = 0;

    LiveWorldRegistry() { blocks[0].store(block0.data(), std::memory_order_relaxed); }

    static std::size_t hash_ptr(std::uintptr_t p) noexcept {
        std::uint64_t x = static_cast<std::uint64_t>(p);
        x ^= x >> 33;
        x *= 0xFF51AFD7ED558CCDULL;
        x ^= x >> 33;
        x *= 0xC4CEB9FE1A85EC53ULL;
        x ^= x >> 33;
        return static_cast<std::size_t>(x);
    }

    LiveSlot* slot_ptr(std::uint32_t slot) const noexcept {
        const std::size_t b = slot / kBlockSlots;
        if (b >= kMaxBlocks) return nullptr;
        LiveSlot* base = blocks[b].load(std::memory_order_acquire);
        return base != nullptr ? base + (slot % kBlockSlots) : nullptr;
    }

    std::uint32_t alloc_slot_locked() {
        if (!free_slots.empty()) {
            const std::uint32_t s = free_slots.back();
            free_slots.pop_back();
            return s;
        }
        if (next_slot >= kMaxBlocks * kBlockSlots) {
            core::emit(core::Severity::Error, "ecs", "live world slot table is full (32768 concurrent worlds)");
            return 0xFFFFFFFFu;
        }
        const std::uint32_t s = next_slot++;
        const std::size_t b = s / kBlockSlots;
        if (blocks[b].load(std::memory_order_relaxed) == nullptr) {
            auto* blk = new (std::nothrow) LiveSlot[kBlockSlots]{};
            if (blk == nullptr) {
                core::emit(core::Severity::Error, "ecs", "live world slot block allocation failed");
                return 0xFFFFFFFFu;
            }
            blocks[b].store(blk, std::memory_order_release);
        }
        return s;
    }

    void hash_insert_locked(std::uintptr_t addr, std::uint32_t slot) {
        std::size_t idx = hash_ptr(addr) & kHashMask;
        for (std::size_t step = 0; step < kHashCap; ++step) {
            const std::uintptr_t k = hash_ptrs[idx].load(std::memory_order_relaxed);
            if (k == 0 || k == addr) {
                hash_ptrs[idx].store(addr, std::memory_order_relaxed);
                hash_slots[idx].store(slot, std::memory_order_relaxed);
                return;
            }
            idx = (idx + 1) & kHashMask;
        }
    }

    void hash_erase_locked(std::uintptr_t addr) {
        std::size_t idx = hash_ptr(addr) & kHashMask;
        for (std::size_t step = 0; step < kHashCap; ++step) {
            const std::uintptr_t k = hash_ptrs[idx].load(std::memory_order_relaxed);
            if (k == 0) return;
            if (k == addr) {
                std::size_t hole = idx;
                std::size_t cur = (hole + 1) & kHashMask;
                while (true) {
                    const std::uintptr_t ck = hash_ptrs[cur].load(std::memory_order_relaxed);
                    if (ck == 0) break;
                    const std::size_t home = hash_ptr(ck) & kHashMask;
                    if (((hole - home) & kHashMask) < ((cur - home) & kHashMask)) {
                        hash_ptrs[hole].store(ck, std::memory_order_relaxed);
                        hash_slots[hole].store(hash_slots[cur].load(std::memory_order_relaxed), std::memory_order_relaxed);
                        hole = cur;
                    }
                    cur = (cur + 1) & kHashMask;
                }
                hash_ptrs[hole].store(0, std::memory_order_relaxed);
                hash_slots[hole].store(0, std::memory_order_relaxed);
                return;
            }
            idx = (idx + 1) & kHashMask;
        }
    }

    void seq_begin_write() noexcept {
        seq.store(seq.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
    }
    void seq_end_write() noexcept {
        seq.store(seq.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }
    void maybe_recover_overflow_locked() {
        if (!overflow_active.load(std::memory_order_relaxed) || live_list.size() > kHashCap / 4) return;
        for (std::size_t i = 0; i < kHashCap; ++i) {
            hash_ptrs[i].store(0, std::memory_order_relaxed);
            hash_slots[i].store(0, std::memory_order_relaxed);
        }
        for (const auto& [a, s] : live_list) hash_insert_locked(a, s);
        overflow.clear();
        overflow_active.store(false, std::memory_order_relaxed);
    }

    // the slot's count of row changes, null when the table is full
    std::atomic<std::uint64_t>* add(const World& w, std::uint32_t& slot_out) {
        const auto addr = reinterpret_cast<std::uintptr_t>(&w);
        std::lock_guard lock(mutex);
        const std::uint32_t slot = alloc_slot_locked();
        slot_out = slot;
        LiveSlot* const p = slot_ptr(slot);
        if (p != nullptr) p->id.store(w.id(), std::memory_order_release);
        seq_begin_write();
        const std::size_t prev = live_list.size();
        live_list.emplace_back(addr, slot);
        if (live_list.size() <= kInline) {
            inline_ptrs[prev].store(addr, std::memory_order_relaxed);
            inline_slots[prev].store(slot, std::memory_order_relaxed);
        }
        if (!overflow_active.load(std::memory_order_relaxed) && live_list.size() <= kHashCap / 2) {
            hash_insert_locked(addr, slot);
        } else {
            if (!overflow_active.load(std::memory_order_relaxed)) {
                for (const auto& [a, s] : live_list) overflow[a] = s;
                overflow_active.store(true, std::memory_order_relaxed);
            } else {
                overflow[addr] = slot;
            }
        }
        live_count.store(static_cast<std::uint32_t>(live_list.size()), std::memory_order_relaxed);
        seq_end_write();
        return p != nullptr ? &p->row_changes : nullptr;
    }

    void remove(const World& w, std::uint32_t& slot_in) {
        const auto addr = reinterpret_cast<std::uintptr_t>(&w);
        std::lock_guard lock(mutex);
        const std::uint32_t slot = slot_in;
        slot_in = 0xFFFFFFFFu;
        if (slot != 0xFFFFFFFFu) {
            if (LiveSlot* p = slot_ptr(slot)) {
                p->id.store(0, std::memory_order_release);
                p->row_changes.fetch_add(1, std::memory_order_relaxed);
            }
        }
        seq_begin_write();
        for (std::size_t i = 0; i < live_list.size(); ++i) {
            if (live_list[i].first == addr) {
                live_list[i] = live_list.back();
                live_list.pop_back();
                break;
            }
        }
        if (overflow_active.load(std::memory_order_relaxed)) {
            overflow.erase(addr);
            maybe_recover_overflow_locked();
        } else {
            hash_erase_locked(addr);
        }
        if (live_list.size() <= kInline) {
            for (std::size_t i = 0; i < live_list.size(); ++i) {
                inline_ptrs[i].store(live_list[i].first, std::memory_order_relaxed);
                inline_slots[i].store(live_list[i].second, std::memory_order_relaxed);
            }
        }
        live_count.store(static_cast<std::uint32_t>(live_list.size()), std::memory_order_relaxed);
        seq_end_write();
        if (slot != 0xFFFFFFFFu) free_slots.push_back(slot);
    }

    const std::atomic<std::uint64_t>* lookup(const void* ptr, std::uint64_t* id_out) {
        if (ptr == nullptr) {
            if (id_out != nullptr) *id_out = 0;
            return nullptr;
        }
        const auto addr = reinterpret_cast<std::uintptr_t>(ptr);
        for (int tries = 0; tries < 8; ++tries) {
            const std::uint64_t s1 = seq.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0) continue;
            if (overflow_active.load(std::memory_order_relaxed)) break;
            const std::uint32_t n = live_count.load(std::memory_order_relaxed);
            std::uint32_t found = 0xFFFFFFFFu;
            if (n <= kInline) {
                for (std::uint32_t i = 0; i < n; ++i) {
                    if (inline_ptrs[i].load(std::memory_order_relaxed) == addr) {
                        found = inline_slots[i].load(std::memory_order_relaxed);
                        break;
                    }
                }
            } else {
                std::size_t idx = hash_ptr(addr) & kHashMask;
                for (std::size_t step = 0; step < kHashCap; ++step) {
                    const std::uintptr_t k = hash_ptrs[idx].load(std::memory_order_relaxed);
                    if (k == 0) break;
                    if (k == addr) {
                        found = hash_slots[idx].load(std::memory_order_relaxed);
                        break;
                    }
                    idx = (idx + 1) & kHashMask;
                }
            }
            const LiveSlot* slot = found != 0xFFFFFFFFu ? slot_ptr(found) : nullptr;
            const std::uint64_t id = slot != nullptr ? slot->id.load(std::memory_order_relaxed) : 0;
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq.load(std::memory_order_acquire) == s1) {
                if (id_out != nullptr) *id_out = id;
                return id != 0 ? &slot->id : nullptr;
            }
        }
        std::lock_guard lock(mutex);
        std::uint32_t found = 0xFFFFFFFFu;
        if (overflow_active.load(std::memory_order_relaxed)) {
            if (const auto it = overflow.find(addr); it != overflow.end()) found = it->second;
        } else {
            for (const auto& [a, s] : live_list) {
                if (a == addr) { found = s; break; }
            }
        }
        const LiveSlot* slot = found != 0xFFFFFFFFu ? slot_ptr(found) : nullptr;
        const std::uint64_t id = slot != nullptr ? slot->id.load(std::memory_order_acquire) : 0;
        if (id_out != nullptr) *id_out = id;
        return id != 0 ? &slot->id : nullptr;
    }
};

LiveWorldRegistry& live_worlds() {
    static auto* reg = new LiveWorldRegistry();
    return *reg;
}
}  // namespace

bool world_alive(const void* ptr) noexcept { return live_worlds().lookup(ptr, nullptr) != nullptr; }
const std::atomic<std::uint64_t>* world_live_slot(const void* ptr, std::uint64_t* id_out) noexcept { return live_worlds().lookup(ptr, id_out); }

// World

World::World() : id_(g_next_world_id.fetch_add(1, std::memory_order_relaxed)) {
    buffers_.push_back(std::unique_ptr<CommandBuffer>(new CommandBuffer(*this, 0)));
    command_barrier();
    epoch_ = 0;
    if (std::atomic<std::uint64_t>* changes = live_worlds().add(*this, live_slot_index_)) row_changes_ = changes;
}
void on_world_destroy(WorldDestroyHook hook) {
    for (unsigned i = 0; i < g_destroy_hook_count; ++i) if (g_destroy_hooks[i] == hook) return;
    if (hook == nullptr) { core::emit(core::Severity::Error, "ecs", "on_world_destroy: a null hook"); return; }
    if (g_destroy_hook_count == kMaxWorldDestroyHooks) { core::emit(core::Severity::Fatal, "ecs", "on_world_destroy: no room for another hook"); return; }
    g_destroy_hooks[g_destroy_hook_count++] = hook;
}
void on_world_playback(WorldPlaybackHook hook) {
    for (unsigned i = 0; i < g_playback_hook_count; ++i) if (g_playback_hooks[i] == hook) return;
    if (hook == nullptr) { core::emit(core::Severity::Error, "ecs", "on_world_playback: a null hook"); return; }
    if (g_playback_hook_count == kMaxWorldPlaybackHooks) { core::emit(core::Severity::Fatal, "ecs", "on_world_playback: no room for another hook"); return; }
    g_playback_hooks[g_playback_hook_count++] = hook;
}

void on_entity_instantiate(EntityInstantiateHook hook) {
    for (unsigned i = 0; i < g_instantiate_hook_count; ++i) if (g_instantiate_hooks[i] == hook) return;
    if (hook == nullptr) { core::emit(core::Severity::Error, "ecs", "on_entity_instantiate: a null hook"); return; }
    if (g_instantiate_hook_count == kMaxEntityHooks) { core::emit(core::Severity::Fatal, "ecs", "on_entity_instantiate: no room for another hook"); return; }
    g_instantiate_hooks[g_instantiate_hook_count++] = hook;
}

void on_entity_destroy(EntityDestroyHook hook) {
    for (unsigned i = 0; i < g_entity_destroy_hook_count; ++i) if (g_entity_destroy_hooks[i] == hook) return;
    if (hook == nullptr) { core::emit(core::Severity::Error, "ecs", "on_entity_destroy: a null hook"); return; }
    if (g_entity_destroy_hook_count == kMaxEntityHooks) { core::emit(core::Severity::Fatal, "ecs", "on_entity_destroy: no room for another hook"); return; }
    g_entity_destroy_hooks[g_entity_destroy_hook_count++] = hook;
}

World::~World() {
    for (unsigned i = 0; i < g_destroy_hook_count; ++i) g_destroy_hooks[i](*this);
    row_changes_ = &own_row_changes_;
    live_worlds().remove(*this, live_slot_index_);
    // no swap-remove per entity, so mapped chunks are never copied just to be dropped
    for (const std::unique_ptr<Archetype>& a : archetypes_) {
        if (a->trivial_) continue;
        for (const std::unique_ptr<Archetype::Chunk>& ch : a->chunks_)
            for (const Archetype::Column& c : a->columns_) {
                if (c.trivial) continue;
                for (std::uint32_t r = 0; r < ch->count; ++r) c.schema->destroy(ch->data + c.offset + static_cast<std::size_t>(c.size) * r);
            }
    }
}

Archetype* World::archetype_for(std::span<const TypeId> types, std::span<const SharedValue> shared) JAGE_LIFETIMEBOUND {
    std::vector<TypeId> sorted(types.begin(), types.end());
    std::sort(sorted.begin(), sorted.end());
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    std::vector<SharedValue> sh(shared.begin(), shared.end());
    std::sort(sh.begin(), sh.end(), [](const SharedValue& a, const SharedValue& b) { return a.type < b.type; });
    std::uint64_t key = 0x9E3779B97F4A7C15ULL;
    for (const TypeId t : sorted) key = core::hash_combine(key, t);
    for (const SharedValue& s : sh) key = core::hash_combine(core::hash_combine(key, s.type ^ 0xA5A5A5A5ULL), s.value);
    if (const auto it = archetype_index_.find(key); it != archetype_index_.end()) return it->second;
    for (const TypeId t : sorted) {
        if (schema::find_type(t) == nullptr) {
            core::emit(core::Severity::Error, "ecs", "archetype names a component type the schema registry does not know");
            return nullptr;
        }
    }
    std::unique_ptr<Archetype> made(new Archetype(*this, sorted, sh));
    if (made->capacity_ == 0) {
        std::size_t row_bytes = 0;
        std::string names;
        for (const Archetype::Column& c : made->columns_) {
            row_bytes += c.size;
            if (!names.empty()) names += ", ";
            names += c.schema->name;
        }
        core::emit(core::Severity::Error, "ecs", "refused: a row of " + std::to_string(row_bytes) + " bytes (" + names + ") does not fit one " + std::to_string(kChunkSize) +
                   "-byte chunk (limit " + std::to_string(max_row_bytes(made->columns_.size())) + " bytes with " + std::to_string(made->columns_.size()) + " component type(s))");
        return nullptr;
    }
    archetypes_.push_back(std::move(made));
    archetype_index_[key] = archetypes_.back().get();
    return archetypes_.back().get();
}

Entity World::create(std::span<const TypeId> types) {
    Archetype* target = nullptr;
    if (implications().empty()) {
        target = archetype_for(types, {});
    } else {
        std::vector<TypeId> all(types.begin(), types.end());
        add_implied(all);
        target = archetype_for(all, {});
    }
    return target == nullptr ? kNullEntity : create_in(target);
}

Entity World::create_in(Archetype* target) {
    std::uint32_t index;
    if (!free_.empty()) { index = free_.back(); free_.pop_back(); }
    else { index = static_cast<std::uint32_t>(generations_.size()); generations_.push_back(0); locations_.push_back({}); }
    if (++generations_[index] >= CommandBuffer::kPlaceholder) generations_[index] = 1;  // the high bit marks placeholders
    const Entity e{index, generations_[index]};
    change_ = RowChange{RowChangeKind::Create, 0, e};
    place(e, target);
    ++alive_;
    return e;
}

void World::place(Entity e, Archetype* a) {
    const std::uint32_t packed = a->add_row(e);
    locations_[e.index] = Location{a, packed >> 16, packed & 0xFFFFu};
}

void World::unplace(Entity e) {
    Location& loc = locations_[e.index];
    Entity moved;
    loc.archetype->remove_row(loc.chunk, loc.row, &moved);
    if (moved.valid()) locations_[moved.index] = Location{loc.archetype, loc.chunk, loc.row};
    loc = Location{};
}

void World::destroy(Entity e) {
    if (!alive(e)) return;
    const Entity parent = parent_of(*this, e);
    destroy_row(e);
    if (parent.valid())
        destroy_links_examined_ += erase_destroyed_links(*this, parent, [&](schema::EntityRef ref) { return ref.id == e.id(); });
}

void World::destroy_entities(std::vector<Entity> entities) {
    DestroyedChildren links;
    for (const Entity e : entities) {
        if (!alive(e)) continue;
        links.record(*this, e);
        destroy_row(e);
    }
    destroy_links_examined_ += links.unlink(*this);
}

void World::destroy_row(Entity e) {
    for (unsigned i = 0; i < g_entity_destroy_hook_count; ++i) g_entity_destroy_hooks[i](*this, e);
    change_ = RowChange{RowChangeKind::Destroy, 0, e};
    unplace(e);
    free_.push_back(e.index);
    --alive_;
}

bool World::alive(Entity e) const noexcept {
    return e.valid() && e.index < generations_.size() && generations_[e.index] == e.generation && locations_[e.index].archetype != nullptr;
}

namespace {
// An enableable column's bit from one row to another (the target row's bit starts on).
void copy_bit(const Archetype& from, std::uint32_t fchunk, std::uint32_t frow, int fcol, Archetype& to, std::uint32_t tchunk, std::uint32_t trow, int tcol) noexcept {
    const std::int32_t fs = from.columns()[static_cast<std::size_t>(fcol)].enable_slot, ts = to.columns()[static_cast<std::size_t>(tcol)].enable_slot;
    if (fs < 0 || ts < 0) return;
    if (((from.component_bits(fchunk, static_cast<std::uint32_t>(fs))[frow / 64] >> (frow % 64)) & 1u) != 0) return;
    auto* bits = const_cast<std::uint64_t*>(to.component_bits(tchunk, static_cast<std::uint32_t>(ts)));
    bits[trow / 64] &= ~(std::uint64_t{1} << (trow % 64));
}
}  // namespace

bool World::move_entity(Entity e, Archetype* to) {
    if (to == nullptr) return false;
    Location from = locations_[e.index];
    if (from.archetype == to) return true;
    // copy the shared columns, then unplace from the old archetype
    const std::uint32_t packed = to->add_row(e);
    const std::uint32_t nchunk = packed >> 16, nrow = packed & 0xFFFFu;
    for (std::size_t k = 0; k < to->columns_.size(); ++k) {
        const int src = from.archetype->column_index(to->columns_[k].type);
        if (src < 0) continue;
        void* dst = to->cell(nchunk, static_cast<int>(k), nrow);
        const void* s = from.archetype->cell(from.chunk, src, from.row);
        if (to->columns_[k].trivial) std::memcpy(dst, s, to->columns_[k].size);
        else { to->columns_[k].schema->destroy(dst); to->columns_[k].schema->copy(dst, s); }
        copy_bit(*from.archetype, from.chunk, from.row, src, *to, nchunk, nrow, static_cast<int>(k));
    }
    const bool en = (from.archetype->chunks_[from.chunk]->enabled[from.row / 64] >> (from.row % 64)) & 1u;
    Entity moved;
    from.archetype->remove_row(from.chunk, from.row, &moved);
    if (moved.valid()) locations_[moved.index] = Location{from.archetype, from.chunk, from.row};
    locations_[e.index] = Location{to, nchunk, nrow};
    if (!en) to->chunks_[nchunk]->enabled[nrow / 64] &= ~(std::uint64_t{1} << (nrow % 64));
    return true;
}

bool World::add(Entity e, TypeId type) {
    if (!alive(e)) return false;
    if (has(e, type)) return true;
    const Archetype* a = locations_[e.index].archetype;
    std::vector<TypeId> types;
    for (const auto& c : a->columns_) types.push_back(c.type);
    types.push_back(type);
    add_implied(types);
    change_ = RowChange{RowChangeKind::Add, type, e};
    return move_entity(e, archetype_for(types, a->shared_)) && has(e, type);
}

bool World::can_add(Entity e, TypeId type) const noexcept {
    if (!alive(e)) return false;
    const Archetype* a = locations_[e.index].archetype;
    const schema::Type* st = schema::find_type(type);
    if (a->has(type) || st == nullptr) return true;  // an unknown type adds no column
    std::size_t row_bytes = st->size;
    for (const auto& c : a->columns_) row_bytes += c.size;
    return chunk_capacity(a->columns_.size() + 1, row_bytes) != 0;
}

void World::remove(Entity e, TypeId type) {
    if (!alive(e) || !has(e, type)) return;
    const Archetype* a = locations_[e.index].archetype;
    std::vector<TypeId> types;
    for (const auto& c : a->columns_) if (c.type != type) types.push_back(c.type);
    change_ = RowChange{RowChangeKind::Remove, type, e};
    move_entity(e, archetype_for(types, a->shared_));
}

Entity World::instantiate(Entity prefab) {
    if (!alive(prefab)) return kNullEntity;
    std::vector<TypeId> types;
    bool marked = false, hidden = false;
    for (const auto& c : locations_[prefab.index].archetype->columns_) {
        if (is_prefab_component(c.type)) { marked = true; hidden = hidden || is_prefab_disabled_component(c.type); continue; }
        types.push_back(c.type);
    }
    const std::vector<SharedValue> shared = locations_[prefab.index].archetype->shared_;
    std::uint32_t index;
    if (!free_.empty()) { index = free_.back(); free_.pop_back(); }
    else { index = static_cast<std::uint32_t>(generations_.size()); generations_.push_back(0); locations_.push_back({}); }
    if (++generations_[index] >= CommandBuffer::kPlaceholder) generations_[index] = 1;
    const Entity e{index, generations_[index]};
    change_ = RowChange{RowChangeKind::Instantiate, 0, e};
    place(e, archetype_for(types, shared));
    ++alive_;
    const Location from = locations_[prefab.index];
    const Location to = locations_[e.index];
    for (std::size_t k = 0; k < to.archetype->columns_.size(); ++k) {
        const Archetype::Column& c = to.archetype->columns_[k];
        void* dst = to.archetype->cell(to.chunk, static_cast<int>(k), to.row);
        const int fc = from.archetype->column_index(c.type);
        const void* src = from.archetype->cell(from.chunk, fc, from.row);
        if (c.trivial) std::memcpy(dst, src, c.size);
        else { c.schema->destroy(dst); c.schema->copy(dst, src); }
        copy_bit(*from.archetype, from.chunk, from.row, fc, *to.archetype, to.chunk, to.row, static_cast<int>(k));
    }
    if ((!enabled(prefab) && !marked) || hidden) set_enabled(e, false);
    for (unsigned i = 0; i < g_instantiate_hook_count; ++i) g_instantiate_hooks[i](*this, prefab, e);
    return e;
}

bool World::has(Entity e, TypeId type) const noexcept { return alive(e) && locations_[e.index].archetype->has(type); }

void* World::get(Entity e, TypeId type) noexcept JAGE_LIFETIMEBOUND {
    if (!alive(e)) return nullptr;
    const Location& l = locations_[e.index];
    const int c = l.archetype->column_index(type);
    if (c < 0) return nullptr;
    l.archetype->make_writable(l.chunk);
    l.archetype->stamp(*l.archetype->chunks_[l.chunk], static_cast<std::size_t>(c), tick_);
    return l.archetype->cell(l.chunk, c, l.row);
}

const void* World::get_read(Entity e, TypeId type) const noexcept JAGE_LIFETIMEBOUND {
    if (!alive(e)) return nullptr;
    const Location& l = locations_[e.index];
    const int c = l.archetype->column_index(type);
    return c < 0 ? nullptr : l.archetype->cell(l.chunk, c, l.row);
}

ChunkView World::chunk_of(Entity e) const noexcept {
    if (!alive(e)) return {};
    const Location& l = locations_[e.index];
    return ChunkView{l.archetype, l.chunk, l.archetype->chunk_rows(l.chunk), nullptr, true};
}

std::uint32_t World::change_version(Entity e, TypeId type) const noexcept {
    if (!alive(e)) return 0;
    const Location& l = locations_[e.index];
    const int c = l.archetype->column_index(type);
    return c < 0 ? 0 : l.archetype->chunks_[l.chunk]->versions[static_cast<std::size_t>(c)];
}

void World::set_enabled(Entity e, bool en) {
    if (!alive(e)) return;
    const Location& l = locations_[e.index];
    l.archetype->stamp_enabled(*l.archetype->chunks_[l.chunk], tick_);
    auto& bits = l.archetype->chunks_[l.chunk]->enabled[l.row / 64];
    if (en) bits |= (std::uint64_t{1} << (l.row % 64)); else bits &= ~(std::uint64_t{1} << (l.row % 64));
}

bool World::unwritten(Entity e) const noexcept {
    if (!alive(e)) return false;
    const Location& l = locations_[e.index];
    return !l.archetype->chunk_owned(l.chunk);
}

bool World::enabled(Entity e) const noexcept {
    if (!alive(e)) return false;
    const Location& l = locations_[e.index];
    return (l.archetype->chunks_[l.chunk]->enabled[l.row / 64] >> (l.row % 64)) & 1u;
}

void World::set_component_enabled(Entity e, TypeId type, bool en) {
    if (!alive(e)) return;
    const Location& l = locations_[e.index];
    ChunkView v{l.archetype, l.chunk, l.archetype->chunks_[l.chunk]->count};
    if (!v.set_component_enabled(l.row, type, en) && l.archetype->has(type))
        core::emit(core::Severity::Error, "ecs", "set_component_enabled: the component type is not enableable (declare it with enableable())");
}

bool World::component_enabled(Entity e, TypeId type) const noexcept {
    if (!alive(e)) return false;
    const Location& l = locations_[e.index];
    return ChunkView{l.archetype, l.chunk, l.archetype->chunks_[l.chunk]->count}.component_enabled(l.row, type);
}

void World::remove_shared(Entity e, TypeId type) {
    if (!alive(e) || !has_shared(e, type)) return;
    const Archetype* a = locations_[e.index].archetype;
    std::vector<TypeId> types;
    for (const auto& c : a->columns_) types.push_back(c.type);
    std::vector<SharedValue> sh;
    for (const SharedValue& s : a->shared_) if (s.type != type) sh.push_back(s);
    change_ = RowChange{RowChangeKind::RemoveShared, type, e};
    move_entity(e, archetype_for(types, sh));
}

bool World::has_shared(Entity e, TypeId type) const noexcept { return alive(e) && carries(*locations_[e.index].archetype, type); }

void World::set_shared(Entity e, SharedValue sv) {
    if (!alive(e)) return;
    const Archetype* a = locations_[e.index].archetype;
    std::vector<TypeId> types;
    for (const auto& c : a->columns_) types.push_back(c.type);
    std::vector<SharedValue> sh;
    for (const SharedValue& s : a->shared_) if (s.type != sv.type) sh.push_back(s);
    sh.push_back(sv);
    change_ = RowChange{RowChangeKind::SetShared, sv.type, e};
    move_entity(e, archetype_for(types, sh));
}

std::uint64_t World::shared_value(Entity e, TypeId type) const noexcept {
    if (!alive(e)) return 0;
    for (const SharedValue& s : locations_[e.index].archetype->shared_) if (s.type == type) return s.value;
    return 0;
}

void World::destroy_all() {
    for (std::uint32_t i = 0; i < generations_.size(); ++i)
        if (locations_[i].archetype != nullptr) destroy_row(Entity{i, generations_[i]});
}

CommandBuffer& World::command_slot(unsigned slot) JAGE_LIFETIMEBOUND {
    if (slot >= buffers_.size()) core::emit(core::Severity::Fatal, "ecs", "a job worker records commands into a world whose storage was sized for a smaller pool (call World::command_barrier on the main thread after jobs::start)");
    return *buffers_[slot];
}

CommandBuffer& World::commands() JAGE_LIFETIMEBOUND {
    const unsigned slot = recording_slot();
    return command_slot(slot);
}

void World::command_barrier() {
    ++epoch_;
    const unsigned workers = jobs::worker_count() == 0 ? 1u : jobs::worker_count();
    if (workers > CommandBuffer::kMaxSlots) core::emit(core::Severity::Fatal, "ecs", "a world records commands from at most 1024 job workers");
    while (buffers_.size() < workers) buffers_.push_back(std::unique_ptr<CommandBuffer>(new CommandBuffer(*this, static_cast<unsigned>(buffers_.size()))));
}

std::size_t World::pending_command_count() const noexcept {
    std::size_t n = 0;
    for (const std::unique_ptr<CommandBuffer>& b : buffers_) n += b->ops_.size();
    return n;
}

void World::playback() {
    playback_requested_ = false;
    std::vector<CommandOrder::Ref> order;
    CommandOrder::collect(*this, order);
    // placeholder resolution: one table per buffer, a range per scope; none when nothing was recorded
    const std::size_t tables = order.empty() ? 0 : buffers_.size();
    std::vector<std::vector<std::size_t>> bases(tables);
    std::vector<std::vector<Entity>> resolved(tables);
    for (std::size_t b = 0; b < tables; ++b) {
        const std::vector<std::uint32_t>& counts = buffers_[b]->scope_placeholders_;
        bases[b].resize(counts.size());
        std::size_t total = 0;  // a sum of 32-bit counts: no wrap (a placeholder is resolved inside its own scope's range)
        for (std::size_t sc = 0; sc < counts.size(); ++sc) { bases[b][sc] = total; total += counts[sc]; }
        resolved[b].assign(total, kNullEntity);
    }
    std::size_t foreign = 0, loose = 0, refused = 0, creates = 0;
    std::vector<TypeId> types;
    for (const auto& b : buffers_)
        for (const std::uint32_t c : b->scope_placeholders_) creates += c;
    if (creates > free_.size()) {
        generations_.reserve(generations_.size() + creates - free_.size());
        locations_.reserve(locations_.size() + creates - free_.size());
    }
    // consecutive creates of one type set share the archetype lookup, consecutive sets of one type the column lookup
    const Archetype* set_archetype = nullptr;
    TypeId set_type = 0;
    int set_column = -1;
    const std::uint8_t* last_types = nullptr;
    std::uint32_t last_size = 0;
    Archetype* last_archetype = nullptr;
    std::vector<Entity> pending_destroys;
    for (const CommandOrder::Ref& ref : order) {
        CommandBuffer& b = *buffers_[ref.slot];
        const CommandBuffer::Segment& seg = b.segments_[ref.segment];
        const std::uint32_t count = b.scope_placeholders_[seg.scope];
        Entity* res = resolved[ref.slot].data() + bases[ref.slot][seg.scope];
        // a placeholder resolves only inside its own scope, after its create played back
        enum class Resolved { Yes, Foreign, Refused };
        auto resolve = [&](Entity e, Entity& out) {
            if ((e.generation & CommandBuffer::kPlaceholder) == 0) { out = e; return Resolved::Yes; }
            const std::uint32_t slot = (e.generation & ~CommandBuffer::kPlaceholder) >> CommandBuffer::kScopeBits;
            const std::uint32_t scope = e.generation & (CommandBuffer::kMaxScopes - 1);
            const std::uint32_t n = 0xFFFFFFFFu - e.index;
            if (slot != ref.slot || scope != seg.scope || n >= count) return Resolved::Foreign;
            if (!res[n].valid()) return Resolved::Refused;  // its create was refused and reported
            out = res[n];
            return Resolved::Yes;
        };
        // a reference in a set value to an entity this scope created: the created one
        const std::function<std::uint64_t(std::uint64_t)> fix_ref = [&](std::uint64_t id) {
            Entity out;
            return resolve(Entity::from_id(id), out) == Resolved::Yes ? out.id() : std::uint64_t{0};
        };
        const std::uint32_t end = CommandOrder::end(b, ref.segment);
        if (seg.key.group == CommandBuffer::kLooseGroup) loose += end - seg.first;
        for (std::uint32_t i = seg.first; i < end; ++i) {
            const CommandBuffer::Record& r = b.ops_[i];
            if (r.op != CommandBuffer::Op::Destroy && !pending_destroys.empty())
                destroy_entities(std::exchange(pending_destroys, {}));
            if (r.op == CommandBuffer::Op::Create) {
                const std::uint8_t* tb = b.data_.data() + r.data_offset;
                if (last_archetype == nullptr || r.data_size != last_size || (tb != last_types && r.data_size != 0 && std::memcmp(tb, last_types, r.data_size) != 0)) {
                    types.resize(r.data_size / sizeof(TypeId));
                    if (!types.empty()) std::memcpy(types.data(), tb, r.data_size);
                    add_implied(types);
                    last_archetype = archetype_for(types, {});
                    last_types = tb;
                    last_size = r.data_size;
                }
                const Entity made = last_archetype == nullptr ? kNullEntity : create_in(last_archetype);
                res[0xFFFFFFFFu - r.e.index] = made;
                if (!made.valid()) continue;
                if (g_instantiate_hook_count != 0 && !b.instantiated_sources_.empty()) {
                    if (const auto it = b.instantiated_sources_.find(r.e.id()); it != b.instantiated_sources_.end()) {
                        for (unsigned hi = 0; hi < g_instantiate_hook_count; ++hi) g_instantiate_hooks[hi](*this, it->second, made);
                    }
                }
                // the plain sets of the new entity's own columns that follow its create: written into its row at once
                const Location l = locations_[made.index];
                Archetype::Chunk& ch = *l.archetype->chunks_[l.chunk];
                for (; i + 1 < end; ++i) {
                    const CommandBuffer::Record& s = b.ops_[i + 1];
                    if (s.op != CommandBuffer::Op::Set || s.flag || s.e != r.e) break;
                    const int c = l.archetype == set_archetype && s.type == set_type ? set_column : l.archetype->column_index(s.type);
                    if (c < 0) break;
                    set_archetype = l.archetype;
                    set_type = s.type;
                    set_column = c;
                    const Archetype::Column& col = l.archetype->columns_[static_cast<std::size_t>(c)];
                    l.archetype->stamp(ch, static_cast<std::size_t>(c), tick_);
                    std::uint8_t* dst = ch.data + col.offset + static_cast<std::size_t>(col.size) * l.row;
                    copy_value(dst, CommandOrder::value(b, s), s.data_size < col.size ? s.data_size : col.size);
                    resolve_placeholders(*l.archetype, col, dst, fix_ref);
                }
                continue;
            }
            Entity e;
            const Resolved found = resolve(r.e, e);
            if (found != Resolved::Yes) { ++(found == Resolved::Foreign ? foreign : refused); continue; }  // dropped: a placeholder of another scope or of a refused create
            switch (r.op) {
                case CommandBuffer::Op::Create: break;
                case CommandBuffer::Op::Destroy: pending_destroys.push_back(e); break;
                case CommandBuffer::Op::Add: add(e, r.type); break;
                case CommandBuffer::Op::Remove: remove(e, r.type); break;
                case CommandBuffer::Op::Set: {
                    if (!alive(e)) break;
                    Archetype* a = locations_[e.index].archetype;
                    int c = a == set_archetype && r.type == set_type ? set_column : a->column_index(r.type);
                    if (c < 0) { add(e, r.type); a = locations_[e.index].archetype; c = a->column_index(r.type); }
                    if (c < 0) break;
                    set_archetype = a;
                    set_type = r.type;
                    set_column = c;
                    const Location& l = locations_[e.index];
                    a->make_writable(l.chunk);
                    Archetype::Chunk& ch = *a->chunks_[l.chunk];
                    a->stamp(ch, static_cast<std::size_t>(c), tick_);  // a write stamps the change version, as World::get does
                    const Archetype::Column& col = a->columns_[static_cast<std::size_t>(c)];
                    std::uint8_t* p = ch.data + col.offset + static_cast<std::size_t>(col.size) * l.row;
                    const std::uint8_t* src = CommandOrder::value(b, r);
                    if (r.flag) { col.schema->destroy(p); col.schema->copy(p, src); }
                    else copy_value(p, src, r.data_size < col.size ? r.data_size : col.size);
                    resolve_placeholders(*a, col, p, fix_ref);
                    break;
                }
                case CommandBuffer::Op::Enable: set_enabled(e, r.flag); break;
                case CommandBuffer::Op::Shared:
                    if (r.flag) remove_shared(e, r.type);
                    else set_shared(e, SharedValue{r.type, r.shared});
                    break;
                case CommandBuffer::Op::EnableComponent: set_component_enabled(e, r.type, r.flag); break;
            }
        }
    }
    if (!pending_destroys.empty()) destroy_entities(std::move(pending_destroys));
    if (foreign != 0)
        core::emit(core::Severity::Error, "ecs", std::to_string(foreign) + " commands named a placeholder entity from another scope (placeholders are valid inside the chunk call, or on the main thread until the playback, that created them) and were dropped");
    if (refused != 0)
        core::emit(core::Severity::Warning, "ecs", std::to_string(refused) + " commands named an entity whose create was refused (a row beyond one chunk) and were dropped");
    if (loose != 0)
        core::emit(core::Severity::Error, "ecs", std::to_string(loose) + " commands were recorded by job workers outside a CommandScope: their playback order is the scheduler's, not deterministic (open a CommandScope per work item)");
    for (auto& b : buffers_) b->clear();
    command_barrier();  // sizes the storage for the pool as it is now
    epoch_ = 0;         // every key is gone: the epochs start over
    if (!schema::in_frame() && !schema::is_worker_thread()) (void)schema::apply_pending_registrations();
    for (unsigned i = 0; i < g_playback_hook_count; ++i) g_playback_hooks[i](*this);
}

std::size_t World::chunk_count() const noexcept {
    std::size_t n = 0;
    for (const auto& a : archetypes_) n += a->chunk_count();
    return n;
}

}  // namespace jage::ecs

namespace jage::ecs {

// Systems on the scheduler

std::string_view phase_execution_name(PhaseExecution m) noexcept {
    switch (m) {
    case PhaseExecution::Inline: return "inline";
    case PhaseExecution::Parallel: return "parallel";
    case PhaseExecution::Auto: break;
    }
    return "auto";
}

bool parse_phase_execution(std::string_view text, PhaseExecution& out) noexcept {
    for (const PhaseExecution m : {PhaseExecution::Auto, PhaseExecution::Inline, PhaseExecution::Parallel})
        if (text == phase_execution_name(m)) { out = m; return true; }
    return false;
}

namespace {
// The estimated work a helper job must get to pay for waking its worker (manual chapter 06).
constexpr double kHelperWorkNs = 20'000;

// Cost per row: an inline run moves the average (weight 1/8) both ways; a pool run is an upper bound (contended or preempted workers), so it sets the first value, replaces a higher one and never raises.
void note_cost(SystemDesc& s, std::int64_t ns, std::size_t rows, bool on_pool) noexcept {
    if (rows == 0) return;
    float x = static_cast<float>(ns) / static_cast<float>(rows);
    if (x <= 0.0f) x = 1e-3f;  // below the clock's resolution: measured, and nearly free
    if (on_pool && s.ns_per_row != 0.0f) {
        if (x < s.ns_per_row) s.ns_per_row = x;
        return;
    }
    s.ns_per_row = s.ns_per_row == 0.0f ? x : s.ns_per_row + (x - s.ns_per_row) * 0.125f;
}

bool contains(std::span<const TypeId> set, TypeId t) noexcept {
    for (const TypeId x : set) if (x == t) return true;
    return false;
}
// A system's reads as the scheduler sees them: the query's types whose columns or bits it reads, and declared random reads.
bool reads_type(const SystemDesc& s, TypeId t) noexcept {
    const QueryDesc& d = s.query->desc();
    return contains(d.all, t) || contains(d.any, t) || contains(d.present, t) || contains(d.disabled, t) || (contains(d.none, t) && is_enableable(t)) || contains(s.reads, t);
}
bool conflict(const SystemDesc& later, const SystemDesc& earlier) noexcept {
    for (const TypeId t : later.writes) if (contains(earlier.writes, t) || reads_type(earlier, t)) return true;
    for (const TypeId t : earlier.writes) if (reads_type(later, t)) return true;
    return false;
}
}  // namespace

SystemDesc system_desc(const schema::SystemType& d, Query* query, void (*fn)(World&, ChunkView&, void*), void* user) {
    SystemDesc s;
    s.name = d.name;
    s.subsystem = d.subsystem;
    s.query = query;
    s.writes.assign(d.writes.begin(), d.writes.end());
    s.fn = fn;
    s.user = user;
    s.reads.assign(d.reads.begin(), d.reads.end());
    return s;
}

SystemDesc system_desc(std::string_view declared_name, Query* query, void (*fn)(World&, ChunkView&, void*), void* user) {
    return system_desc(schema::declared_system(declared_name), query, fn, user);
}

// One phase; the inline and pool paths leave the same bits (manual chapter 06, "Phase execution").
void run_systems(World& w, std::span<SystemDesc> systems) {
    const schema::FrameScope frame_scope;
    w.command_barrier();  // a new epoch: the phase plays back after what the main thread recorded before it
    // on the calling thread: a query refreshes when asked, and a mapped chunk copies on first write
    std::vector<ChunkView>& views = w.phase_views_;
    std::vector<std::uint32_t>& spans = w.phase_spans_;
    std::vector<World::PhasePlan>& plan = w.phase_plan_;
    views.clear();
    spans.clear();
    plan.assign(systems.size(), World::PhasePlan{});
    const bool pool = jobs::started() && !jobs::beside_pool();
    const std::size_t workers = pool ? jobs::worker_count() : 1;
    const PhaseClock now = w.phase_clock_ != nullptr ? w.phase_clock_ : &platform::monotonic_ns;
    double total_ns = 0;
    bool measured = true;
    for (std::size_t i = 0; i < systems.size(); ++i) {
        SystemDesc& s = systems[i];
        spans.push_back(static_cast<std::uint32_t>(views.size()));
        const std::span<ChunkView> q = s.query->chunks();
        std::size_t rows = 0;
        for (const ChunkView& v : q) {
            if (s.select_chunk != nullptr && !s.select_chunk(v, s.user)) continue;
            views.push_back(v);
            rows += v.count;
            if (!s.writes.empty()) v.archetype->make_writable(v.chunk_index);
        }
        // helpers: one per further worker and chunk, and per kHelperWorkNs of estimated work
        World::PhasePlan& p = plan[i];
        const std::size_t selected = views.size() - spans.back();
        p.helpers = selected == 0 ? 0 : std::min(selected, workers) - 1;
        if (selected == 0) {
            // no chunks: nothing to run or measure, its work is 0
        } else if (s.ns_per_row == 0.0f) {
            measured = false;
        } else {
            p.work_ns = static_cast<double>(rows) * static_cast<double>(s.ns_per_row);
            p.helpers = std::min(p.helpers, static_cast<std::size_t>(p.work_ns / kHelperWorkNs));
            total_ns += p.work_ns;
        }
    }
    spans.push_back(static_cast<std::uint32_t>(views.size()));
    const auto rows_of = [&](std::size_t i) {
        std::size_t rows = 0;
        for (std::uint32_t k = spans[i]; k < spans[i + 1]; ++k) rows += views[k].count;
        return rows;
    };

    // Auto: inline when the pool cannot win; a system that never ran has no cost and goes parallel
    bool on_caller = !pool;
    if (!on_caller) {
        switch (w.execution_) {
        case PhaseExecution::Inline: on_caller = true; break;
        case PhaseExecution::Parallel: break;
        case PhaseExecution::Auto: {
            const double dispatch = static_cast<double>(w.dispatch_cost_ns_);
            if (workers <= 1 || views.size() <= 1) on_caller = true;
            else if (!measured) on_caller = false;
            else if (total_ns <= dispatch) on_caller = true;  // every chain on the pool costs at least one dispatch
            else {
                double pool_ns = 0;
                for (std::size_t i = 0; i < systems.size(); ++i) {
                    double start = 0;
                    for (std::size_t j = 0; j < i; ++j)
                        if (plan[j].finish_ns > start && conflict(systems[i], systems[j])) start = plan[j].finish_ns;
                    plan[i].finish_ns = start + dispatch + plan[i].work_ns / static_cast<double>(plan[i].helpers + 1);
                    pool_ns = std::max(pool_ns, plan[i].finish_ns);
                }
                on_caller = total_ns <= pool_ns;
            }
            break;
        }
        }
    }

    if (on_caller) {
        ++w.phase_stats_.inline_phases;
        // the driving thread's errors go to the world's scope when it has one
        std::optional<core::ErrorScopeBinding> bind;
        if (w.error_scope_ != nullptr) bind.emplace(w.error_scope_);
        for (std::size_t i = 0; i < systems.size(); ++i) {
            SystemDesc& s = systems[i];
            const auto group = static_cast<std::uint32_t>(i + 1);
            JAGE_PROFILE_ZONE(s.name, s.subsystem);
            const std::int64_t t0 = now();
            for (std::uint32_t k = spans[i]; k < spans[i + 1]; ++k) {
                const CommandScope scope(w, group, k - spans[i]);  // the chunk's key: (system, chunk position)
                s.fn(w, views[k], s.user);
            }
            note_cost(s, now() - t0, rows_of(i), false);
        }
        w.command_barrier();  // what the main thread records next plays back after the phase
        return;
    }

    ++w.phase_stats_.parallel_phases;
    // per system: its read set for the scheduler and the work its chunk calls measured
    struct Prepared {
        std::vector<TypeId> reads;
        std::atomic<std::int64_t> ns{0};
    };
    const std::unique_ptr<Prepared[]> prepared(new Prepared[systems.size()]);
    std::vector<jobs::SystemDesc> jd;
    jd.reserve(systems.size());
    for (std::size_t i = 0; i < systems.size(); ++i) {
        SystemDesc& s = systems[i];
        Prepared& p = prepared[i];
        p.reads = s.query->read_set();
        p.reads.insert(p.reads.end(), s.reads.begin(), s.reads.end());
        const std::size_t count = spans[i + 1] - spans[i];
        ChunkView* const first = count == 0 ? nullptr : views.data() + spans[i];
        const auto group = static_cast<std::uint32_t>(i + 1);
        const std::size_t helpers = plan[i].helpers;
        jd.push_back(jobs::SystemDesc{s.name, s.subsystem, jobs::Access{p.reads, s.writes}, [&w, &s, &p, first, count, group, helpers, now] {
            // chunks are claimed from a shared index; a job per chunk costs more than the work
            if (count == 0) return;
            std::atomic<std::size_t> next{0};
            const auto drain = [&] {
                // a helper's chunk errors are this world's
                const core::ErrorScopeBinding bind(w.error_scope_);
                const std::int64_t t0 = now();
                for (std::size_t k = next.fetch_add(1, std::memory_order_relaxed); k < count; k = next.fetch_add(1, std::memory_order_relaxed)) {
                    const CommandScope scope(w, group, k);  // the chunk's key: (system, chunk position)
                    s.fn(w, first[k], s.user);
                }
                p.ns.fetch_add(now() - t0, std::memory_order_relaxed);
            };
            jobs::Counter c;
            if (helpers != 0) jobs::parallel_for(jobs::ParallelForDesc{s.name, s.subsystem, helpers, 1, [&](std::size_t, std::size_t) { drain(); }, &c});
            drain();
            jobs::wait(c);
        }});
    }
    jobs::Counter phase;
    jobs::schedule(jd, phase);
    jobs::wait(phase);
    for (std::size_t i = 0; i < systems.size(); ++i) note_cost(systems[i], prepared[i].ns.load(std::memory_order_relaxed), rows_of(i), true);
    w.command_barrier();  // what the main thread records next plays back after the phase
}

// Stable ids

JAGE_COMPONENT_IMPL(StableId, 1) {
    b.engine_owned();
    JAGE_FIELD(value).read_only().doc("stable 64-bit id of the authored object, from the scene document");
}

Entity find_stable(const World& w, std::uint64_t id) noexcept {
    if (id == 0) return kNullEntity;
    for (const auto& a : w.archetypes()) {
        const int c = a->column_index(type_id<StableId>());
        if (c < 0) continue;
        const Archetype::Column& col = a->columns()[static_cast<std::size_t>(c)];
        for (std::uint32_t ch = 0; ch < a->chunk_count(); ++ch) {
            const std::uint8_t* column = a->chunk_data(ch) + col.offset;
            for (std::uint32_t r = 0; r < a->chunk_rows(ch); ++r) {
                StableId s;
                std::memcpy(&s, column + std::size_t{r} * sizeof s, sizeof s);
                if (s.value == id) return a->entity_at(ch, r);
            }
        }
    }
    return kNullEntity;
}

void visit_entity_refs(const schema::Type& type, void* value, const std::function<void(schema::EntityRef&)>& visit) {
    for (const schema::Field& f : type.fields) {
        void* p = schema::field_ptr(value, f);
        auto one = [&](void* cell, schema::Kind kind, std::uint64_t nested) {
            if (kind == schema::Kind::EntityRef) visit(*static_cast<schema::EntityRef*>(cell));
            else if (kind == schema::Kind::Struct)
                if (const schema::Type* n = schema::find_type(nested)) visit_entity_refs(*n, cell, visit);
        };
        if (f.kind == schema::Kind::Buffer) {
            const std::size_t n = f.buffer_size(p);
            char* base = static_cast<char*>(f.buffer_data(p));
            for (std::size_t i = 0; i < n; ++i) one(base + i * f.element_size, f.element, f.type);
        } else {
            for (std::uint32_t i = 0; i < f.count; ++i) one(static_cast<char*>(p) + i * f.size, f.kind, f.type);
        }
    }
}

}  // namespace jage::ecs
