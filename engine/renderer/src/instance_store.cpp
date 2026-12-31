// source: own, manual 15 "Instance store"

// The instance store: one record per extracted renderer part, kept between frames; only what changed is uploaded.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <numeric>
#include <span>
#include <map>
#include <unordered_map>

#include "jage/core/geo.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/renderer/renderer.hpp"
#include "shader_internal.hpp"
#include "cull_stage.hpp"

namespace jage::renderer {
namespace r = rhi;

namespace {
constexpr std::uint32_t kStoreGrowth = 1024;
constexpr std::uint32_t kNoSlot = 0xFFFFFFFFu;
bool same(const float* a, const float* b) noexcept { return std::memcmp(a, b, 64) == 0; }
void shift(float* m, const schema::Vec3& d) noexcept { m[12] -= d.x; m[13] -= d.y; m[14] -= d.z; }
// A rigid map of the scene's positions as it acts on positions relative to `origin`, its offset computed in double.
Mat4 relative_map(const Mat4& map, const schema::Vec3& origin) noexcept {
    Mat4 r = map;
    const double o[3] = {static_cast<double>(origin.x), static_cast<double>(origin.y), static_cast<double>(origin.z)};
    for (int row = 0; row < 3; ++row) {
        double t = static_cast<double>(map.at(row, 3)) - o[row];
        for (int c = 0; c < 3; ++c) t += static_cast<double>(map.at(row, c)) * o[c];
        r.at(row, 3) = static_cast<float>(t);
    }
    return r;
}
void map_matrix(const Mat4& map, float* m) noexcept {
    Mat4 w;
    std::memcpy(w.m, m, 64);
    const Mat4 out = map * w;
    std::memcpy(m, out.m, 64);
}
// A record's world within the rounding of a move's map (2^-19 of the larger entry, the move's reach added to a translation's).
bool near_world(const float* a, const float* b, float reach) noexcept {
    for (int k = 0; k < 16; ++k) {
        const float scale = 1.0f + std::max(std::fabs(a[k]), std::fabs(b[k])) + (k >= 12 && k < 15 ? reach : 0.0f);
        if (std::fabs(a[k] - b[k]) > scale * 0x1p-19f) return false;
    }
    return true;
}
void set_bit(std::vector<std::uint64_t>& bits, std::uint32_t slot, bool on) noexcept {
    if (on) bits[slot / 64] |= 1ull << (slot % 64); else bits[slot / 64] &= ~(1ull << (slot % 64));
}
}  // namespace

Renderer::StoreBox Renderer::store_box(std::uint32_t mesh) const noexcept {
    StoreBox b;
    b.mesh = mesh;
    if (const GpuMesh* m = mesh != 0 ? meshes_->mesh(mesh) : nullptr) {
        const auto& lo = m->partial ? m->partial->lo : m->bounds_min;
        const auto& hi = m->partial ? m->partial->hi : m->bounds_max;
        b.box = {lo.x, lo.y, lo.z, hi.x, hi.y, hi.z};
    }
    return b;
}

GpuInstance Renderer::store_record(const ExtractedInstance& e, const GpuInstance* last, std::uint32_t mesh) const {
    GpuInstance gi{};
    std::memcpy(gi.world, e.world.m, 64);
    // a sprite's record holds its words in place of the inverse transpose, copied as integers
    const SpriteExtract* sprite = e.sprite_entry != 0 && e.sprite_entry <= extractor_.sprites.size() ? &extractor_.sprites[e.sprite_entry - 1] : nullptr;
    if (sprite != nullptr) std::memcpy(gi.world_inverse_transpose, sprite->words, 64);
    else if (last != nullptr && same(last->world, e.world.m)) std::memcpy(gi.world_inverse_transpose, last->world_inverse_transpose, 64);
    else { const Mat4 nit = e.world.inverse().transposed(); std::memcpy(gi.world_inverse_transpose, nit.m, 64); }
    // the last frame's world for the velocity; a draw without an entity has no history
    std::memcpy(gi.prev_world, last != nullptr && !e.drawn ? last->world : e.world.m, 64);
    gi.material = MaterialStore::gpu_index(e.material); gi.layers = e.layers;
    if (e.has_bounds) {
        gi.bounds_min[0] = e.bounds_min.x; gi.bounds_min[1] = e.bounds_min.y; gi.bounds_min[2] = e.bounds_min.z;
        gi.bounds_max[0] = e.bounds_max.x; gi.bounds_max[1] = e.bounds_max.y; gi.bounds_max[2] = e.bounds_max.z;
    } else if (const GpuMesh* m = mesh != 0 ? meshes_->mesh(mesh) : nullptr) {
        world_bounds(e.world, *m, gi.bounds_min, gi.bounds_max);  // the renderer's bounds (an impostor's: its mesh's)
    }
    gi.bounds_min[3] = std::bit_cast<float>(e.graph_override);
    gi.bounds_max[3] = std::bit_cast<float>(e.user_value);
    gi.flags = (e.skinned || e.cloth ? kInstanceNoSnow : 0u) | (e.occluder ? 0u : kInstanceNoOccluder) | (e.occludee ? 0u : kInstanceNoOccludee) | (e.receive_shadows ? 0u : kInstanceNoReceiveShadows) | (mat4_det3x3(e.world) < 0.0f ? kInstanceNegativeDet : 0u) | (sprite != nullptr ? kInstanceSprite : 0u) | (std::min<std::uint32_t>(e.lod_level, 15u) << 16);
    store_probe(gi);
    if (last != nullptr) gi.ambient = last->ambient;
    return gi;
}

std::uint32_t Renderer::store_ambient(const GpuInstance& gi, std::uint64_t entity) const noexcept {
    if (extractor_.ambient.empty()) return 0;
    return extractor_.ambient_at(entity, {std::midpoint(gi.bounds_min[0], gi.bounds_max[0]),
                                          std::midpoint(gi.bounds_min[1], gi.bounds_max[1]),
                                          std::midpoint(gi.bounds_min[2], gi.bounds_max[2])});
}

void Renderer::store_probe(GpuInstance& gi) const {
    gi.flags &= ~0xFF00u;
    if (store_probe_hash_ == 0) return;
    // the object's one probe, from the renderer's world bounds
    const schema::Vec3 lo{gi.bounds_min[0], gi.bounds_min[1], gi.bounds_min[2]}, hi{gi.bounds_max[0], gi.bounds_max[1], gi.bounds_max[2]};
    gi.flags |= static_cast<std::uint32_t>(renderer_reflection_probe(lo, hi, probe_records_, store_probe_rotation_) + 1) << 8;
}

std::uint32_t Renderer::store_alloc() {
    if (store_free_.empty()) {
        // the persistent part grows; this frame's transient records start behind it and are written after the growth
        const std::uint32_t old = transient_base_, next = std::max<std::uint32_t>(kStoreGrowth, (old + old / 2 + kStoreGrowth - 1) / kStoreGrowth * kStoreGrowth);
        store_.resize(next);
        store_entity_.resize(next, 0);
        store_moved_flag_.resize(next, 0);
        store_used_.resize(next, 0);
        store_box_.resize(next);
        store_material_.resize(next, 0);
        store_graph_override_.resize(next, 0);
        store_wait_.resize(next, 0);
        store_wait_batch_.resize(next, 0);
        store_dirty_.resize((next + 63) / 64, 0);
        store_held_.resize((next + 63) / 64, 0);
        for (std::uint32_t s = next; s-- > old;) store_free_.push_back(s);
        transient_base_ = next;
        transient_count_ = transient_uploaded_ = 0;
    }
    const std::uint32_t slot = store_free_.back();
    store_free_.pop_back();
    store_used_[slot] = 1;
    ++store_live_;
    return slot;
}

void Renderer::store_free(std::uint32_t slot) {
    if (store_wait_[slot] != 0) {
        // a record that leaves while it waits never drew: its batch no longer waits for it, and it counts as neither entered nor left
        for (StoreBatch& b : store_batches_) if (b.id == store_wait_batch_[slot] && store_wait_[slot] == 1) --b.held;
        set_bit(store_held_, slot, false);
        store_dirty_[slot / 64] &= ~(1ull << (slot % 64));
        store_wait_[slot] = 0;
    } else {
        ++store_left_;
    }
    if (store_entity_[slot] != 0) ++store_entity_serial_;
    store_[slot] = GpuInstance{};
    store_entity_[slot] = 0;
    store_used_[slot] = 0;
    store_moved_flag_[slot] = 0;
    store_box_[slot] = StoreBox{};
    store_material_[slot] = 0;
    store_graph_override_[slot] = 0;
    store_free_.push_back(slot);
    cull_forget(slot);
    --store_live_;
}

void Renderer::store_put(std::uint32_t slot, const GpuInstance& gi) {
    if (std::memcmp(&store_[slot], &gi, sizeof gi) == 0) return;
    store_[slot] = gi;
    store_dirty_[slot / 64] |= 1ull << (slot % 64);
    ++store_written_;
}

void Renderer::reset_store() {
    std::vector<std::uint64_t> serials;
    for (const auto& [serial, c] : store_chunks_) serials.push_back(serial);
    std::sort(serials.begin(), serials.end());
    for (const std::uint64_t serial : serials) for (const std::uint32_t s : store_chunks_.at(serial).slots) store_free(s);
    for (const std::uint32_t s : store_tail_.slots) store_free(s);
    store_chunks_.clear();
    store_tail_ = StoreChunk{};
    for (const std::uint32_t s : store_moved_) store_moved_flag_[s] = 0;
    store_moved_.clear();
    store_moved_last_.clear();
    store_capture_moved_.clear();
    store_presented_serials_.clear();
    store_pending_.clear();
    // every slot is free: the store starts small again and the next upload sizes the device buffer to it
    store_.clear(); store_entity_.clear(); store_moved_flag_.clear(); store_used_.clear(); store_box_.clear(); store_material_.clear(); store_graph_override_.clear(); store_dirty_.clear(); store_free_.clear();
    store_wait_.clear(); store_wait_batch_.clear(); store_held_.clear(); store_batches_.clear();
    store_carry_.clear(); store_remake_ = false;
    ++store_entity_serial_;
    transient_base_ = transient_count_ = transient_uploaded_ = 0;
    store_live_ = 0;
    cull_reset();
}

void Renderer::compact_store() {
    // the live slots move down in slot order; every holder of a slot number is renamed, the device copies the records it holds
    ++store_entity_serial_;
    store_compacted_ = true;
    std::vector<std::uint32_t> to(transient_base_, kNoSlot);
    std::uint32_t live = 0;
    for (std::uint32_t s = 0; s < transient_base_; ++s) if (store_used_[s] != 0) to[s] = live++;
    const std::uint32_t base = std::max<std::uint32_t>(kStoreGrowth, (live + live / 2 + kStoreGrowth - 1) / kStoreGrowth * kStoreGrowth);
    const auto bit = [](const std::vector<std::uint64_t>& v, std::uint32_t s) { return (v[s / 64] >> (s % 64)) & 1ull; };
    std::vector<std::uint8_t> wait(base, 0);
    std::vector<std::uint32_t> wait_batch(base, 0);
    std::vector<std::uint64_t> dirty((base + 63) / 64, 0), held((base + 63) / 64, 0);
    // an upload that never ran, or a second compaction before an upload: the device's records are not the store's, they go up whole
    for (const StorePending& p : store_pending_) if (!p.done->load(std::memory_order_acquire)) store_carry_lost_ = true;
    if (store_remake_) store_carry_lost_ = true;
    store_pending_.clear();
    store_carry_.clear();
    for (std::uint32_t s = 0; s < transient_base_; ++s) {
        const std::uint32_t t = to[s];
        if (t == kNoSlot) continue;
        wait[t] = store_wait_[s]; wait_batch[t] = store_wait_batch_[s];
        dirty[t / 64] |= bit(store_dirty_, s) << (t % 64);
        held[t / 64] |= bit(store_held_, s) << (t % 64);
        if (s < store_capacity_) {
            if (!store_carry_.empty() && store_carry_.back()[0] + store_carry_.back()[2] == s && store_carry_.back()[1] + store_carry_.back()[2] == t) ++store_carry_.back()[2];
            else store_carry_.push_back({s, t, 1u});
        } else {
            dirty[t / 64] |= 1ull << (t % 64);  // never on the device
        }
        if (t == s) continue;
        store_[t] = store_[s]; store_entity_[t] = store_entity_[s]; store_moved_flag_[t] = store_moved_flag_[s];
        store_box_[t] = store_box_[s]; store_material_[t] = store_material_[s]; store_graph_override_[t] = store_graph_override_[s]; store_used_[t] = 1;
    }
    auto rename = [&](std::vector<std::uint32_t>& slots) { for (std::uint32_t& s : slots) if (s < to.size() && to[s] != kNoSlot) s = to[s]; };
    for (auto& [serial, c] : store_chunks_) rename(c.slots);
    rename(store_tail_.slots);
    rename(store_moved_); rename(store_moved_last_); rename(store_capture_moved_);
    for (StoreBatch& b : store_batches_) {
        std::erase_if(b.slots, [&](std::uint32_t s) { return s >= to.size() || to[s] == kNoSlot; });
        rename(b.slots);
    }
    store_.resize(base); store_entity_.resize(base); store_moved_flag_.resize(base); store_used_.resize(base); store_box_.resize(base); store_material_.resize(base); store_graph_override_.resize(base);
    const auto live_off = static_cast<std::ptrdiff_t>(live);
    std::fill(store_.begin() + live_off, store_.end(), GpuInstance{});
    std::fill(store_entity_.begin() + live_off, store_entity_.end(), 0);
    std::fill(store_moved_flag_.begin() + live_off, store_moved_flag_.end(), std::uint8_t{0});
    std::fill(store_used_.begin() + live_off, store_used_.end(), std::uint8_t{0});
    std::fill(store_box_.begin() + live_off, store_box_.end(), StoreBox{});
    std::fill(store_material_.begin() + live_off, store_material_.end(), 0u);
    std::fill(store_graph_override_.begin() + live_off, store_graph_override_.end(), 0u);
    store_wait_ = std::move(wait); store_wait_batch_ = std::move(wait_batch);
    store_dirty_ = std::move(dirty); store_held_ = std::move(held);
    store_free_.clear();
    for (std::uint32_t s = base; s-- > live;) store_free_.push_back(s);
    transient_base_ = base;
    store_remake_ = true;  // the next upload makes the buffer anew and copies the records over (submit_store)
    cull_reset();
}

void Renderer::move_scene_origin(const Mat4& map) {
    scene_move_ = scene_moved_ ? map * scene_move_ : map;
    scene_moved_ = true;
}

void Renderer::follow_scene_origin(ecs::World& world) {
    if (!origin_watch_ || origin_world_id_ != world.id()) {
        origin_watch_ = std::make_unique<scene::OriginWatch>(world);
        origin_world_id_ = world.id();
        (void)origin_watch_->moved();
    } else if (origin_watch_->moved()) {
        Mat4 map;
        origin_watch_->map_matrix(map.m);
        move_scene_origin(map);
    }
    const bool has_origin = origin_watch_->has_origin();
    const core::Vec3d current = has_origin ? origin_watch_->origin() : core::Vec3d{};
    if (!hlod_frames_dirty_ && has_origin == hlod_has_origin_ && origin_watch_->space() == hlod_space_ && std::memcmp(&current, &hlod_origin_, sizeof current) == 0) return;
    hlod_has_origin_ = has_origin;
    hlod_origin_ = current;
    hlod_space_ = origin_watch_->space();
    place_hlod_frames();
}

void Renderer::apply_scene_move() {
    // every record and the last world it keeps move with the scene, so the move is no motion; the camera's history moves alike
    scene_moved_ = false;
    scene_move_frame_ = true;
    const Mat4 to_store = relative_map(scene_move_, store_origin_);
    scene_move_reach_ = std::max({std::fabs(to_store.at(0, 3)), std::fabs(to_store.at(1, 3)), std::fabs(to_store.at(2, 3))});
    for (std::uint32_t s = 0; s < transient_base_; ++s) {
        if (store_used_[s] == 0) continue;
        GpuInstance& gi = store_[s];
        map_matrix(to_store, gi.world);
        map_matrix(to_store, gi.prev_world);
        store_dirty_[s / 64] |= 1ull << (s % 64);
        if ((gi.flags & kInstanceSprite) != 0u) continue;  // its sprite words stay
        Mat4 w;
        std::memcpy(w.m, gi.world, 64);
        const Mat4 nit = w.inverse().transposed();
        std::memcpy(gi.world_inverse_transpose, nit.m, 64);
    }
    prev_view_projection_ = prev_view_projection_ * relative_map(scene_move_, render_origin_).inverse();
    if (frozen_) frozen_camera_.world = relative_map(scene_move_, frozen_origin_) * frozen_camera_.world;  // frozen culling stays on its place
}

void Renderer::update_store(bool history) {
    if (store_frame_ != frame_ + 1) {
        // a new frame: the last frame's transient records go, its counters restart
        store_frame_ = frame_ + 1; store_mismatch_.clear(); store_written_ = 0; store_built_ = 0; store_unreachable_ = 0; store_bytes_ = 0; transient_count_ = transient_uploaded_ = 0; entries_used_ = 0; cull_compared_ = 0;
        store_entered_ = 0; store_left_ = 0; store_carried_ = 0; store_remade_ = false; store_compacted_ = false;
        store_.resize(transient_base_);
        store_entity_.resize(transient_base_);
    }
    ++store_pass_;
    // a store that holds four times its live records moves them together (a large part of the scene unloaded)
    if (history && transient_base_ > 4 * kStoreGrowth && static_cast<std::uint64_t>(store_live_) * 4 < transient_base_) compact_store();
    bool full = false;
    scene_move_frame_ = false;
    if (scene_moved_) { apply_scene_move(); full = true; }
    const schema::Vec3 d{render_origin_.x - store_origin_.x, render_origin_.y - store_origin_.y, render_origin_.z - store_origin_.z};
    if (d.x != 0 || d.y != 0 || d.z != 0) {
        // a moved render origin moves every record (and the last world it keeps for the velocity) by the same step
        for (std::uint32_t s = 0; s < transient_base_; ++s) {
            if (store_used_[s] == 0) continue;
            GpuInstance& gi = store_[s];
            shift(gi.world, d); shift(gi.prev_world, d);
            for (int k = 0; k < 3; ++k) { gi.bounds_min[k] -= (&d.x)[k]; gi.bounds_max[k] -= (&d.x)[k]; }
            store_dirty_[s / 64] |= 1ull << (s % 64);
            ++store_written_;
            if ((gi.flags & kInstanceSprite) != 0u) continue;  // its sprite words stay
            Mat4 w;
            std::memcpy(w.m, gi.world, 64);
            const Mat4 nit = w.inverse().transposed();
            std::memcpy(gi.world_inverse_transpose, nit.m, 64);
        }
        full = true;
    }
    store_origin_ = render_origin_;
    if (full) store_written_all_ = true;
    // moved flags: 1 moved this frame, 2 moved by a probe capture since the last frame, 3 moved by a capture in this pass
    if (history) {
        store_moved_last_.swap(store_moved_);
        for (const std::uint32_t s : store_moved_last_) store_moved_flag_[s] = 0;
        store_moved_.clear();
        for (const std::uint32_t s : store_capture_moved_) if (store_used_[s] != 0) { store_moved_flag_[s] = 2; store_moved_.push_back(s); }
        store_capture_moved_.clear();
    }
    // the chunks that hold presented worlds now or did at the last update are written again: a removed presentation puts the transform back
    std::vector<std::uint64_t> presented_serials;
    for (const std::uint32_t i : presented_index_) {
        const auto span = std::upper_bound(extractor_.spans.begin(), extractor_.spans.end(), i, [](std::uint32_t v, const Extractor::Span& sp) { return v < sp.first; });
        if (span != extractor_.spans.begin() && i < std::prev(span)->first + std::prev(span)->count) presented_serials.push_back(std::prev(span)->serial);
    }
    std::sort(presented_serials.begin(), presented_serials.end());
    presented_serials.erase(std::unique(presented_serials.begin(), presented_serials.end()), presented_serials.end());
    auto presented_chunk = [&](std::uint64_t serial) { return std::binary_search(presented_serials.begin(), presented_serials.end(), serial) || std::binary_search(store_presented_serials_.begin(), store_presented_serials_.end(), serial); };
    slot_of_.resize(extracted_.size());
    auto write = [&](std::uint32_t slot, const ExtractedInstance& e, bool kept) {
        const auto mb = mesh_binding_.find(e.mesh_key);
        const std::uint32_t mesh = mb != mesh_binding_.end() ? mb->second : 0u;
        GpuInstance gi = store_record(e, kept ? &store_[slot] : nullptr, mesh);
        ++store_built_;
        const std::uint8_t flag = kept ? store_moved_flag_[slot] : 0;
        if (flag >= 2 && !e.drawn) std::memcpy(gi.prev_world, store_[slot].prev_world, 64);  // the last frame's world, before a capture moved it
        // on a move's frame a record within the map's rounding of its mapped world stood still: no velocity, nothing to settle
        const bool still = kept && (same(gi.world, store_[slot].world) || (scene_move_frame_ && near_world(gi.world, store_[slot].world, scene_move_reach_)));
        if (still && scene_move_frame_ && !e.drawn) std::memcpy(gi.prev_world, gi.world, 64);
        const bool moved = kept && (history ? (flag == 0 && !still) || flag == 2 : flag < 3 && !still);
        if (moved && history) {
            store_moved_flag_[slot] = 1;
            if (flag == 0) store_moved_.push_back(slot);
        } else if (moved) {
            store_moved_flag_[slot] = 3;
            store_capture_moved_.push_back(slot);
        }
        store_put(slot, gi);
        const std::uint64_t entity = e.drawn || e.hlod_proxy ? 0 : e.entity.id();
        if (store_entity_[slot] != entity) { store_entity_[slot] = entity; ++store_entity_serial_; }
        // A draw's explicit box can stay the same while its mesh sphere changes. Cull sync compares the previous mesh box.
        if (!e.has_bounds) store_box_[slot] = store_box(mesh);
        store_material_[slot] = e.material;
        store_graph_override_[slot] = e.graph_override;
    };
    // a rebuilt chunk finds its parts' slots by entity and part, a part that changed chunk among the slots other chunks gave up
    struct Pending { std::uint64_t serial; std::uint32_t k, index; };
    std::vector<Pending> pending;
    std::unordered_map<StoreKey, std::uint32_t, StoreKeyHash> old, orphans;
    std::size_t end = 0;
    // chunks that no longer cover their instances are not walked: every instance takes a slot by position and the frame fails by name
    std::string mismatch = extract_spans_mismatch(extractor_.spans, extracted_.size());
    const std::span<const Extractor::Span> spans = mismatch.empty() ? std::span<const Extractor::Span>(extractor_.spans) : std::span<const Extractor::Span>();
    if (!mismatch.empty()) store_written_all_ = true;
    for (const Extractor::Span& span : spans) {
        auto [it, fresh] = store_chunks_.try_emplace(span.serial);
        StoreChunk& c = it->second;
        c.frame = store_pass_;
        c.first = span.first;
        end = static_cast<std::size_t>(span.first) + span.count;
        const bool same_keys = c.keys.empty() || span.count == 0 || (c.keys.front() == StoreKey{extracted_[span.first].entity.id(), extracted_[span.first].part} &&
                                                  c.keys.back() == StoreKey{extracted_[span.first + span.count - 1].entity.id(), extracted_[span.first + span.count - 1].part});
        if (!same_keys && !span.rebuilt && mismatch.empty()) mismatch = "renderer: the instances of the kept chunk " + std::to_string(span.serial) + " are not the extract's: a pass erased, added or moved instances between the extract and the instance store";
        if (!fresh && !span.rebuilt && !full && same_keys && c.slots.size() == span.count && !presented_chunk(span.serial)) {
            std::copy(c.slots.begin(), c.slots.end(), slot_of_.begin() + static_cast<std::ptrdiff_t>(span.first));
            continue;
        }
        store_written_spans_.push_back(span.serial);
        // A column write can rebuild the entire span without changing a single part's slot.
        if (c.keys.size() == span.count &&
            std::equal(c.keys.begin(), c.keys.end(), extracted_.begin() + static_cast<std::ptrdiff_t>(span.first), [](const StoreKey& key, const ExtractedInstance& e) {
                return key == StoreKey{e.entity.id(), e.part};
            })) {
            for (std::uint32_t k = 0; k < span.count; ++k) {
                write(c.slots[k], extracted_[span.first + k], true);
                slot_of_[span.first + k] = c.slots[k];
            }
            continue;
        }
        old.clear();
        for (std::size_t k = 0; k < c.slots.size(); ++k) old.emplace(c.keys[k], c.slots[k]);
        std::vector<std::uint32_t> slots(span.count, kNoSlot);
        std::vector<StoreKey> keys(span.count);
        for (std::uint32_t k = 0; k < span.count; ++k) {
            const ExtractedInstance& e = extracted_[span.first + k];
            keys[k] = {e.entity.id(), e.part};
            const auto o = old.find(keys[k]);
            if (o == old.end()) { pending.push_back({span.serial, k, span.first + k}); continue; }
            slots[k] = o->second;
            old.erase(o);
            write(slots[k], e, true);
            slot_of_[span.first + k] = slots[k];
        }
        for (std::size_t k = 0; k < c.slots.size(); ++k) if (const auto o = old.find(c.keys[k]); o != old.end() && o->second == c.slots[k]) orphans.emplace(c.keys[k], c.slots[k]);
        c.slots = std::move(slots);
        c.keys = std::move(keys);
    }
    // chunks the extractor dropped give up their slots; the ones left are freed in slot order, so slot numbers never depend on the map's order
    std::vector<std::uint64_t> stale;
    for (const auto& [serial, c] : store_chunks_) if (c.frame != store_pass_) stale.push_back(serial);
    std::sort(stale.begin(), stale.end());
    for (const std::uint64_t serial : stale) {
        const StoreChunk& c = store_chunks_.at(serial);
        for (std::size_t k = 0; k < c.slots.size(); ++k) orphans.emplace(c.keys[k], c.slots[k]);
    }
    if (!mismatch.empty() && store_mismatch_.empty()) {
        store_mismatch_ = mismatch;
        core::emit(core::Severity::Error, "renderer", mismatch);
    }
    std::vector<const Pending*> fresh_parts;
    for (const Pending& p : pending) {
        const ExtractedInstance& e = extracted_[p.index];
        const auto o = orphans.find(StoreKey{e.entity.id(), e.part});
        if (o == orphans.end()) { fresh_parts.push_back(&p); continue; }
        const std::uint32_t slot = o->second;
        orphans.erase(o);
        write(slot, e, true);
        store_chunks_.at(p.serial).slots[p.k] = slot;
        slot_of_[p.index] = slot;
    }
    // the slots nobody took are freed before the new parts take slots, in slot order
    std::vector<std::uint32_t> unused;
    for (const auto& [key, slot] : orphans) unused.push_back(slot);
    std::sort(unused.begin(), unused.end());
    for (const std::uint32_t slot : unused) store_free(slot);
    StoreBatch batch;
    const bool hides = !undrawn_.empty() && extractor_.world_id() == undrawn_world_;
    for (const Pending* p : fresh_parts) {
        const std::uint32_t slot = store_alloc();
        write(slot, extracted_[p->index], false);
        store_chunks_.at(p->serial).slots[p->k] = slot;
        slot_of_[p->index] = slot;
        if (hides && undrawn_.contains(extracted_[p->index].entity.id())) { store_wait_[slot] = 3; continue; }  // a new part of a hidden entity
        batch.slots.push_back(slot);
        if (batch.serials.empty() || batch.serials.back() != p->serial) batch.serials.push_back(p->serial);
    }
    for (const std::uint64_t serial : stale) store_chunks_.erase(serial);
    store_presented_serials_ = std::move(presented_serials);
    // the renderers that entered wait as one batch while the budget holds any of them back (manual 15, "Entering and leaving")
    const bool bounded = history && store_budget_ != 0;
    if (!batch.slots.empty() && !bounded && store_batches_.empty()) store_entered_ += static_cast<std::uint32_t>(batch.slots.size());
    else if (!batch.slots.empty()) {
        batch.id = ++store_batch_serial_;
        batch.pass = store_pass_;
        batch.held = static_cast<std::uint32_t>(batch.slots.size());
        for (const std::uint32_t slot : batch.slots) { store_wait_[slot] = 1; store_wait_batch_[slot] = batch.id; set_bit(store_held_, slot, true); }
        store_batches_.push_back(std::move(batch));
    }
    // the instances after the chunks (draws without entities, far-field proxies) keep a slot by position; a new one draws at once
    slot_of_.resize(extracted_.size());
    auto write_tail = [&](std::size_t from, std::size_t to) {
        for (std::size_t k = from; k < to; ++k) {
            const ExtractedInstance& e = extracted_[end + k];
            const StoreKey key{e.entity.id(), e.part};
            const bool kept = k < store_tail_.slots.size() && store_tail_.keys[k] == key;
            if (k >= store_tail_.slots.size()) { store_tail_.slots.push_back(store_alloc()); store_tail_.keys.push_back(key); ++store_entered_; }
            store_tail_.keys[k] = key;
            write(store_tail_.slots[k], e, kept);
            slot_of_[end + k] = store_tail_.slots[k];
        }
    };
    write_tail(0, extracted_.size() - end);
    if (!store_batches_.empty()) {
        // the frame's own writes are known: the settling records and the proxies a hold would keep come on top
        std::uint64_t ahead = 0;
        for (const std::string& key : streamed_switched_) if (const auto it = streamed_sets_.find(key); it != streamed_sets_.end()) ahead += it->second.instances.size();
        if (history) for (const std::uint32_t s : store_moved_last_) ahead += store_moved_flag_[s] == 0 && store_used_[s] != 0 && !same(store_[s].prev_world, store_[s].world) ? 1u : 0u;
        admit_store(ahead, bounded);
        if (!store_batches_.empty()) {
            const std::size_t before = extracted_.size();
            hold_streamed_switches();
            slot_of_.resize(extracted_.size());
            write_tail(before - end, extracted_.size() - end);
        }
    }
    streamed_switched_.clear();
    sync_undrawn();
    const std::size_t tail = extracted_.size() - end;
    while (store_tail_.slots.size() > tail) { store_free(store_tail_.slots.back()); store_tail_.slots.pop_back(); store_tail_.keys.pop_back(); }
    for (const std::uint32_t row : overridden_rows_) if (row < slot_of_.size()) store_overridden_.push_back(slot_of_[row]);
    overridden_rows_.clear();
    if (had_ambient_ || !extractor_.ambient.empty()) {
        JAGE_PROFILE_ZONE("store-ambient", "renderer");
        for (const std::uint32_t slot : slot_of_) {
            const auto word = store_ambient(store_[slot], store_entity_[slot]);
            if (store_[slot].ambient == word) continue;
            GpuInstance gi = store_[slot];
            gi.ambient = word;
            store_put(slot, gi);
        }
        had_ambient_ = !extractor_.ambient.empty();
    }
    if (!history) return;
    for (const std::uint32_t s : store_moved_) if (store_moved_flag_[s] == 2) store_moved_flag_[s] = 1;
    // a record that moved last frame and stands still now: its velocity settles to zero
    for (const std::uint32_t s : store_moved_last_) {
        if (store_moved_flag_[s] != 0 || store_used_[s] == 0 || same(store_[s].prev_world, store_[s].world)) continue;
        GpuInstance gi = store_[s];
        std::memcpy(gi.prev_world, gi.world, 64);
        store_put(s, gi);
    }
}

void Renderer::admit_store(std::uint64_t ahead, bool bounded) {
    // the records this frame must upload come first: written records that draw (moved, rebound, an origin's move)
    std::uint64_t room = ~0ull;
    if (bounded) {
        std::uint64_t due = ahead;
        for (std::size_t w = 0; w < store_dirty_.size(); ++w) due += static_cast<std::uint64_t>(std::popcount(store_dirty_[w] & ~store_held_[w]));
        const std::uint64_t spent = store_bytes_ + due * sizeof(GpuInstance);
        room = store_budget_ > spent ? (store_budget_ - spent) / sizeof(GpuInstance) : 0;
        // a quarter of the budget always goes to the waiting batches: they enter even when the frame's own writes take all of it
        room = std::max<std::uint64_t>(room, std::max<std::uint64_t>(1, store_budget_ / sizeof(GpuInstance) / 4));
    }
    while (!store_batches_.empty()) {
        StoreBatch& b = store_batches_.front();
        for (const std::uint32_t s : b.slots) {
            if (room == 0) break;
            if (store_wait_[s] != 1 || store_wait_batch_[s] != b.id) continue;
            store_wait_[s] = 2;
            set_bit(store_held_, s, false);
            --b.held;
            --room;
        }
        if (b.held != 0) break;
        // every record of the batch is on its way up in this frame's upload: the batch draws from this frame on
        for (const std::uint32_t s : b.slots) if (store_wait_[s] == 2 && store_wait_batch_[s] == b.id) { store_wait_[s] = 0; ++store_entered_; }
        // a cull sync saw them hidden: it compares their chunks' instances again
        if (b.pass != store_pass_) store_written_spans_.insert(store_written_spans_.end(), b.serials.begin(), b.serials.end());
        store_batches_.pop_front();
    }
}

void Renderer::set_entities_drawn(std::uint64_t world_id, std::span<const std::uint64_t> entities, bool drawn) {
    if (world_id != undrawn_world_) { draw_all_entities(); undrawn_world_ = world_id; }
    if (entities.empty()) return;
    undrawn_dirty_ = true;
    if (!drawn) { undrawn_waiting_.push_back(UndrawnWait{{entities.begin(), entities.end()}}); return; }
    for (const std::uint64_t e : entities) undrawn_.erase(e);
    if (undrawn_waiting_.empty()) return;
    const std::unordered_set<std::uint64_t> back(entities.begin(), entities.end());
    for (UndrawnWait& w : undrawn_waiting_) std::erase_if(w.entities, [&](std::uint64_t e) { return back.contains(e); });
}

void Renderer::draw_all_entities() {
    undrawn_dirty_ = undrawn_dirty_ || !undrawn_.empty();
    undrawn_.clear();
    undrawn_waiting_.clear();
}

void Renderer::sync_undrawn() {
    const std::uint64_t world = extractor_.world_id();
    if (world == undrawn_world_) {
        for (UndrawnWait& w : undrawn_waiting_) {
            // what entered with the switch is the newest batch; the batches draw in their order
            if (!w.stamped) { w.batch = store_batch_serial_; w.stamped = true; }
            if (!store_batches_.empty() && store_batches_.front().id <= w.batch) continue;
            undrawn_.insert(w.entities.begin(), w.entities.end());
            w.entities.clear();
            undrawn_dirty_ = true;
        }
        std::erase_if(undrawn_waiting_, [](const UndrawnWait& w) { return w.stamped && w.entities.empty(); });
    }
    if (!undrawn_dirty_ && world == undrawn_shown_world_) return;
    undrawn_dirty_ = false;
    undrawn_shown_world_ = world;
    const bool hides = !undrawn_.empty() && world == undrawn_world_;
    for (const auto& [serial, c] : store_chunks_) {
        bool switched = false;
        for (std::size_t k = 0; k < c.slots.size(); ++k) {
            const std::uint32_t slot = c.slots[k];
            const std::uint8_t wait = store_wait_[slot];
            const bool hide = hides && undrawn_.contains(c.keys[k].entity);
            if (hide == (wait == 3)) continue;
            if (hide && wait != 0) { undrawn_dirty_ = true; continue; }  // its own batch draws first
            store_wait_[slot] = hide ? 3 : 0;
            switched = true;
        }
        if (switched) store_written_spans_.push_back(serial);
    }
}

void Renderer::hold_streamed_switches() {
    // a far-field set switched to its sources this frame keeps its proxies until the waiting batches draw (no frame draws neither)
    for (const std::string& key : streamed_switched_) {
        const auto it = streamed_sets_.find(key);
        if (it == streamed_sets_.end() || !it->second.sources) continue;
        it->second.sources = false;
        streamed_changed_ = true;
        ++streamed_shown_sets_;
        streamed_pending_.emplace_back(key, true);
        for (ExtractedInstance x : it->second.instances) {
            x.world.m[12] -= render_origin_.x; x.world.m[13] -= render_origin_.y; x.world.m[14] -= render_origin_.z;
            extracted_.push_back(x);
        }
    }
}

void Renderer::refresh_store_probes(const RenderSettings& settings) {
    // a record's probe follows the probes' boxes, importance, positions and rotations; where the atlas keeps a probe changes no record
    const bool active = !settings.reflection_probe_blending && !probe_records_.empty();
    std::vector<std::array<float, 16>> keys(active ? probe_records_.size() : 0);
    for (std::size_t i = 0; i < keys.size(); ++i) std::memcpy(keys[i].data(), &probe_records_[i], 64);
    const bool rotation = settings.reflection_probe_rotation;
    if (active == (store_probe_hash_ != 0) && rotation == store_probe_rotation_ && keys == store_probe_keys_) return;
    // the same probes, some moved or resized: only the records the old or the new box of a changed probe reaches pick again
    const bool whole = active != (store_probe_hash_ != 0) || rotation != store_probe_rotation_ || keys.size() != store_probe_keys_.size();
    // a changed probe reaches what overlaps its box; with rotation, what lies within its half diagonal plus sqrt 3 bounds half diagonals
    std::vector<std::array<float, 6>> reach;
    auto box = [&](const std::array<float, 16>& k) {
        if (!rotation) return std::array<float, 6>{k[4], k[5], k[6], k[0], k[1], k[2]};
        const float hx = (k[0] - k[4]) * 0.5f, hy = (k[1] - k[5]) * 0.5f, hz = (k[2] - k[6]) * 0.5f;
        return std::array<float, 6>{(k[0] + k[4]) * 0.5f, (k[1] + k[5]) * 0.5f, (k[2] + k[6]) * 0.5f, std::sqrt(hx * hx + hy * hy + hz * hz), 0, 0};
    };
    if (!whole) for (std::size_t i = 0; i < keys.size(); ++i) if (keys[i] != store_probe_keys_[i]) { reach.push_back(box(store_probe_keys_[i])); reach.push_back(box(keys[i])); }
    store_probe_hash_ = active ? 1 : 0;
    store_probe_rotation_ = rotation;
    store_probe_keys_ = std::move(keys);
    auto reached = [&](const GpuInstance& g, const std::array<float, 6>& b) {
        if (!rotation) return g.bounds_max[0] >= b[0] && g.bounds_min[0] <= b[3] && g.bounds_max[1] >= b[1] && g.bounds_min[1] <= b[4] && g.bounds_max[2] >= b[2] && g.bounds_min[2] <= b[5];
        const float hx = (g.bounds_max[0] - g.bounds_min[0]) * 0.5f, hy = (g.bounds_max[1] - g.bounds_min[1]) * 0.5f, hz = (g.bounds_max[2] - g.bounds_min[2]) * 0.5f;
        const float dx = g.bounds_min[0] + hx - b[0], dy = g.bounds_min[1] + hy - b[1], dz = g.bounds_min[2] + hz - b[2];
        const float r = 1.7320508f * std::sqrt(hx * hx + hy * hy + hz * hz) + b[3];
        return dx * dx + dy * dy + dz * dz <= r * r * 1.0001f;
    };
    for (std::uint32_t s = 0; s < transient_base_; ++s) {
        if (store_used_[s] == 0) continue;
        const GpuInstance& old = store_[s];
        if (!whole && std::none_of(reach.begin(), reach.end(), [&](const std::array<float, 6>& b) { return reached(old, b); })) continue;
        GpuInstance gi = old;
        store_probe(gi);
        ++store_built_;
        store_put(s, gi);
    }
}

std::uint32_t Renderer::store_transient(const GpuInstance& gi) {
    const std::uint32_t slot = transient_base_ + transient_count_++;
    if (store_.size() <= slot) { store_.resize(static_cast<std::size_t>(slot) + 1); store_entity_.resize(store_.size(), 0); }
    store_[slot] = gi;
    store_entity_[slot] = 0;
    return slot;
}

void Renderer::recover_store_uploads(std::size_t from) {
    for (std::size_t i = from; i < store_pending_.size(); ++i) {
        const StorePending& p = store_pending_[i];
        if (p.done->load(std::memory_order_acquire)) continue;
        if (p.all) store_capacity_ = 0;
        for (const auto& run : p.runs)
            for (std::uint32_t slot = run[0]; slot < std::min(run[1], transient_base_); ++slot) store_dirty_[slot / 64] |= 1ull << (slot % 64);
        if (p.frame == frame_) transient_uploaded_ = std::min(transient_uploaded_, p.transient_from);
    }
    store_pending_.resize(std::min(from, store_pending_.size()));
}

// Keep each slot range and its draw lists in one binding. Extra views can share a second copy of the range.
bool Renderer::plan_store_windows(std::uint32_t need) {
    const std::uint64_t reach = store_reach();
    const std::uint32_t slots = store_window_slots_;
    const std::uint64_t alignment = std::lcm<std::uint64_t, std::uint64_t>(256, device_.capabilities().storage_offset_alignment);
    const auto add = [&](std::uint32_t first, std::uint32_t count) {
        const auto end = store_windows_.empty() ? 0 : store_windows_.back().offset + store_windows_.back().bytes;
        const auto offset = (end + alignment - 1) / alignment * alignment;
        store_windows_.push_back({offset, std::min(reach, count * cull::store_slot_bytes(store_shadow_views_)), first, count});
    };
    const auto tail = need % slots;
    const auto rounded = (tail + tail / 4 + kStoreGrowth - 1) / kStoreGrowth * kStoreGrowth;
    const auto capacity = std::max(1u, need - tail + std::min(slots, rounded));
    const bool shrink = store_shortfall_.plan.empty() ? store_capacity_ > 4ull * std::max(capacity, kStoreGrowth)
                                                      : store_shortfall_.due(frame_) && store_capacity_ > capacity;
    bool changed = store_windows_.empty() || store_plan_slots_ != slots || store_plan_reach_ != reach || store_plan_views_ != store_shadow_views_ ||
                   store_capacity_ < need || shrink;
    if (changed) {
        store_windows_.clear();
        store_plan_slots_ = slots;
        store_plan_views_ = store_shadow_views_;
        store_plan_reach_ = reach;
        store_capacity_ = capacity;
        for (std::uint32_t first = 0; first < store_capacity_; first += slots)
            add(first, std::min(slots, static_cast<std::uint32_t>(store_capacity_) - first));
    }
    for (StoreWindow& w : store_windows_) w.entries = 0;
    const auto ranges = static_cast<std::size_t>((store_capacity_ + slots - 1) / slots);
    std::vector<std::size_t> current(ranges);
    std::iota(current.begin(), current.end(), std::size_t{0});
    for (auto* draws : {&buckets_, &shadow_buckets_}) for (Bucket& b : *draws) {
        if (b.procedural) continue;
        const auto reject = [&] {
            store_unreachable_ += b.store_count;
            b.store_list = b.store_first = b.gpu_arg = kNoSlot;
            b.store_count = b.instance_count = 0;
            core::emit(core::Severity::Error, "renderer", "instance store: the draw list and its records do not fit their binding window");
        };
        if (b.gpu_arg == kNoSlot) {
            b.store_count = b.index_count != 0 ? 1u : b.instance_count;
            if (b.store_count == 0) continue;
            if (std::uint64_t{b.first_instance} + b.store_count > visible_.size()) { reject(); continue; }
            b.store_first = (visible_[b.first_instance][0] & kVisibleIndex) / slots * slots;
            const auto first = visible_.begin() + static_cast<std::ptrdiff_t>(b.first_instance);
            if (std::any_of(first, first + static_cast<std::ptrdiff_t>(b.store_count), [&](const auto& entry) {
                    const auto slot = entry[0] & kVisibleIndex;
                    return slot >= need || slot - b.store_first >= slots;
                })) { reject(); continue; }
        } else {
            const CullSegment& segment = draws == &buckets_ ? cull_->camera : cull_->shadow;
            const CullRegion& region = segment.regions[b.cull_key];
            b.store_count = std::min(region.high, 2 * region.members);
            if (b.store_count == 0) continue;
        }
        if (b.store_first >= need || b.store_first % slots != 0) { reject(); continue; }
        auto& index = current[b.store_first / slots];
        const auto count = store_windows_[index].count;
        const auto records = count * sizeof(GpuInstance) / 8;
        const auto required = records + b.store_count;
        if (required > store_windows_[index].bytes / 8) { reject(); continue; }
        if (required + store_windows_[index].entries > store_windows_[index].bytes / 8) {
            index = std::max(index + 1, ranges);
            while (index < store_windows_.size() && store_windows_[index].first != b.store_first) ++index;
            if (index == store_windows_.size()) {
                add(b.store_first, count);
                changed = true;
            }
        }
        StoreWindow& w = store_windows_[index];
        b.store_offset = w.offset;
        b.store_list = static_cast<std::uint32_t>(records) + w.entries;
        w.entries += b.store_count;
    }
    return changed;
}

std::uint32_t Renderer::store_window_size(const RenderSettings& settings, std::uint32_t slots) noexcept {
    // Leave room for the visible lists beside the records, including the shadow views.
    const std::uint64_t reach = store_reach();
    const std::uint64_t single = reach / (sizeof(GpuInstance) + sizeof(GpuInstance) / 4);
    const auto levels = settings.sun_shadows == SunShadows::Floor ? kSunShadowFloorLevels : std::clamp(settings.shadow_levels, 1u, 4u);
    store_shadow_views_ = settings.shadows ? levels + (overhead_request_.active ? 1u : 0u) : 0u;
    const std::uint64_t split = reach / cull::store_slot_bytes(store_shadow_views_);
    const bool keep_split = store_window_slots_ == split && slots > single * 3 / 4;
    return static_cast<std::uint32_t>(std::max<std::uint64_t>(1, slots > single || keep_split ? split : single));
}

std::uint64_t Renderer::store_memory_limit() const noexcept {
    const auto& caps = device_.capabilities();
    // D3D12 reports only the dedicated reservation on a unified adapter.
    auto memory = caps.device_memory;
    if (memory == 0 || (caps.backend == r::Backend::D3D12 && caps.unified_memory)) memory = store_host_memory_;
    if (memory == 0) memory = 2ull << 30;
    // GLES also keeps a host copy and record textures.
    const auto limit = memory / (caps.backend == r::Backend::Gles ? 12 : 4);
    return caps.local_memory_budget != 0 ? std::min(limit, caps.local_memory_budget) : limit;
}

// Keep the complete ranges and pack the last lists behind the records that fit.
std::uint32_t Renderer::fit_store_windows(std::uint32_t need, std::uint64_t bytes) {
    const auto stride = cull::store_slot_bytes(store_shadow_views_);
    std::uint32_t resident = 0, partial = kNoSlot;
    std::size_t kept = 0;
    for (StoreWindow& w : store_windows_) {
        if (w.offset >= bytes) break;
        w.bytes = std::min(w.bytes, bytes - w.offset);
        if (w.count * sizeof(GpuInstance) + w.entries * 8ull > w.bytes) {
            if (w.first != resident || w.bytes < sizeof(GpuInstance) + 16) break;
            partial = w.first;
            w.count = static_cast<std::uint32_t>(std::max<std::uint64_t>(1, w.bytes / stride));
        }
        if (w.first == resident) resident += w.count;
        w.entries = 0;
        ++kept;
    }
    std::vector<std::uint8_t> compact_ranges(kept, 0);
    if (partial != kNoSlot) compact_ranges[partial / store_window_slots_] = 1;
    for (auto i = kept; i < store_windows_.size(); ++i) {
        const auto first = store_windows_[i].first;
        if (first < resident) compact_ranges[first / store_window_slots_] = 1;
    }
    store_windows_.resize(kept);
    store_capacity_ = resident;
    resident = std::min(resident, need);
    for (auto s = resident; s < transient_base_; ++s) store_unreachable_ += store_used_[s];
    store_unreachable_ += need - std::max(resident, transient_base_);
    if (cull_ && cull_->gpu) {
        auto& slots = cull_->frame[cull::kFSlots];
        slots = std::min(slots, resident);
    }
    // A clipped range or a lost overflow copy needs only the selected LODs.
    const auto compact = [&](Bucket& b, bool shadow) {
        const CullState& c = *cull_;
        const auto* frame = c.frame.data();
        const CullSegment& segment = shadow ? c.shadow : c.camera;
        const CullRegion& region = segment.regions[b.cull_key];
        b.first_instance = static_cast<std::uint32_t>(visible_.size());
        for (auto pos = region.start * 32; pos < region.start * 32 + region.high; ++pos) {
            const auto entry = segment.owners[pos], slot = entry & kVisibleIndex;
            if (slot >= resident) continue;
            const auto append = [&](const auto& decision, std::uint32_t flags) {
                for (std::uint32_t i = 0; i < decision.count; ++i)
                    if (decision.entries[i].pos == pos) visible_.push_back({entry | flags, std::bit_cast<std::uint32_t>(decision.entries[i].fade)});
            };
            if (shadow) {
                const auto view = (b.gpu_arg - c.camera_keys.size()) / c.shadow_keys.size();
                cull::ShadowOut decision;
                cull::decide_shadow_entries(frame, c.tables.data(), c.records.data(), slot, decision);
                bool receiver = false;
                const auto* words = frame + frame[cull::kFViewsAt] + view * cull::kViewWords;
                if (!cull::view_hits(words, c.records[slot], decision.impostor, receiver)) continue;
                const auto level = cull::view_level(frame, c.tables.data(), c.group_info.data(), words, c.records[slot], decision);
                if (level == cull::kViewCamera) append(decision, kVisibleNoMotion | kVisibleNoProbe);
                else if (level != cull::kViewNothing && cull::view_position(frame, c.tables.data(), c.records[slot], level - 1) == pos)
                    visible_.push_back({entry | kVisibleNoMotion | kVisibleNoProbe, 0u});
            } else {
                cull::CameraOut decision;
                cull::decide_camera(frame, c.tables.data(), c.records.data(), slot, decision);
                append(decision, frame[cull::kFEntryBits]);
            }
        }
        b.store_count = static_cast<std::uint32_t>(visible_.size()) - b.first_instance;
        b.gpu_arg = kNoSlot;
    };
    std::size_t arg = 0;
    for (auto* draws : {&buckets_, &shadow_buckets_}) for (Bucket& b : *draws) {
        const auto count_at = arg++ * 5 + 1;
        if (b.procedural) continue;
        const auto drop = [&] {
            b.store_list = b.store_first = b.gpu_arg = kNoSlot;
            b.instance_count = b.store_count = 0;
        };
        if (b.store_count == 0 || b.store_first >= resident) { drop(); continue; }
        const auto range = b.store_first / store_window_slots_;
        if (compact_ranges[range] != 0) {
            if (b.gpu_arg != kNoSlot) compact(b, draws == &shadow_buckets_);
            b.store_offset = store_windows_[range].offset;
        }
        if (b.gpu_arg == kNoSlot) {
            auto first = visible_.begin() + static_cast<std::ptrdiff_t>(b.first_instance);
            auto last = std::remove_if(first, first + static_cast<std::ptrdiff_t>(b.store_count), [&](const auto& entry) { return (entry[0] & kVisibleIndex) >= resident; });
            b.store_count = static_cast<std::uint32_t>(last - first);
            if (b.store_count == 0) { drop(); continue; }
            if (b.index_count == 0) {
                b.instance_count = b.store_count;
                if (count_at < indirect_args_.size()) indirect_args_[count_at] = b.instance_count;
            }
        }
        auto w = std::lower_bound(store_windows_.begin(), store_windows_.end(), b.store_offset,
                                  [](const StoreWindow& window, std::uint64_t offset) { return window.offset < offset; });
        while (w != store_windows_.end() && (w->first != b.store_first || w->count * sizeof(GpuInstance) + (w->entries + b.store_count) * 8ull > w->bytes)) ++w;
        if (w == store_windows_.end()) {
            store_unreachable_ += b.store_count;
            drop();
            continue;
        }
        b.store_offset = w->offset;
        b.store_list = static_cast<std::uint32_t>(w->count * sizeof(GpuInstance) / 8) + w->entries;
        w->entries += b.store_count;
    }
    return resident;
}

bool Renderer::submit_store(rendergraph::Graph& graph) {
    // an earlier frame's upload whose pass never ran (its graph did not compile or was dropped): what it carried is written again
    const auto current = std::stable_partition(store_pending_.begin(), store_pending_.end(), [&](const StorePending& p) { return p.frame != frame_; });
    std::vector<StorePending> kept(std::make_move_iterator(current), std::make_move_iterator(store_pending_.end()));
    store_pending_.erase(current, store_pending_.end());
    for (const StorePending& p : store_pending_) if (!p.done->load(std::memory_order_acquire)) store_carry_lost_ = true;  // the old buffer lacks them
    recover_store_uploads(0);
    store_pending_ = std::move(kept);
    if (store_retired_.valid() && store_retired_frame_ != frame_) { device_.destroy(store_retired_); store_retired_ = {}; }
    StorePending pending;
    pending.frame = frame_;
    pending.transient_from = transient_uploaded_;
    std::vector<std::array<std::uint32_t, 2>> runs;
    const std::uint32_t need = transient_base_ + transient_count_;
    const std::uint64_t gpu_lists = cull_list_entries() + occlusion_list_entries();
    const auto capacity = store_capacity_with(occlusion_list_entries());
    const auto limit = store_memory_limit();
    const auto previous_capacity = store_capacity_;
    StoreShortfall& shortage = store_shortfall_;
    const bool degraded = !shortage.plan.empty();
    bool retain = degraded && !store_remake_ && need <= shortage.capacity && shortage.limit == limit &&
                  !(shortage.retry && shortage.due(frame_));
    bool windowed = retain || !store_fits(occlusion_list_entries());
    bool all = false;
    // a new buffer: the device copies the records the old one holds (a compaction's moves), only what changed is uploaded
    r::BufferHandle old_buffer;
    std::uint64_t old_records = 0;
    std::vector<std::array<std::uint64_t, 3>> carried;  // source offset, destination slot, records
    if (windowed) {
        if (retain) {
            store_windows_ = shortage.plan;
            store_capacity_ = shortage.capacity;
        } else if (degraded) {
            store_windows_.clear();
        }
        const bool changed = plan_store_windows(need);
        if (changed) retain = false;
        if (retain && shortage.due(frame_)) shortage.checked = frame_;
        all = !retain && (changed || !store_buffer_.valid() || store_remake_ || store_buffer_bytes_ > limit);
        entry_capacity_ = entries_used_ = 0;
    } else if (capacity.resize) {
        if (!store_windows_.empty()) {
            store_windows_.clear();
            store_capacity_ = 0;
        }
        if (store_buffer_.valid() && store_capacity_ != 0 && !store_carry_lost_) {
            old_buffer = store_buffer_;
            old_records = entry_capacity_ * 8 + sizeof(GpuInstance);
            if (store_remake_) for (const auto& c : store_carry_) carried.push_back({old_records + std::uint64_t{c[0]} * sizeof(GpuInstance), c[1], c[2]});
            else if (const std::uint64_t n = std::min<std::uint64_t>(store_capacity_, transient_base_); n != 0) carried.push_back({old_records, 0, n});
        }
        store_capacity_ = capacity.records;
        entry_capacity_ = capacity.entries;
        all = true;
    }
    bool ok = !retain;
    std::uint32_t resident = need;
    if (retain) {
        resident = fit_store_windows(need, std::min(limit, store_buffer_bytes_));
        all = previous_capacity != store_capacity_;
    } else if (all) {
        const auto wanted = windowed ? store_windows_.back().offset + store_windows_.back().bytes : capacity.bytes();
        r::BufferDesc bd;
        bd.size = std::min(wanted, limit);
        bd.usage = r::BufferUsage::Storage | r::BufferUsage::CopyDest | r::BufferUsage::CopySource;
        bd.memory = r::MemoryKind::Device;
        bd.name = "instance-store";
        r::BufferHandle replacement;
        const bool reuse = store_buffer_.valid() && store_buffer_bytes_ == bd.size && wanted > limit;
        if (!reuse) {
            while (bd.size >= sizeof(GpuInstance) + 16) {
                replacement = device_.create_buffer(bd);
                if (replacement.valid() || store_buffer_.valid()) break;
                bd.size /= 2;
            }
        }
        ok = replacement.valid() && bd.size == wanted;
        if (replacement.valid()) {
            if (ok && old_buffer.valid()) { store_retired_ = old_buffer; store_retired_frame_ = frame_; }
            else if (store_buffer_.valid()) device_.destroy(store_buffer_);
            store_buffer_ = replacement;
            store_buffer_bytes_ = bd.size;
        }
        if (ok) {
            shortage.plan.clear();
        } else {
            if (!degraded) {
                core::emit(core::Severity::Error, "renderer", wanted > limit
                    ? "instance store: the reserve exceeds the device budget, drawing only resident records"
                    : "instance store: buffer allocation failed, drawing only resident records");
            }
            old_buffer = {};
            carried.clear();
            entry_capacity_ = 0;
            if (!windowed) {
                (void)plan_store_windows(need);
                windowed = true;
            }
            shortage.plan = store_windows_;
            shortage.capacity = store_capacity_;
            shortage.limit = limit;
            shortage.checked = frame_;
            shortage.retry = !reuse && (!replacement.valid() || bd.size < std::min(wanted, limit));
            resident = fit_store_windows(need, std::min(limit, store_buffer_bytes_));
        }
        entries_used_ = 0;
    }
    instance_buffer_ = store_buffer_;
    const std::uint64_t record_offset = entry_capacity_ * 8 + sizeof(GpuInstance);  // the empty record sits before the records
    store_remade_ = store_remade_ || all;
    if (all) {
        transient_uploaded_ = 0;
        // without a buffer to copy from every live record is written; a held one keeps waiting for the budget either way
        if (!old_buffer.valid()) for (std::uint32_t s = 0; s < std::min(transient_base_, resident); ++s) if (store_used_[s] != 0) store_dirty_[s / 64] |= 1ull << (s % 64);
        store_remake_ = false;
        store_carry_lost_ = false;
        store_carry_.clear();
    }
    {
        for (std::size_t w = 0; w < store_dirty_.size(); ++w) {
            // a held record keeps its dirty bit until the budget lets it go
            std::uint64_t bits = store_dirty_[w] & ~store_held_[w];
            store_dirty_[w] &= store_held_[w];
            while (bits != 0) {
                const int low = std::countr_zero(bits), len = std::countr_one(bits >> low);
                bits &= len + low >= 64 ? 0ull : ~(((1ull << len) - 1) << low);
                const auto first = static_cast<std::uint32_t>(w * 64) + static_cast<std::uint32_t>(low);
                if (!runs.empty() && runs.back()[1] == first) runs.back()[1] += static_cast<std::uint32_t>(len);
                else runs.push_back({first, first + static_cast<std::uint32_t>(len)});
            }
        }
    }
    if (!ok) {
        std::erase_if(runs, [&](const auto& run) { return run[0] >= resident; });
        if (!runs.empty()) runs.back()[1] = std::min(runs.back()[1], resident);
    }
    for (const auto& run : runs) store_bytes_ += static_cast<std::uint64_t>(run[1] - run[0]) * sizeof(GpuInstance);
    store_bytes_peak_ = std::max(store_bytes_peak_, store_bytes_);
    if (!carried.empty()) {
        // the device copies only the records this upload does not write: no two copies of a frame write the same bytes
        std::vector<std::uint8_t> uploaded(transient_base_, 0);
        for (const auto& run : runs) std::fill(uploaded.begin() + static_cast<std::ptrdiff_t>(run[0]), uploaded.begin() + static_cast<std::ptrdiff_t>(std::min(run[1], transient_base_)), std::uint8_t{1});
        std::vector<std::array<std::uint64_t, 3>> split;
        for (const auto& c : carried)
            for (std::uint64_t i = 0; i < c[2]; ++i) {
                const std::uint64_t dst = c[1] + i, src = c[0] + i * sizeof(GpuInstance);
                if (dst < uploaded.size() && uploaded[static_cast<std::size_t>(dst)] != 0) continue;
                if (!split.empty() && split.back()[1] + split.back()[2] == dst && split.back()[0] + split.back()[2] * sizeof(GpuInstance) == src) ++split.back()[2];
                else split.push_back({src, dst, 1});
            }
        carried = std::move(split);
        for (const auto& c : carried) store_carried_ += static_cast<std::uint32_t>(c[2]);
    }
    pending.runs = runs;
    pending.all = all;
    if (resident > transient_base_ + transient_uploaded_) runs.push_back({transient_base_ + transient_uploaded_, resident});
    transient_uploaded_ = resident - std::min(resident, transient_base_);
    // The logical list bases, in 8-byte entries. Split draws carry their own bases.
    const std::uint64_t lists = visible_.size();
    visible_base_ = static_cast<std::uint32_t>(entries_used_);
    // the GPU cull stage's lists behind the camera's (manual 15, "Cull stage"), then the occlusion lists
    gpu_list_base_ = entries_used_ + lists;
    occlusion_list_base_ = gpu_list_base_ + cull_list_entries();
    entries_used_ += gpu_lists;
    store_list_copies_ = 0;
    if ((!ok && store_windows_.empty()) || (runs.empty() && lists == 0 && carried.empty())) return ok;
    const std::size_t empty = all && !windowed ? sizeof(GpuInstance) : 0;  // a new buffer gets its empty record
    std::size_t bytes = static_cast<std::size_t>(lists) * 8 + empty;
    for (const auto& run : runs) bytes += static_cast<std::size_t>(run[1] - run[0]) * sizeof(GpuInstance);
    std::vector<std::uint8_t> staging(bytes);
    std::size_t at = 0;
    for (const auto& run : runs) { const std::size_t n = static_cast<std::size_t>(run[1] - run[0]) * sizeof(GpuInstance); std::memcpy(staging.data() + at, &store_[run[0]], n); at += n; }
    const std::uint64_t reach = store_reach();
    for (std::uint64_t k = 0; k < lists; ++k) {
        const std::size_t idx = static_cast<std::size_t>(k);
        const std::uint32_t entry = visible_[idx][0];
        const std::uint32_t v[2] = {windowed ? (entry & ~kVisibleIndex) | ((entry & kVisibleIndex) % store_window_slots_) * 15u
                                            : store_device_entry(entry, record_offset, reach), visible_[idx][1]};
        if (!windowed && (v[0] & kVisibleIndex) == (record_offset - sizeof(GpuInstance)) / 16) ++store_unreachable_;
        std::memcpy(staging.data() + at + k * 8, v, 8);
    }
    const r::BufferHandle src = frame_buffer(staging, r::BufferUsage::CopySource, "instance-store-upload");
    // copies in a pass's prologue at the head of the camera's graph: no command buffer or encoder of their own
    std::vector<std::array<std::uint64_t, 3>> copies, moves;  // source offset, destination offset, bytes
    for (const auto& c : carried) moves.push_back({c[0], record_offset + c[1] * sizeof(GpuInstance), c[2] * sizeof(GpuInstance)});
    at = 0;
    for (const auto& run : runs) {
        const std::uint64_t n = static_cast<std::uint64_t>(run[1] - run[0]) * sizeof(GpuInstance);
        if (!windowed) copies.push_back({at, record_offset + static_cast<std::uint64_t>(run[0]) * sizeof(GpuInstance), n});
        else for (const StoreWindow& w : store_windows_) {
            const auto first = std::max(w.first, run[0]), last = std::min(w.first + w.count, run[1]);
            if (first < last) copies.push_back({at + (first - run[0]) * sizeof(GpuInstance), w.offset + (first - w.first) * sizeof(GpuInstance), (last - first) * sizeof(GpuInstance)});
        }
        at += n;
    }
    const auto before_lists = copies.size();
    if (windowed) {
        for (const auto* draws : {&buckets_, &shadow_buckets_}) for (const Bucket& b : *draws)
            if (b.gpu_arg == kNoSlot && b.store_count != 0) copies.push_back({at + b.first_instance * 8ull, b.store_offset + b.store_list * 8ull, b.store_count * 8ull});
    } else if (lists != 0) copies.push_back({at, static_cast<std::uint64_t>(visible_base_) * 8, lists * 8});
    store_list_copies_ = static_cast<std::uint32_t>(copies.size() - before_lists);
    if (empty != 0) copies.push_back({at + lists * 8, record_offset - sizeof(GpuInstance), sizeof(GpuInstance)});
    entries_used_ += lists;
    pending.done = std::make_shared<std::atomic<bool>>(false);
    rendergraph::PassDesc p;
    p.name = "instance-store-upload";
    p.side_effects = true;
    p.prologue = [src, dst = store_buffer_, old = old_buffer, moves = std::move(moves), copies = std::move(copies), done = pending.done](rendergraph::PassContext& ctx) {
        const r::BufferBarrier to_copy[] = {{dst, r::ResourceState::Common, r::ResourceState::CopyDest}};
        ctx.list.barrier({}, to_copy);
        if (!moves.empty()) {
            // the old buffer's records first, then what changed over them
            const r::BufferBarrier from_old[] = {{old, r::ResourceState::Common, r::ResourceState::CopySource}};
            ctx.list.barrier({}, from_old);
            for (const auto& c : moves) ctx.list.copy_buffer(old, c[0], dst, c[1], c[2]);
            const r::BufferBarrier old_back[] = {{old, r::ResourceState::CopySource, r::ResourceState::Common}};
            ctx.list.barrier({}, old_back);
        }
        for (const auto& c : copies) ctx.list.copy_buffer(src, c[0], dst, c[1], c[2]);
        const r::BufferBarrier to_read[] = {{dst, r::ResourceState::CopyDest, r::ResourceState::Common}};
        ctx.list.barrier({}, to_read);
        done->store(true, std::memory_order_release);
    };
    store_pending_.push_back(std::move(pending));
    (void)graph.add_pass(std::move(p));
    return ok;
}

Renderer::StoreLayout Renderer::store_layout() const noexcept {
    StoreLayout l;
    if (store_capacity_ == 0 && !store_buffer_.valid()) return l;
    l.list_offset = 0;
    l.list_bytes = entries_used_ * 8;
    if (!store_windows_.empty()) {
        // The layout of the binding at offset zero, and the total size across all bindings.
        l.list_offset = store_windows_.front().count * sizeof(GpuInstance);
        l.list_bytes = store_windows_.front().entries * 8ull;
        l.record_offset = 0;
        l.buffer_bytes = store_windows_.back().offset + store_windows_.back().bytes;
        return l;
    }
    l.record_offset = entry_capacity_ * 8 + sizeof(GpuInstance);
    l.buffer_bytes = entry_capacity_ * 8 + (store_capacity_ + 1) * sizeof(GpuInstance);
    return l;
}

std::uint32_t Renderer::store_record_step() const noexcept { return static_cast<std::uint32_t>(store_layout().record_offset / 16); }

Renderer::CameraDecision Renderer::camera_decision(std::uint32_t slot) const noexcept {
    if (store_waits(slot)) return CameraDecision::Waiting;
    if (!cull_ || cull_->frame.size() < cull::kFHeader || slot >= cull_->records.size()) return CameraDecision::Unknown;
    const auto* frame = cull_->frame.data();
    const auto& r = cull_->records[slot];
    if (slot >= frame[cull::kFSlots] || !(r.flags & cull::kLive)) return CameraDecision::Unknown;
    if ((r.layers & frame[cull::kFLayers]) == 0) return CameraDecision::Layers;
    if (cull::group_out(frame, r.group)) return CameraDecision::Level;
    if (!(r.flags & cull::kCamera)) return CameraDecision::Hidden;
    if ((frame[cull::kFFlags] & cull::kFrustum) != 0 &&
        (((r.flags & cull::kSphere) != 0 && cull::sphere_outside(frame + cull::kFPlanes, r.centre[0], r.centre[1], r.centre[2], r.radius)) ||
         cull::box_outside(frame + cull::kFPlanes, r.lo, r.hi))) return CameraDecision::Outside;
    cull::CameraOut out;
    cull::decide_camera(frame, cull_->tables.data(), cull_->records.data(), slot, out);
    if (out.count) return CameraDecision::Submitted;
    return out.portal_culled || out.hlod_culled ? CameraDecision::Hidden : CameraDecision::Level;
}

void Renderer::index_store_entities() const {
    if (store_index_serial_ != store_entity_serial_) {
        // the index follows the store's entities: made again only after a slot changed its entity
        store_entity_index_.clear();
        for (std::uint32_t s = 0; s < transient_base_ && s < store_entity_.size(); ++s) if (store_entity_[s] != 0) store_entity_index_.emplace_back(store_entity_[s], s);
        std::sort(store_entity_index_.begin(), store_entity_index_.end());
        store_index_serial_ = store_entity_serial_;
    }
}

void Renderer::store_slots_of(std::span<const std::uint64_t> entities, std::vector<std::uint32_t>& out, bool include_hidden) {
    out.clear();
    if (entities.empty()) return;
    index_store_entities();
    for (const std::uint64_t e : entities) {
        for (auto it = std::lower_bound(store_entity_index_.begin(), store_entity_index_.end(), std::make_pair(e, 0u)); it != store_entity_index_.end() && it->first == e; ++it)
            if (include_hidden || (!store_waits(it->second) && cull_camera_draws(it->second))) out.push_back(it->second);  // a left-out plant has no outline
    }
    std::sort(out.begin(), out.end());
}

void Renderer::measure_instances(ecs::World& world, std::vector<MeasuredInstance>& out) {
    JAGE_PROFILE_ZONE("measure", "renderer");
    out.clear();
    if (measured_ == nullptr) measured_ = std::make_unique<Extractor>();
    Extractor& x = *measured_;
    x.set_mesh_parts(&mesh_parts_, mesh_parts_version_);
    x.set_sprite_bindings(&sprite_bindings_, sprite_version_, kSpriteQuadMeshId, kSpriteGridMeshId, kSpriteMaterialId, kSpriteMaskMaterialId);
    x.set_sorting_layers(&sprite_settings_);
    x.set_held_entities(extract_held_snapshot_.empty() ? nullptr : &extract_held_snapshot_, hold_version_.load(std::memory_order_acquire));
    std::vector<ExtractedInstance> found;
    std::vector<ExtractedLight> lights;
    ExtractedCamera camera;
    (void)x.extract(world, found, lights, camera, false);
    out.reserve(found.size());
    for (ExtractedInstance& e : found) {
        const auto mb = mesh_binding_.find(e.mesh_key);
        const GpuMesh* m = mb != mesh_binding_.end() && mb->second != 0 ? meshes_->mesh(mb->second) : nullptr;
        if (m == nullptr) continue;
        e.world.m[12] -= render_origin_.x; e.world.m[13] -= render_origin_.y; e.world.m[14] -= render_origin_.z;
        MeasuredInstance& i = out.emplace_back();
        std::memcpy(i.world, e.world.m, sizeof i.world);
        world_bounds(e.world, *m, i.bounds_min, i.bounds_max);
        i.entity = e.entity.id();
        i.layers = e.layers;
        i.camera = e.shadow_casting_mode != ShadowCastingMode::ShadowsOnly && e.weather_cover != WeatherCover::Only && !is_decal_mesh(e);
    }
}

std::uint64_t Renderer::store_reach() const noexcept { return std::min<std::uint64_t>(device_.capabilities().max_storage_range, store_range_limit_); }

std::uint32_t store_device_entry(std::uint32_t entry, std::uint64_t record_offset, std::uint64_t reach) noexcept {
    const std::uint64_t at = record_offset + static_cast<std::uint64_t>(entry & kVisibleIndex) * sizeof(GpuInstance);
    const std::uint64_t step = (at + sizeof(GpuInstance) <= reach ? at : record_offset - sizeof(GpuInstance)) / 16;
    return (entry & ~kVisibleIndex) | static_cast<std::uint32_t>(step);
}

std::uint32_t Renderer::instance_base(const Bucket& b) const noexcept {
    if (b.store_list != kNoSlot) return b.store_list;
    if (b.gpu_arg != 0xFFFFFFFFu) return static_cast<std::uint32_t>(gpu_list_base_) + b.first_instance;
    return b.procedural ? b.first_instance : visible_base_ + b.first_instance;
}

bool Renderer::store_fits(std::uint64_t extra) const noexcept {
    const auto reach = store_reach();
    const auto limit = !store_windows_.empty() && store_plan_reach_ == reach ? reach * 3 / 4 : reach;
    return transient_base_ <= store_window_slots_ && store_capacity_with(extra).bytes() <= std::min(limit, store_memory_limit());
}

// The store's bytes after this frame's lists and `extra` entries more, by submit_store's growth rule.
Renderer::StoreCapacity Renderer::store_capacity_with(std::uint64_t extra) const noexcept {
    const auto rounded = [](std::uint64_t n) { return (std::max<std::uint64_t>(n, kStoreGrowth) + kStoreGrowth - 1) / kStoreGrowth * kStoreGrowth; };
    const auto rounded_up = [](std::uint64_t n) { return (n + kStoreGrowth - 1) / kStoreGrowth * kStoreGrowth; };
    const std::uint64_t lists = visible_.size(), gpu_lists = cull_list_entries() + extra, need = transient_base_ + transient_count_;
    const std::uint64_t used = store_windows_.empty() ? entries_used_ : 0;
    const bool resize = !store_windows_.empty() || !store_buffer_.valid() || store_remake_ || store_capacity_ < need ||
                        store_capacity_ > 4 * rounded(need + need / 4) || used + lists + gpu_lists > entry_capacity_;
    const auto entries = resize ? std::max(entry_capacity_, std::bit_ceil(std::max<std::uint64_t>(kStoreGrowth * 4, (used + lists) * 2)) + rounded_up(gpu_lists)) : entry_capacity_;
    const auto records = resize ? rounded(need + need / 4) : store_capacity_;
    return {records, entries, resize};
}

GpuInstance Renderer::drawn_record(const Bucket& b, std::uint32_t k) const noexcept {
    const std::size_t at = static_cast<std::size_t>(b.first_instance) + k;
    if (b.procedural || at >= visible_.size()) return GpuInstance{};
    const std::array<std::uint32_t, 2>& v = visible_[at];
    const std::uint32_t slot = v[0] & kVisibleIndex;
    if (slot >= store_.size()) return GpuInstance{};
    GpuInstance gi = store_[slot];
    gi.lod_fade = std::bit_cast<float>(v[1]);
    if ((v[0] & kVisibleOutline) != 0) gi.flags |= 2u;
    if ((v[0] & kVisibleNoMotion) != 0) std::memcpy(gi.prev_world, gi.world, 64);
    if ((v[0] & kVisibleNoProbe) != 0) gi.flags &= ~0xFF00u;
    return gi;
}

std::uint64_t Renderer::drawn_entity(const Bucket& b, std::uint32_t k) const noexcept {
    const std::size_t at = static_cast<std::size_t>(b.first_instance) + k;
    if (b.procedural || at >= visible_.size()) return 0;
    const std::uint32_t slot = visible_[at][0] & kVisibleIndex;
    return slot < store_entity_.size() ? store_entity_[slot] : 0;
}

}  // namespace jage::renderer
