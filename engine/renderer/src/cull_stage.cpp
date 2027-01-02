// source: own, manual 15 "Cull stage"

// The cull stage (manual 15, "Cull stage"): records by store slot, slot tables, the CPU stage on jobs and the GPU stage's passes.
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <numeric>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <utility>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/ids.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/shadergraph/library.hpp"
#include "cull_stage.hpp"
#include "local_shadows.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;
using cull::kNone;

bool CullShadowKey::operator<(const CullShadowKey& o) const noexcept { return std::tie(program, shared, clip, cull, flipped, store_first, mesh, lod, material, level) < std::tie(o.program, o.shared, o.clip, o.cull, o.flipped, o.store_first, o.mesh, o.lod, o.material, o.level); }
void Renderer::CullStateFree::operator()(CullState* s) const noexcept { delete s; }

namespace {
constexpr std::size_t kCullChunk = 512;
constexpr std::uint32_t kKernelCount = 8;
constexpr const char* kKernels[kKernelCount] = {"csDecide", "csGather", "csTally", "csBlocks", "csApply", "csScatter", "csArgs", "csDraws"};
enum Kernel : std::uint32_t { kDecide, kGather, kTally, kBlocks, kApply, kScatter, kArgs, kDraws };
constexpr std::uint32_t kFreeOwner = kVisibleIndex;  // a free position's owner: past every slot
constexpr std::uint32_t kLoosePositions = 16384;     // positions a frame walks to make loose key boxes exact again

void cull_jobs(std::string_view name, std::size_t count, std::function<void(std::size_t, std::size_t)> fn) {
    if (count == 0) return;
    if (count == 1) { fn(0, 1); return; }
    jobs::Counter done;
    jobs::ParallelForDesc pf;
    pf.name = name;
    pf.subsystem = "renderer";
    pf.count = count;
    pf.batch = 1;
    pf.signal = &done;
    pf.fn = std::move(fn);
    jobs::parallel_for(std::move(pf));
    jobs::wait(done);
}
std::uint32_t fbits(float f) noexcept { return std::bit_cast<std::uint32_t>(f); }
float farther(float a, float b) noexcept { return a * a >= b * b ? a : b; }
float length3(float x, float y, float z) noexcept { return std::sqrt(x * x + y * y + z * z); }
void set_bit(std::vector<std::uint32_t>& bits, std::size_t word, std::uint32_t bit) noexcept { std::atomic_ref<std::uint32_t>(bits[word]).fetch_or(1u << bit, std::memory_order_relaxed); }
void expand(std::array<float, 6>& box, const cull::Record& r) noexcept {
    for (std::size_t k = 0; k < 3; ++k) { box[k] = std::min(box[k], r.lo[k]); box[k + 3] = std::max(box[k + 3], r.hi[k]); }
}
constexpr std::array<float, 6> kEmptyBox{3.4e38f, 3.4e38f, 3.4e38f, -3.4e38f, -3.4e38f, -3.4e38f};
void grow(CullRegion& g, const cull::Record& r) noexcept { expand(g.box, r); g.layers |= r.layers; g.banks = 0; }
void fill_mult(const std::vector<std::uint32_t>& keys, std::uint32_t levels, std::uint32_t width, std::uint32_t variants, std::vector<std::pair<std::uint32_t, std::uint32_t>>& out) {
    out.clear();
    for (std::uint32_t l = 0; l < levels; ++l) {
        for (std::uint32_t v = 0; v < variants; ++v) {
            const std::uint32_t k = keys[l * width + v];
            if (k == kNone) continue;
            bool seen_here = false;
            for (std::uint32_t u = 0; u < v; ++u) seen_here = seen_here || keys[l * width + u] == k;
            if (seen_here) continue;
            auto it = std::find_if(out.begin(), out.end(), [&](const auto& m) { return m.first == k; });
            if (it == out.end()) out.emplace_back(k, 1u);
            else it->second = std::min(it->second + 1u, 2u);
        }
    }
}
// What the tables read of a mesh's levels, and their index counts.
std::pair<std::uint64_t, std::uint64_t> mesh_inputs(const GpuMesh& mesh) noexcept {
    std::uint64_t levels = cull_mix(cull_mix(mesh.lods.size(), mesh.layout), mesh.partial != nullptr ? 1u : 0u), indices = 0;
    for (std::uint32_t l = 0; l < mesh.lods.size(); ++l) {
        levels = cull_mix(cull_mix(levels, mesh.level_number(l)), fbits(mesh.lods[l].screen_fraction));
        indices = cull_mix(indices, mesh.lods[l].index_count);
    }
    return {levels, indices};
}
// The changed keys taken out of a draw order and those that are `listed` put in at their places; the work follows the changed ones.
template <class Listed, class Less>
void reorder(std::vector<std::uint32_t>& order, std::vector<std::uint32_t>& changes, std::size_t keys, const Listed& listed, const Less& less) {
    std::vector<std::uint8_t> changed(keys, 0);
    for (const std::uint32_t k : changes) if (k < keys) changed[k] = 1;
    changes.clear();
    std::erase_if(order, [&](std::uint32_t k) { return changed[k] != 0; });
    std::vector<std::uint32_t> fresh, merged;
    for (std::uint32_t k = 0; k < keys; ++k) if (changed[k] != 0 && listed(k)) fresh.push_back(k);
    std::sort(fresh.begin(), fresh.end(), less);
    merged.reserve(order.size() + fresh.size());
    auto at = order.begin();
    for (const std::uint32_t k : fresh) {
        const auto to = std::lower_bound(at, order.end(), k, less);
        merged.insert(merged.end(), at, to);
        merged.push_back(k);
        at = to;
    }
    merged.insert(merged.end(), at, order.end());
    order.swap(merged);
}
}  // namespace

namespace {
constinit std::atomic<std::uint64_t> g_list_bytes{0};
JAGE_MEMORY_POOL("renderer-lists", "renderer", "the extracted instances, the store and the cull tables on the processor, counted while a recording runs and for a memory report", core::MemoryKind::Heap,
                 []() noexcept -> std::uint64_t { return g_list_bytes.load(std::memory_order_relaxed); });
}  // namespace

core::MemoryShare Renderer::lists_share() noexcept { return core::MemoryShare(g_list_bytes); }

// Lists keep store slots, so moving a chunk in the extracted array only changes its first row.
void Renderer::CullState::Users::erase(std::uint32_t slot) {
    if (slot >= links.size() || links[slot].at == kNone) return;
    Link& link = links[slot];
    auto it = lists.find(link.key);
    auto& users = it->second;
    users[link.at] = users.back();
    links[users.back()].at = link.at;
    users.pop_back();
    link.at = kNone;
    if (users.empty()) lists.erase(it);
}

void Renderer::CullState::Users::put(std::uint32_t slot, std::uint64_t key) {
    if (slot >= links.size()) links.resize(static_cast<std::size_t>(slot) + 1);
    if (links[slot].at != kNone && links[slot].key == key) return;
    erase(slot);
    auto& users = lists[key];
    links[slot] = {key, static_cast<std::uint32_t>(users.size())};
    users.push_back(slot);
}

std::span<const std::uint32_t> Renderer::CullState::Users::get(std::uint64_t key) const {
    const auto it = lists.find(key);
    if (it == lists.end()) return {};
    return it->second;
}

std::uint64_t Renderer::CullState::Users::bytes() const noexcept {
    std::uint64_t total = core::held_bytes(links);
    for (const auto& entry : lists) total += sizeof(entry) + core::held_bytes(entry.second);
    return total;
}

void Renderer::CullState::forget_users(std::uint32_t slot) {
    mesh_users.erase(slot);
    material_users.erase(slot);
    record_users.erase(slot);
    impostor_users.erase(slot);
    group_users.erase(slot);
}

std::uint64_t Renderer::CullState::list_bytes() const noexcept {
    const auto sum = [](const auto&... lists) { return (std::uint64_t{0} + ... + core::held_bytes(lists)); };
    std::uint64_t bytes = sum(records, sources, written, upload, tables, slot_kind, slot_member, parts, part_owner, cpu_slots, camera_places, shadow_order, camera.owners, camera.word_key, camera.regions, shadow.owners,
                              shadow.word_key, shadow.regions, groups, group_rows, range_groups, range_cells, range_free_slots, slot_cell, decide, slot_out, group_words, group_info, group_casters, group_cell_slots.words, group_marks.words, seat_marks.words, missing_key, unions, frame, bits, alone_bits, camera_fades, shadow_fades, counted, kinds, gpu_buckets, gpu_order, shadow_changes, camera_changes, free_kinds, free_camera, free_shadow, shadow_key_kinds,
                              picks, pick_changes, movers.words, reach_marks.words, shadow_movers, caster_marks.words, pick_marks.words, pick_framed.words, material_seen, addresses, cloth_rows, skin_rows, skin_slots.words, skin_before.words);
    bytes += sum(decisions.chunks, decisions.previous, decisions.chunk_of, decisions.work, decisions.bits);
    for (const auto& ch : decisions.chunks) bytes += sum(ch.histogram, ch.positions);
    bytes += sum(camera.changed, shadow.changed, sort_groups, sort_users, free_sort_groups);
    for (const auto& slots : table_free) bytes += sum(slots);
    for (const auto* segment : {&camera, &shadow}) {
        for (const auto& region : segment->regions) bytes += sum(region.free1, region.free2);
        bytes += segment->gaps.size() * sizeof(*segment->gaps.begin()) + segment->sizes.size() * sizeof(*segment->sizes.begin());
    }
    bytes += mesh_users.bytes() + material_users.bytes() + record_users.bytes() + impostor_users.bytes() + group_users.bytes() + shader_materials.bytes() + kind_materials.bytes() + kind_impostors.bytes();
    for (const CullKind& k : kinds) bytes += sum(k.camera, k.shadow, k.impostor, k.camera_mult, k.shadow_mult, k.camera_outline, k.members);
    for (const auto& [key, camera_lights] : camera_lamps) {
        const auto& o = camera_lights.observer;
        bytes += camera_lights.casters.list_bytes() + sum(o.picks, o.pick_changes, o.caster_marks.words, o.pick_marks.words, o.pick_framed.words, camera_lights.outside.words);
        for (const auto& block : o.pick_words) bytes += sum(block);
    }
    for (const SyncChunk& s : sync) bytes += sum(s.missed, s.rebound, s.rematerial, s.changed, s.foreign_local, s.sources);
    return bytes;
}

void Renderer::count_memory() noexcept {
    lists_held_.set(extractor_.cache_bytes() + core::held_bytes(extracted_) + core::held_bytes(buckets_) + core::held_bytes(store_) + core::held_bytes(store_entity_) + core::held_bytes(store_box_) + core::held_bytes(store_material_) +
                    core::held_bytes(store_graph_override_) + core::held_bytes(store_free_) + core::held_bytes(extractor_.ambient) + core::held_bytes(probe_upload_) + (cull_ ? cull_->list_bytes() : 0) +
                    (local_shadow_cache_ ? local_shadow_cache_->list_bytes() : 0));
}

// ---- the tables' storage: blocks by size, positions in the keys' regions, the CPU closure

void Renderer::CullState::touch(std::uint32_t slot) {
    if (upload.size() <= slot / 64) upload.resize(slot / 64 + 1, 0);
    upload[slot / 64] |= 1ull << (slot % 64);
    pick_marks.set(slot);
    decisions.touch(slot);
}

std::uint32_t Renderer::CullState::table_alloc(std::uint32_t n) {
    if (table_free.size() <= n) table_free.resize(n + 1);
    std::vector<std::uint32_t>& f = table_free[n];
    if (!f.empty()) { const std::uint32_t at = f.back(); f.pop_back(); table_waste -= n; return at; }
    const std::uint32_t at = static_cast<std::uint32_t>(tables.size());
    tables.resize(tables.size() + n, kNone);
    return at;
}

void Renderer::CullState::table_release(std::uint32_t at, std::uint32_t n) {
    if (at == kNone || n == 0) return;
    if (at + n == tables.size()) { tables.resize(at); return; }
    if (table_free.size() <= n) table_free.resize(n + 1);
    table_free[n].push_back(at);
    table_waste += n;
}

std::uint32_t Renderer::CullState::position(bool on_camera, std::uint32_t key, std::uint32_t mult) {
    CullSegment& sg = on_camera ? camera : shadow;
    CullRegion& g = sg.regions[key];
    if (g.incoming != 0) {
        const auto free = static_cast<std::uint32_t>(g.free1.size() + g.free2.size() * 2);
        if (g.high - free + g.incoming > g.words * 32) grow(on_camera, key, g.incoming - free);
        g.incoming = 0;
    }
    if (mult == 1 && !g.free1.empty()) { const std::uint32_t p = g.free1.back(); g.free1.pop_back(); return g.start * 32 + p; }
    if (!g.free2.empty()) {
        const std::uint32_t p = g.free2.back();
        g.free2.pop_back();
        if (mult == 1) g.free1.push_back(p + 1);
        return g.start * 32 + p;
    }
    if (g.high + mult > g.words * 32) grow(on_camera, key, mult);
    const std::uint32_t p = g.high;
    g.high += mult;
    lists_dirty = true;
    return g.start * 32 + p;
}

void Renderer::CullState::release_position(bool on_camera, std::uint32_t key, std::uint32_t pos, std::uint32_t mult) {
    CullSegment& sg = on_camera ? camera : shadow;
    CullRegion& g = sg.regions[key];
    for (std::uint32_t u = 0; u < mult; ++u) sg.owners[pos + u] = kFreeOwner;
    dirty[on_camera ? kRCamOwners : kRShOwners].mark(pos, mult);
    if (g.members == 1) {
        shorten(on_camera, g, 0);
        g.high = 0;
        g.free1 = std::vector<std::uint32_t>{};
        g.free2 = std::vector<std::uint32_t>{};
        g.box = kEmptyBox;
        g.layers = 0;
        return;
    }
    if (pos + mult == g.start * 32 + g.high) { g.high -= mult; lists_dirty = true; }
    else (mult == 1 ? g.free1 : g.free2).push_back(pos - g.start * 32);
    if (g.words > 1 && g.high - g.free1.size() - g.free2.size() * 2 <= g.words * 8) sg.check(key);
}

std::uint32_t CullSegment::take(std::uint32_t n) {
    if (const auto it = sizes.lower_bound({n, 0}); it != sizes.end()) {
        const auto [length, first] = *it;
        sizes.erase(it);
        gaps.erase(first);
        if (length > n) { gaps.emplace(first + n, length - n); sizes.emplace(length - n, first + n); }
        holes -= n;
        return first;
    }
    const std::uint32_t first = words;
    words += n;
    owners.resize(static_cast<std::size_t>(words) * 32, kFreeOwner);
    word_key.resize(words, kNone);
    return first;
}

void CullSegment::give(std::uint32_t first, std::uint32_t n) {
    if (n == 0) return;
    holes += n;
    auto next = gaps.lower_bound(first);
    if (next != gaps.end() && next->first == first + n) {
        sizes.erase({next->second, next->first});
        n += next->second;
        next = gaps.erase(next);
    }
    if (next != gaps.begin()) if (const auto before = std::prev(next); before->first + before->second == first) {
        sizes.erase({before->second, before->first});
        first = before->first;
        n += before->second;
        gaps.erase(before);
    }
    if (first + n != words) { gaps.emplace(first, n); sizes.emplace(n, first); return; }
    holes -= n;
    words = first;
    owners.resize(static_cast<std::size_t>(words) * 32);
    word_key.resize(words);
}

void Renderer::CullState::shorten(bool on_camera, CullRegion& g, std::uint32_t words) {
    if (words >= g.words) return;
    CullSegment& sg = on_camera ? camera : shadow;
    const auto first = g.start + words, count = g.words - words;
    std::fill_n(sg.word_key.data() + first, count, kNone);
    dirty[on_camera ? kRCamWords : kRShWords].mark(first, count);
    sg.give(first, count);
    g.words = words;
    if (words == 0) g.start = 0;
    lists_dirty = true;
}

void Renderer::CullState::move_owner(bool on_camera, std::uint32_t key, std::uint32_t slot, std::uint32_t pos) {
    const CullKind& kind = kinds[slot_kind[slot]];
    const auto& keys = on_camera ? kind.camera : kind.shadow;
    const auto table = on_camera ? records[slot].camera_table : records[slot].shadow_table;
    for (std::size_t j = 0; j < keys.size(); ++j) {
        if (keys[j] != key) continue;
        auto& word = tables[table + j];
        if ((word & cull::kPosIndex) == pos) return;
        word = (word & ~cull::kPosIndex) | pos;
    }
    dirty[kRTables].mark(table, keys.size());
    ++moved;
}

// A key outgrew its region: it moves to free words at twice the size, its members' tables follow, the old words become a hole.
void Renderer::CullState::grow(bool on_camera, std::uint32_t key, std::uint32_t need) {
    CullSegment& sg = on_camera ? camera : shadow;
    CullRegion& g = sg.regions[key];
    const std::uint32_t old_start = g.start, old_words = g.words;
    const std::uint32_t words = std::max({1u, old_words * 2, (g.high + need + 31) / 32});
    const std::uint32_t start = sg.take(words);
    for (std::uint32_t w = start; w < start + words; ++w) sg.word_key[w] = key;
    for (std::uint32_t i = 0; i < g.high; ++i) { sg.owners[start * 32 + i] = sg.owners[old_start * 32 + i]; sg.owners[old_start * 32 + i] = kFreeOwner; }
    for (std::uint32_t w = old_start; w < old_start + old_words; ++w) sg.word_key[w] = kNone;
    g.start = start;
    g.words = words;
    const Region owners = on_camera ? kRCamOwners : kRShOwners, word_keys = on_camera ? kRCamWords : kRShWords;
    dirty[owners].mark(static_cast<std::size_t>(start) * 32, static_cast<std::size_t>(words) * 32);
    dirty[owners].mark(static_cast<std::size_t>(old_start) * 32, static_cast<std::size_t>(old_words) * 32);
    dirty[word_keys].mark(start, words);
    dirty[word_keys].mark(old_start, old_words);
    std::uint32_t last = kNone;
    for (std::uint32_t i = 0; i < g.high; ++i) {
        const std::uint32_t s = sg.owners[start * 32 + i] & kVisibleIndex;
        if (s == kFreeOwner || s == last || s >= slot_kind.size() || slot_kind[s] == kNone) continue;
        last = s;
        move_owner(on_camera, key, s, start * 32 + i);
    }
    sg.give(old_start, old_words);
    lists_dirty = true;
}

// Only a key that reused positions, changed extraction order or fell below a quarter full can need packing.
template <class Row>
void Renderer::CullState::order_positions(Row& row_of) {
    if (camera.changed.empty() && shadow.changed.empty()) return;
    const core::ScopedZone zone("cull-position-order", "renderer");
    std::vector<std::pair<std::uint32_t, std::uint32_t>> order;
    for (const bool on_camera : {true, false}) {
        CullSegment& sg = on_camera ? camera : shadow;
        for (const auto key : sg.changed) {
            CullRegion& g = sg.regions[key];
            if (!std::exchange(g.queued, false) || g.high == 0) continue;
            const auto first = g.start * 32;
            order.clear();
            for (std::uint32_t i = 0; i < g.high; ++i) {
                const auto owner = sg.owners[first + i];
                if (owner != kFreeOwner) order.emplace_back(row_of(owner & kVisibleIndex), owner);
            }
            const auto live = static_cast<std::uint32_t>(order.size());
            const bool shrink = g.words > 1 && live <= g.words * 8;
            if (!std::is_sorted(order.begin(), order.end())) std::sort(order.begin(), order.end());
            else if (!shrink) continue;
            for (std::uint32_t i = 0; i < live; ++i) {
                const auto owner = order[i].second;
                if (sg.owners[first + i] != owner) {
                    sg.owners[first + i] = owner;
                    dirty[on_camera ? kRCamOwners : kRShOwners].mark(first + i, 1);
                }
                if (i == 0 || order[i - 1].second != owner) move_owner(on_camera, key, owner & kVisibleIndex, first + i);
            }
            std::fill(sg.owners.data() + first + live, sg.owners.data() + first + g.high, kFreeOwner);
            dirty[on_camera ? kRCamOwners : kRShOwners].mark(first + live, g.high - live);
            lists_dirty = lists_dirty || live != g.high;
            g.high = live;
            g.free1.clear();
            g.free2.clear();
            if (shrink) {
                shorten(on_camera, g, (live + 31) / 32);
                g.free1 = std::vector<std::uint32_t>{};
                g.free2 = std::vector<std::uint32_t>{};
            }
        }
        sg.changed.clear();
    }
}

// ---- what leaves the tables with a mesh

void Renderer::CullState::drop_key(bool on_camera, std::uint32_t key) {
    CullSegment& sg = on_camera ? camera : shadow;
    CullRegion& g = sg.regions[key];
    shorten(on_camera, g, 0);
    g = CullRegion{};
    lists_dirty = true;
    if (std::vector<KeyRange>& ranges = on_camera ? camera_ranges : shadow_ranges; key < ranges.size()) ranges[key] = KeyRange{};
    if (!on_camera) {
        shadow_ids.erase(shadow_keys[key]);
        shadow_keys[key] = CullShadowKey{};
        shadow_clip_static[key] = 0;
        shadow_flags[key] = 0;
        free_shadow.push_back(key);
        shadow_changes.push_back(key);
        return;
    }
    camera_ids.erase(camera_keys[key]);
    camera_keys[key] = CullCameraKey{};
    camera_cpu[key] = camera_fading[key] = 0;
    camera_flags[key] = 0;
    for (auto& [id, eye] : cameras) if (key < eye.sizes.found.size()) eye.sizes.found[key] = {};
    free_camera.push_back(key);
    camera_changes.push_back(key);
}

void Renderer::CullState::drop_kind(std::uint32_t id) {
    CullKind& kind = kinds[id];
    for (const auto& m : kind.camera_mult) {
        std::erase(camera_key_kinds[m.first], id);
        if (camera_key_kinds[m.first].empty()) drop_key(true, m.first);
    }
    for (const auto& m : kind.shadow_mult) if (--shadow_key_kinds[m.first] == 0) drop_key(false, m.first);
    if (const auto group = kind.key.sort_group; group != 0 && --sort_users[group] == 0) {
        sort_group_ids.erase(sort_groups[group]);
        free_sort_groups.push_back(group);
    }
    kind_ids.erase(kind.key);
    kind_materials.erase(id);
    kind_impostors.erase(id);
    if (kind.idle != 0) idle_kinds.erase(kind.idle);
    if (const auto it = meshes.find(kind.key.mesh); it != meshes.end()) std::erase(it->second.kinds, id);
    if (const auto it = meshes.find(kind.key.level_source); it != meshes.end()) std::erase(it->second.followers, id);
    kind = CullKind{};
    free_kinds.push_back(id);
}

void Renderer::CullState::drop_material(std::uint32_t material) {
    for (const Users* named : {&kind_materials, &kind_impostors}) {
        const std::span<const std::uint32_t> of = named->get(material);
        const std::vector<std::uint32_t> own(of.begin(), of.end());
        for (const std::uint32_t kind : own) drop_kind(kind);
    }
}

// Kinds nobody draws any more go, the longest empty first, once there are more of them than of the others: at most two for each kind the frame made.
void Renderer::CullState::trim_kinds() {
    const std::size_t most = std::max(kIdleKinds, kinds.size() - free_kinds.size() - idle_kinds.size());
    for (std::uint32_t n = kinds_made * 2; n != 0 && idle_kinds.size() > most; --n) drop_kind(idle_kinds.begin()->second);
}

void Renderer::CullState::sort_material(std::uint32_t material, bool casts) {
    for (const Users* named : {&kind_materials, &kind_impostors}) {
        for (const std::uint32_t kind : named->get(material)) {
            for (const auto& m : kinds[kind].camera_mult) camera_changes.push_back(m.first);
            if (casts) for (const auto& m : kinds[kind].shadow_mult) shadow_changes.push_back(m.first);
        }
    }
}

void Renderer::CullState::drop_mesh(std::uint32_t mesh) {
    const auto it = meshes.find(mesh);
    if (it == meshes.end()) return;
    const std::vector<std::uint32_t> own = std::move(it->second.kinds), followers = std::move(it->second.followers);
    table_release(it->second.table, tables[it->second.table] + 1);
    partial_meshes -= it->second.partial ? 1u : 0u;
    meshes.erase(it);
    for (const std::uint32_t kind : own) drop_kind(kind);
    for (const std::uint32_t kind : followers) drop_kind(kind);
}

// A kind whose camera keys go to the CPU on the GPU path takes the kinds of those keys and of its renderers' parts along.
void Renderer::CullState::make_cpu(std::uint32_t first) {
    std::vector<std::uint32_t> queue;
    const auto enqueue = [&](std::uint32_t kind) {
        if (kind == kNone || kinds[kind].cpu || kinds[kind].members.empty()) return;
        kinds[kind].cpu = true;
        queue.push_back(kind);
    };
    const auto add_part = [&](std::uint32_t slot) {
        const std::uint32_t p0 = part_owner[slot];
        if (parts[p0].cpu++ != 0) return;
        for (std::uint32_t s = parts[p0].head; s != kNone; s = parts[s].next) {
            ++part_visits;
            enqueue(slot_kind[s]);
        }
    };
    const std::uint32_t first_kind = slot_kind[first];
    if (kinds[first_kind].cpu) add_part(first);
    else enqueue(first_kind);
    while (!queue.empty()) {
        const std::uint32_t k = queue.back();
        queue.pop_back();
        cpu_dirty = true;
        for (const auto& m : kinds[k].camera_mult) {
            if (camera_cpu[m.first] != 0) continue;
            camera_cpu[m.first] = 1;
            camera_changes.push_back(m.first);
            for (const std::uint32_t other : camera_key_kinds[m.first]) enqueue(other);
        }
        for (const std::uint32_t slot : kinds[k].members) {
            if ((records[slot].flags & (cull::kCamera | cull::kCpuList)) == cull::kCamera) { records[slot].flags |= cull::kCpuList; touch(slot); }
            add_part(slot);
        }
    }
}

void Renderer::CullState::animate_remove(std::uint32_t slot) {
    const std::uint32_t a = records[slot].animate;
    if (a == kNone || a >= animate_slots.size()) return;
    const std::uint32_t last = animate_slots.back();
    animate_slots[a] = last;
    records[last].animate = a;
    touch(last);
    animate_slots.pop_back();
    records[slot].animate = kNone;
}

// ---- the frame's sources, records and tables

void Renderer::cull_source(const ExtractedInstance& e, std::uint32_t mesh, std::uint32_t part0, const RenderSettings& settings, CullSource& s) const {
    s = CullSource{};
    s.kind = kSrcLive;
    s.mesh = mesh != 0 && meshes_->mesh(mesh) != nullptr ? mesh : 0u;
    s.material = e.material;
    s.impostor = impostor_of(e, settings);
    s.part0 = part0;
    const bool decal = is_decal_mesh(e), drawn = s.mesh != 0 && !decal;
    const GpuMaterial* rec = materials_->record(e.group_impostor ? s.impostor : e.material);
    const bool shades = casts_in_lights(e), covers = covers_from_above(e) && (rec == nullptr || (rec->flags & kParticle) == 0);
    if (drawn && e.shadow_casting_mode != ShadowCastingMode::ShadowsOnly && e.weather_cover != WeatherCover::Only) s.kind |= kSrcCamera;
    if (drawn && (shades || (covers && e.weather_cover != WeatherCover::Auto))) s.kind |= kSrcCasts | (covers ? 0u : kSrcNoCover) | (shades ? 0u : kSrcCoverOnly);
    if (e.has_bounds) s.kind |= kSrcBounds;
    if (e.drawn) s.kind |= kSrcDrawn;
    if (e.hlod_proxy) s.kind |= kSrcProxy;
    if (e.lod_fade_animate) s.kind |= kSrcAnimate;
    if (e.part == 0 || e.group_impostor) s.kind |= kSrcPartZero;
    if (e.skinned) s.kind |= kSrcSkinned;
    if (mat4_det3x3(e.world) < 0.0f) s.kind |= kSrcFlipped;
    s.cell = e.hlod_cell >= 0 ? static_cast<std::uint32_t>(e.hlod_cell) : kNone;
    if (e.lod_group != 0) {
        const auto it = cull_->group_index.find(e.lod_group);
        s.group = it != cull_->group_index.end() ? it->second : kNone;
        const auto failed = [&](std::uint64_t id) {
            const auto entry = await_.find(id);
            return entry != await_.end() && entry->second.state != Await::Awaited;
        };
        if (s.mesh == 0) {
            const auto sub = run_time_parts_.find(e.mesh_key);
            const auto [owner, primitive] = sub == run_time_parts_.end() ? std::pair{e.renderer_mesh, e.primitive} : sub->second;
            const auto runtime = runtime_meshes_.find(owner);
            if (e.renderer_mesh == 0 || failed(e.renderer_mesh) || failed(e.mesh_key) ||
                (runtime != runtime_meshes_.end() && runtime->second.mesh.indices(primitive).empty())) s.kind |= kSrcNoPart;
        }
        if (e.material_key != 0 && !e.group_impostor) {
            const auto binding = material_binding_.find(e.material_key);
            if ((binding == material_binding_.end() || materials_->record(binding->second) == nullptr) && !failed(e.material_key)) s.kind |= kSrcMissingMaterial;
        }
    }
    s.group_level = e.lod_level;
    s.layers = e.layers;
    s.user = e.user_value & 0x80000000u;
    s.lod_bias = e.lod_bias;
    s.fade_width = e.lod_fade_width;
    s.impostor_fraction = e.impostor_fraction;
    s.sort_layer = e.sorting_layer;
    s.sort_order = e.order_in_layer;
    s.sort_group = e.sorting_group != 0 && e.sorting_group <= extractor_.sorting_groups.size() ? extractor_.sorting_groups[e.sorting_group - 1].entity : 0;
    if (rec != nullptr) s.sway = wind_sway_reach(*rec);
    s.entity = e.entity.id();
    s.part = e.part;
    s.primitive = e.primitive;
    s.lod_group = e.lod_group;
    if (e.graph_override != 0) s.override_block = e.override_block;
}

static bool uncertain_room(const cull::Record& r) {
    return (r.flags & cull::kLive) != 0 && ((r.flags & cull::kSunUnknown) != 0 || r.room == cull::kRoomNone || r.room == cull::kRoomOutside);
}

void Renderer::cull_record(std::uint32_t slot) {
    CullState& c = *cull_;
    cull::Record& r = c.records[slot];
    const CullSource& s = c.sources[slot];
    const std::uint32_t kept = r.flags & (cull::kCamera | cull::kCpuList | cull::kCaster | cull::kImpostor | cull::kPickable | cull::kAnimate | cull::kMoving);
    if (uncertain_room(r)) --c.uncertain_rooms;
    const cull::Record tables = r;
    r = cull::Record{};
    r.part0 = r.group = r.cell = r.camera_table = r.shadow_table = r.animate = kNone;
    r.room = cull::kRoomNone;
    r.lod = tables.lod;
    r.camera_table = tables.camera_table;
    r.shadow_table = tables.shadow_table;
    r.animate = tables.animate;
    r.levels = tables.levels;
    r.flags = kept;
    ++c.records_made;
    c.touch(slot);
    c.caster_marks.set(slot);
    c.reach_marks.set(slot);
    c.movers.put(slot, (s.kind & (kSrcLive | kSrcCasts)) == (kSrcLive | kSrcCasts) && ((kept & cull::kMoving) != 0 || (s.kind & kSrcDrawn) != 0));
    if ((s.kind & kSrcLive) == 0 || slot >= store_.size()) {
        if (tables.group != kNone) c.reseat(slot, tables.group, kNone);
        return;
    }
    const GpuInstance& gi = store_[slot];
    Mat4 world;
    std::memcpy(world.m, gi.world, 64);
    const GpuMesh* mesh = s.mesh != 0 ? meshes_->mesh(s.mesh) : nullptr;
    if (mesh != nullptr) {
        if (mesh->partial) r.flags |= cull::kResidentOnly;
        else if (s.lod_group != 0 && !c.partial_groups.empty()) {
            const auto group = c.partial_groups.find(s.lod_group);
            if (group != c.partial_groups.end() && !group->second.whole) r.flags |= cull::kResidentOnly;
        }
        const schema::Vec3 centre = world.transform_point(mesh->bounds_center);
        r.centre[0] = centre.x; r.centre[1] = centre.y; r.centre[2] = centre.z;
        r.radius = mesh->bounds_radius * max_scale(world);
        const float reach = r.radius * static_cast<float>(core::detmath::pow(2.0, static_cast<double>(s.lod_bias)));
        r.reach2 = reach * reach;
        r.radius += s.sway;
    }
    for (int k = 0; k < 3; ++k) { r.lo[k] = gi.bounds_min[k] - s.sway; r.hi[k] = gi.bounds_max[k] + s.sway; }
    r.flags |= cull::kLive;
    if (s.lod_bias > 0) r.flags |= cull::kKeepLevel;
    if ((s.kind & kSrcBounds) == 0 && !(mesh && mesh->partial)) r.flags |= cull::kSphere;
    if ((s.kind & kSrcBounds) != 0 || mesh != nullptr) r.flags |= cull::kBox;
    if ((s.kind & kSrcProxy) != 0) r.flags |= cull::kProxy;
    if ((s.kind & kSrcDrawn) != 0) r.flags |= cull::kDrawn;
    if ((s.kind & kSrcPartZero) != 0) r.flags |= cull::kPartZero;
    if ((s.kind & kSrcNoCover) != 0) r.flags |= cull::kNoCover;
    if ((s.kind & kSrcCoverOnly) != 0) r.flags |= cull::kCoverOnly;
    if (!mesh || (gi.flags & kInstanceNoReceiveShadows) != 0) r.flags |= cull::kSunUnknown;
    if (const GpuMaterial* rec = materials_->record(s.material)) {
        if ((rec->flags & kReceiveShadowsOff) != 0) r.flags |= cull::kSunUnknown;
        if ((rec->flags & kAlphaClip) != 0 || (rec->flags & kTerrainHoles) != 0 || ((rec->flags & kUserValueFade) != 0 && s.user != 0)) r.flags |= cull::kClipStatic;
    } else r.flags |= cull::kSunUnknown;
    r.layers = s.layers;
    r.fade_width = s.fade_width;
    r.impostor_fraction = s.impostor_fraction;
    r.part0 = s.part0;
    r.group = s.group;
    r.group_level = static_cast<std::uint16_t>(std::min<std::uint32_t>(s.group_level, 0xFFFFu));
    r.cell = s.cell;
    r.room = portal_room(r.lo, r.hi);
    if (uncertain_room(r)) ++c.uncertain_rooms;
    // A vacant slot already belongs to the list outside the groups.
    if (r.group != tables.group || (r.group != kNone && r.group_level != tables.group_level)) c.reseat(slot, tables.group, r.group);
    if (r.cell != tables.cell || r.layers != tables.layers || ((r.flags ^ tables.flags) & cull::kCoverOnly) != 0) c.mark_group(r.group);
    const std::size_t chunk = slot / kCullChunk;
    if (chunk < c.union_dirty.size()) c.union_dirty[chunk] = 1;
    // its keys' boxes take the new box in; the old one stays until the box is made again
    if (slot < c.slot_kind.size() && c.slot_kind[slot] != kNone) {
        const CullKind& kind = c.kinds[c.slot_kind[slot]];
        for (const auto& m : kind.camera_mult) { CullRegion& g = c.camera.regions[m.first]; grow(g, r); g.loose = true; }
        for (const auto& m : kind.shadow_mult) { CullRegion& g = c.shadow.regions[m.first]; grow(g, r); g.loose = true; }
    }
}

std::uint32_t Renderer::cull_lod_table(std::uint32_t mesh_id) {
    CullState& c = *cull_;
    const auto it = c.meshes.find(mesh_id);
    if (it != c.meshes.end()) return it->second.table;
    const GpuMesh& mesh = *meshes_->mesh(mesh_id);
    meshes_->watch(mesh_id);
    const std::uint32_t at = c.table_alloc(static_cast<std::uint32_t>(mesh.lods.size()) + 1);
    c.tables[at] = static_cast<std::uint32_t>(mesh.lods.size());
    for (std::size_t l = 0; l < mesh.lods.size(); ++l) c.tables[at + 1 + l] = fbits(mesh.lods[l].screen_fraction);
    c.dirty[CullState::kRTables].mark(at, mesh.lods.size() + 1);
    const auto [levels, indices] = mesh_inputs(mesh);
    c.partial_meshes += mesh.partial != nullptr ? 1u : 0u;
    c.meshes.emplace(mesh_id, CullState::Mesh{at, mesh.partial != nullptr, levels, indices, {}, {}});
    return at;
}

// A slot's kind: its keys per LOD level and variant, made with their regions the first time a mesh, material and pick depth meet.
std::uint32_t Renderer::cull_kind(std::uint32_t slot, const RenderSettings& settings) {
    CullState& c = *cull_;
    const std::uint32_t slots = static_cast<std::uint32_t>(c.sources.size());
    const CullSource& s = c.sources[slot];
    if ((s.kind & kSrcLive) == 0 || s.mesh == 0) return kNone;
    const GpuMesh* mesh = meshes_->mesh(s.mesh);
    if (mesh == nullptr) return kNone;
    const std::uint32_t own = static_cast<std::uint32_t>(mesh->lods.size());
    const CullSource& s0 = s.part0 < slots ? c.sources[s.part0] : s;
    const GpuMesh* mesh0 = (s0.kind & (kSrcLive | kSrcPartZero)) == (kSrcLive | kSrcPartZero) && s0.mesh != 0 ? meshes_->mesh(s0.mesh) : nullptr;
    const std::uint32_t picked = mesh0 != nullptr ? static_cast<std::uint32_t>(mesh0->lods.size()) + (s0.impostor != kNone && s0.impostor_fraction > 0 && !mesh0->lods.empty() ? 1u : 0u) : 1u;
    const std::uint32_t levels = std::min(std::max({picked, own, 1u}), cull::kMaxLevels + 1);
    const GpuMaterial* rec = materials_->record(s.material);
    const std::uint32_t program = material_program(materials_->shader_of(s.material));
    const bool casts = rec != nullptr && material_casts_shadows(program, *rec);
    // a drawn renderer whose forward pipeline is refused casts nothing; a ShadowsOnly one has no camera bucket to refuse
    const bool refused = (s.kind & kSrcCamera) != 0 && caster_refused(CasterId{s.material, mesh->layout, effective_bucket_flipped(s.material, (s.kind & kSrcFlipped) != 0, false)});
    const bool shadows = settings.shadows && (s.kind & kSrcCasts) != 0 && casts && !refused;
    // a transparent material's keys split by sorting layer, order and group; opaque ones and sprites (each its own unit) keep one key
    const auto grouped = [&](std::uint32_t material) {
        const std::uint32_t program = material_program(materials_->shader_of(material));
        return materials_->transparent(material) && program != kSpriteProgram && program != kSpriteMaskProgram;
    };
    const auto next_id = [](const std::vector<std::uint32_t>& free, std::size_t count) { return free.empty() ? static_cast<std::uint32_t>(count) : free.back(); };
    // interned only for a material that splits by it, so a sprite whose order animates mints no group
    std::uint32_t sort_group = kNone;
    const auto group_of = [&](std::uint32_t material) {
        if (!grouped(material) || (s.sort_layer == 0 && s.sort_order == 0 && s.sort_group == 0)) return 0u;
        if (sort_group == kNone) {
            const CullSortGroup g{s.sort_layer, s.sort_order, s.sort_group};
            const auto [git, made] = c.sort_group_ids.try_emplace(g, next_id(c.free_sort_groups, c.sort_groups.size()));
            if (made) {
                if (git->second == c.sort_groups.size()) { c.sort_groups.push_back(g); c.sort_users.push_back(0); }
                else { c.sort_groups[git->second] = g; c.free_sort_groups.pop_back(); }
            }
            sort_group = git->second;
        }
        return sort_group;
    };
    std::uint32_t kind_group = group_of(s.material);
    if (kind_group == 0 && s.impostor != kNone && levels > own) kind_group = group_of(s.impostor);
    const std::uint32_t first = slot / store_window_slots_ * store_window_slots_;
    const bool remap = mesh0 && mesh0 != mesh && (mesh0->partial || mesh->partial);
    const CullKindKey kk{s.mesh, s.material, s.impostor, levels, (s.kind & (kSrcCamera | kSrcFlipped)) | (shadows ? kSrcCasts : 0u), kind_group, first, remap ? s0.mesh : 0u};
    const auto [kit, fresh] = c.kind_ids.try_emplace(kk, next_id(c.free_kinds, c.kinds.size()));
    if (!fresh) return kit->second;
    if (kind_group != 0) ++c.sort_users[kind_group];
    const std::uint32_t id = kit->second;
    if (id < c.kinds.size()) c.free_kinds.pop_back();
    else c.kinds.emplace_back();
    auto camera_key = [&](CullCameraKey k) {
        k.store_first = first;
        const auto [it, made] = c.camera_ids.try_emplace(k, next_id(c.free_camera, c.camera_keys.size()));
        if (made) {
            const std::uint32_t at = it->second;
            if (at < c.camera_keys.size()) c.free_camera.pop_back();
            else { c.camera_keys.emplace_back(); c.camera.regions.emplace_back(); c.camera_key_kinds.emplace_back(); c.camera_cpu.push_back(0); c.camera_fading.push_back(0); c.camera_flags.push_back(0); }
            c.camera_keys[at] = k;
            c.camera_cpu[at] = k.outline == 0 && materials_->transparent(k.material) ? 1 : 0;
            c.camera_fading[at] = k.fading;
            const std::uint32_t p = material_program(materials_->shader_of(k.material));
            c.camera_flags[at] = (p == kImpostorProgram ? cull::kKeyImpostor : 0u) | (p == kHlodProgram ? cull::kKeyHlod : 0u);
            c.camera_changes.push_back(at);
            c.lists_dirty = true;
            if (const GpuMesh* drawn = meshes_->mesh(k.mesh); drawn != nullptr && k.outline == 0 && k.fading == 0)
                name_in_world({k.material, drawn->layout, effective_bucket_flipped(k.material, k.flipped != 0, false)}, false);
        }
        return it->second;
    };
    auto shadow_key = [&](CullShadowKey k) {
        k.store_first = first;
        const auto [it, made] = c.shadow_ids.try_emplace(k, next_id(c.free_shadow, c.shadow_keys.size()));
        if (made) {
            const std::uint32_t at = it->second;
            if (at < c.shadow_keys.size()) c.free_shadow.pop_back();
            else { c.shadow_keys.emplace_back(); c.shadow.regions.emplace_back(); c.shadow_key_kinds.push_back(0); c.shadow_clip_static.push_back(0); c.shadow_flags.push_back(0); }
            c.shadow_keys[at] = k;
            const GpuMaterial* m = materials_->record(k.material);
            c.shadow_clip_static[at] = m != nullptr && material_static_shadow_clip(*m) ? 1 : 0;
            c.shadow_flags[at] = (k.program == kImpostorProgram ? cull::kKeyImpostor : 0u) | (k.program == kHlodProgram ? cull::kKeyHlod : 0u) | (!k.clip && (k.shared || !program_has_shadow_stages(k.program)) ? cull::kKeyDepth : 0u);
            c.shadow_changes.push_back(at);
            c.lists_dirty = true;
        }
        return it->second;
    };
    CullKind kind;
    kind.key = kk;
    kind.levels = levels;
    kind.camera.assign(static_cast<std::size_t>(levels) * 3, kNone);
    kind.shadow.assign(static_cast<std::size_t>(levels) * 2, kNone);
    kind.impostor.assign(levels, 0);
    const bool outline = rec != nullptr && (rec->flags & kOutline) != 0;
    const bool shared = shadows && mesh_shadow_program(program, *rec) != program;
    for (std::uint32_t l = 0; l < levels; ++l) {
        std::uint32_t dmesh = s.mesh, dlod = l, dmaterial = s.material;
        bool impostor = false;
        if (remap && own != 0 && l < mesh0->lods.size()) dlod = mesh->resident_slot(mesh0->level_number(l));
        else if (own != 0 && l >= own) {
            if (s.impostor != kNone) { dmesh = impostor_mesh_; dlod = 0; dmaterial = s.impostor; impostor = true; }
            else dlod = own - 1;
        }
        kind.impostor[l] = impostor ? 1 : 0;
        const bool flipped = (s.kind & kSrcFlipped) != 0 && !impostor;
        const std::uint8_t flipped_u8 = flipped ? 1u : 0u;
        if ((s.kind & kSrcCamera) != 0) {
            const std::uint32_t dprogram = program_of(materials_->shader_of(dmaterial));
            const bool fades = dprogram == 0 || dprogram == kGroundSplatProgram || dprogram == kHlodProgram || impostor;
            const std::uint32_t group = group_of(dmaterial);
            kind.camera[l * 3] = camera_key({dmaterial, dmesh, dlod, 0, 0, flipped_u8, group});
            kind.camera[l * 3 + 1] = fades ? camera_key({dmaterial, dmesh, dlod, 0, 1, flipped_u8, group}) : kind.camera[l * 3];
            if (outline && !impostor) kind.camera[l * 3 + 2] = camera_key({s.material, s.mesh, dlod, 1, 0, flipped_u8, 0});
        }
        if (shadows) {
            if (impostor) {
                const GpuMaterial* irec = materials_->record(dmaterial);
                const std::uint32_t icull = irec != nullptr ? shadow_caster_cull(kImpostorProgram, *irec) : 0u;
                kind.shadow[l * 2] = shadow_key({kImpostorProgram, icull, dmesh, dlod, dmaterial, false, false});
                kind.shadow[l * 2 + 1] = shadow_key({kImpostorProgram, icull, dmesh, dlod, dmaterial, true, false});
            } else {
                const std::uint32_t scull = shadow_caster_cull(program, *rec);
                const auto number = dlod < own ? mesh->level_number(dlod) : dlod;
                kind.shadow[l * 2] = shadow_key({program, scull, dmesh, dlod, s.material, false, flipped, shared, number});
                kind.shadow[l * 2 + 1] = shadow_key({program, scull, dmesh, dlod, s.material, true, flipped, shared, number});
            }
        }
    }
    fill_mult(kind.camera, levels, 3, 2, kind.camera_mult);
    kind.camera_outline.assign(kind.camera_mult.size(), 0);
    for (std::uint32_t l = 0; l < levels; ++l) {
        const std::uint32_t k = kind.camera[l * 3 + 2];
        if (k == kNone || std::any_of(kind.camera_mult.begin(), kind.camera_mult.end(), [&](const auto& m) { return m.first == k; })) continue;
        kind.camera_mult.emplace_back(k, 1u);
        kind.camera_outline.push_back(1);
    }
    fill_mult(kind.shadow, levels, 2, 2, kind.shadow_mult);
    for (const auto& m : kind.camera_mult) c.camera_key_kinds[m.first].push_back(id);
    for (const auto& m : kind.shadow_mult) ++c.shadow_key_kinds[m.first];
    (void)cull_lod_table(s.mesh);
    c.meshes.find(s.mesh)->second.kinds.push_back(id);
    if (remap) {
        (void)cull_lod_table(s0.mesh);
        c.meshes.find(s0.mesh)->second.followers.push_back(id);
    }
    c.kind_materials.put(id, MaterialStore::gpu_index(s.material));
    if (s.impostor != kNone) c.kind_impostors.put(id, MaterialStore::gpu_index(s.impostor));
    c.kinds[id] = std::move(kind);
    ++c.kinds_made;
    return id;
}

// A slot into the tables: its kind, its positions in its keys' regions, its position tables, the CPU closure.
void Renderer::cull_place(std::uint32_t slot, std::uint32_t k) {
    CullState& c = *cull_;
    c.decisions.previous.clear();
    cull::Record& r = c.records[slot];
    const CullSource& s = c.sources[slot];
    r.flags &= ~(cull::kCamera | cull::kCpuList | cull::kCaster | cull::kImpostor | cull::kPickable | cull::kAnimate);
    r.lod = r.camera_table = r.shadow_table = r.animate = kNone;
    r.levels = 0;
    c.touch(slot);
    if ((s.kind & kSrcLive) == 0) return;
    ++c.placed;
    const std::uint32_t slots = static_cast<std::uint32_t>(c.sources.size());
    const std::uint32_t p0 = s.part0 < slots ? s.part0 : slot;
    if (p0 != slot) c.decisions.remap = true;
    c.part_owner[slot] = p0;
    ++c.part_visits;
    auto& owner = c.parts[p0];
    auto& part = c.parts[slot];
    part.next = std::exchange(owner.head, slot);
    if (part.next != kNone) c.parts[part.next].prev = slot;
    const GpuMesh* mesh = s.mesh != 0 ? meshes_->mesh(s.mesh) : nullptr;
    if (mesh != nullptr) {
        r.lod = cull_lod_table(s.mesh);
        if ((s.kind & kSrcPartZero) != 0) {
            r.flags |= cull::kPickable;
            if (s.impostor != kNone && s.impostor_fraction > 0 && !mesh->lods.empty()) r.flags |= cull::kImpostor;
            if ((s.kind & kSrcAnimate) != 0) { r.flags |= cull::kAnimate; r.animate = static_cast<std::uint32_t>(c.animate_slots.size()); c.animate_slots.push_back(slot); }
        }
    }
    if (k == kNone) return;
    if (r.group != kNone) c.key_ranges_dirty = true;
    CullKind& kind = c.kinds[k];
    c.slot_kind[slot] = k;
    c.slot_member[slot] = static_cast<std::uint32_t>(kind.members.size());
    if (kind.idle != 0) c.idle_kinds.erase(std::exchange(kind.idle, 0));
    kind.members.push_back(slot);
    r.levels = static_cast<std::uint16_t>(kind.levels);
    std::array<std::uint32_t, 64> camera_pos{}, shadow_pos{};
    for (std::size_t m = 0; m < kind.camera_mult.size(); ++m) {
        const auto [key, mult] = kind.camera_mult[m];
        const std::uint32_t pos = c.position(true, key, mult);
        camera_pos[m] = pos;
        for (std::uint32_t u = 0; u < mult; ++u) c.camera.owners[pos + u] = slot | (kind.camera_outline[m] != 0 ? kVisibleOutline : 0u);
        c.dirty[CullState::kRCamOwners].mark(pos, mult);
        CullRegion& g = c.camera.regions[key];
        ++g.members;
        if (r.group == kNone) g.ungrouped += mult;
        else g.regrouped = true;
        grow(g, r);
    }
    for (std::size_t m = 0; m < kind.shadow_mult.size(); ++m) {
        const auto [key, mult] = kind.shadow_mult[m];
        const std::uint32_t pos = c.position(false, key, mult);
        shadow_pos[m] = pos;
        for (std::uint32_t u = 0; u < mult; ++u) c.shadow.owners[pos + u] = slot;
        c.dirty[CullState::kRShOwners].mark(pos, mult);
        CullRegion& g = c.shadow.regions[key];
        ++g.members;
        if (r.group == kNone) g.ungrouped += mult;
        else g.regrouped = true;
        grow(g, r);
    }
    auto word = [&](std::uint32_t key, const std::vector<std::pair<std::uint32_t, std::uint32_t>>& mults, const std::array<std::uint32_t, 64>& pos, bool impostor) {
        if (key == kNone) return kNone;
        const auto it = std::find_if(mults.begin(), mults.end(), [&](const auto& m) { return m.first == key; });
        if (it == mults.end()) return kNone;
        return pos[static_cast<std::size_t>(it - mults.begin())] | (it->second > 1 ? cull::kPosSecond : 0u) | (impostor ? cull::kPosImpostor : 0u);
    };
    if (!kind.camera_mult.empty()) {
        r.flags |= cull::kCamera | (kind.cpu ? cull::kCpuList : 0u);
        r.camera_table = c.table_alloc(kind.levels * 3);
        for (std::uint32_t l = 0; l < kind.levels; ++l) for (std::uint32_t v = 0; v < 3; ++v) c.tables[r.camera_table + l * 3 + v] = word(kind.camera[l * 3 + v], kind.camera_mult, camera_pos, kind.impostor[l] != 0);
        c.dirty[CullState::kRTables].mark(r.camera_table, kind.levels * 3);
        if (kind.cpu) c.cpu_dirty = true;
    }
    if (!kind.shadow_mult.empty()) {
        r.flags |= cull::kCaster;
        if (const std::size_t at = static_cast<std::size_t>(r.group) * cull::kGroupLevels + r.group_level; r.group_level < cull::kGroupLevels && at < c.group_casters.size() && (r.flags & cull::kCoverOnly) == 0) c.group_casters[at] |= r.layers;
        r.shadow_table = c.table_alloc(kind.levels * 2);
        for (std::uint32_t l = 0; l < kind.levels; ++l) for (std::uint32_t v = 0; v < 2; ++v) c.tables[r.shadow_table + l * 2 + v] = word(kind.shadow[l * 2 + v], kind.shadow_mult, shadow_pos, kind.impostor[l] != 0);
        c.dirty[CullState::kRTables].mark(r.shadow_table, kind.levels * 2);
    }
    // the CPU closure: a kind that reaches a CPU key, or a renderer with a part there
    if (kind.cpu || owner.cpu != 0 || std::any_of(kind.camera_mult.begin(), kind.camera_mult.end(), [&](const auto& m) { return c.camera_cpu[m.first] != 0; }))
        c.make_cpu(slot);
}

// A slot out of the tables: its positions and blocks freed, its kind left; the kinds stay for the next slot of the same kind.
void Renderer::cull_unplace(std::uint32_t slot) {
    CullState& c = *cull_;
    c.decisions.previous.clear();
    if (slot >= c.records.size()) return;
    cull::Record& r = c.records[slot];
    c.animate_remove(slot);
    const std::uint32_t k = c.slot_kind[slot];
    const std::uint32_t p0 = c.part_owner[slot];
    if (p0 != kNone) {
        if (p0 != slot) c.decisions.remap = true;
        c.part_owner[slot] = kNone;
        ++c.part_visits;
        auto& owner = c.parts[p0];
        auto& part = c.parts[slot];
        if (part.prev == kNone) owner.head = part.next;
        else c.parts[part.prev].next = part.next;
        if (part.next != kNone) c.parts[part.next].prev = part.prev;
        part.prev = part.next = kNone;
        if (k != kNone && c.kinds[k].cpu) --owner.cpu;
    }
    if (k != kNone) {
        if (r.group != kNone) c.key_ranges_dirty = true;
        CullKind& kind = c.kinds[k];
        for (const auto& [key, mult] : kind.camera_mult) {
            const auto at = std::find(kind.camera.begin(), kind.camera.end(), key);
            if (r.camera_table != kNone && at != kind.camera.end()) c.release_position(true, key, c.tables[r.camera_table + static_cast<std::uint32_t>(at - kind.camera.begin())] & cull::kPosIndex, mult);
            CullRegion& g = c.camera.regions[key];
            --g.members;
            if (r.group == kNone) g.ungrouped -= mult;
            else g.regrouped = true;
            g.loose = true;
        }
        for (const auto& [key, mult] : kind.shadow_mult) {
            const auto at = std::find(kind.shadow.begin(), kind.shadow.end(), key);
            if (r.shadow_table != kNone && at != kind.shadow.end()) c.release_position(false, key, c.tables[r.shadow_table + static_cast<std::uint32_t>(at - kind.shadow.begin())] & cull::kPosIndex, mult);
            CullRegion& g = c.shadow.regions[key];
            --g.members;
            if (r.group == kNone) g.ungrouped -= mult;
            else g.regrouped = true;
            g.loose = true;
        }
        if (r.shadow_table != kNone) c.table_release(r.shadow_table, kind.levels * 2);
        if (r.camera_table != kNone) c.table_release(r.camera_table, kind.levels * 3);
        const std::uint32_t at = c.slot_member[slot], last = kind.members.back();
        kind.members[at] = last;
        c.slot_member[last] = at;
        kind.members.pop_back();
        if (kind.members.empty()) c.idle_kinds.emplace(kind.idle = ++c.idle_turn, k);
        if (kind.cpu) {
            c.cpu_dirty = true;
            // it was one of the links that hold a share together: the last of its kind, or a part beside others
            c.share_loose = c.share_loose || kind.members.empty() || (p0 != kNone && c.parts[p0].head != kNone);
        }
        c.slot_kind[slot] = kNone;
    }
    if ((r.flags & cull::kCaster) != 0) c.mark_group(r.group);
    r.flags &= ~(cull::kCamera | cull::kCpuList | cull::kCaster | cull::kImpostor | cull::kPickable | cull::kAnimate);
    r.lod = r.camera_table = r.shadow_table = r.animate = kNone;
    r.levels = 0;
    c.touch(slot);
}

// The CPU's share anew: what draws a transparent key, and what shares a key or a renderer with it. It walks the kinds and keys, and the renderers of the share alone.
void Renderer::cull_share() {
    CullState& c = *cull_;
    c.share_loose = false;
    std::vector<std::uint32_t> held;
    for (std::uint32_t k = 0; k < c.kinds.size(); ++k) if (std::exchange(c.kinds[k].cpu, false)) held.push_back(k);
    for (const std::uint32_t k : held) {
        for (const std::uint32_t slot : c.kinds[k].members) c.parts[c.part_owner[slot]].cpu = 0;
    }
    const std::vector<std::uint8_t> was = c.camera_cpu;
    for (std::uint32_t k = 0; k < c.camera_keys.size(); ++k) c.camera_cpu[k] = c.camera_keys[k].mesh != 0 && c.camera_keys[k].outline == 0 && materials_->transparent(c.camera_keys[k].material) ? 1 : 0;
    const std::vector<std::uint8_t> own = c.camera_cpu;
    for (const std::uint32_t k : held) {
        const CullKind& kind = c.kinds[k];
        if (!kind.cpu && !kind.members.empty() && std::any_of(kind.camera_mult.begin(), kind.camera_mult.end(), [&](const auto& m) { return own[m.first] != 0; }))
            c.make_cpu(kind.members.front());
    }
    for (const std::uint32_t k : held) {
        if (c.kinds[k].cpu) continue;
        for (const std::uint32_t slot : c.kinds[k].members) { c.records[slot].flags &= ~static_cast<std::uint32_t>(cull::kCpuList); c.touch(slot); }
    }
    for (std::uint32_t k = 0; k < was.size(); ++k) if (was[k] != c.camera_cpu[k]) c.camera_changes.push_back(k);
    c.cpu_dirty = true;
}

// Every table made again in slot order: the keys' regions at their exact sizes, no holes, the CPU closure from scratch.
void Renderer::cull_rebuild(const RenderSettings& settings) {
    CullState& c = *cull_;
    c.decisions.remap = true;
    const core::ScopedZone reason(c.rebuild_reason, "renderer");
    const auto started = std::chrono::steady_clock::now();
    const std::uint32_t slots = static_cast<std::uint32_t>(c.sources.size());
    c.tables.clear(); c.table_free.clear(); c.table_waste = 0; c.meshes.clear();
    c.partial_meshes = 0;
    c.kinds.clear(); c.kind_ids.clear(); c.kind_materials = {}; c.kind_impostors = {}; c.free_kinds.clear(); c.free_camera.clear(); c.free_shadow.clear(); c.idle_kinds.clear();
    c.camera_keys.clear(); c.shadow_keys.clear(); c.camera_ids.clear(); c.shadow_ids.clear();
    c.sort_users.assign(1, 0); c.free_sort_groups.clear();
    c.sort_groups.assign(1, CullSortGroup{}); c.sort_group_ids.clear(); c.sort_group_ids.emplace(CullSortGroup{}, 0u);
    c.camera_key_kinds.clear(); c.shadow_key_kinds.clear(); c.camera_cpu.clear(); c.camera_fading.clear(); c.shadow_clip_static.clear(); c.camera_flags.clear(); c.shadow_flags.clear();
    c.parts.assign(slots, CullState::Parts{});
    c.part_owner.assign(slots, kNone);
    c.animate_slots.clear(); c.cpu_slots.clear();
    c.camera = CullSegment{}; c.shadow = CullSegment{};
    c.key_ranges_dirty = c.key_ranges_all = c.casters_dirty = true;
    c.slot_kind.assign(slots, kNone);
    c.slot_member.assign(slots, 0);
    // the kinds and their keys first, then each key's region at its members' count
    std::vector<std::uint32_t> kind_of(slots, kNone);
    for (std::uint32_t slot = 0; slot < slots; ++slot) kind_of[slot] = cull_kind(slot, settings);
    std::vector<std::uint32_t> camera_cap(c.camera_keys.size(), 0), shadow_cap(c.shadow_keys.size(), 0);
    for (std::uint32_t slot = 0; slot < slots; ++slot) {
        if (kind_of[slot] == kNone) continue;
        for (const auto& m : c.kinds[kind_of[slot]].camera_mult) camera_cap[m.first] += m.second;
        for (const auto& m : c.kinds[kind_of[slot]].shadow_mult) shadow_cap[m.first] += m.second;
    }
    auto lay = [](CullSegment& sg, const std::vector<std::uint32_t>& caps) {
        for (std::size_t k = 0; k < caps.size(); ++k) { sg.regions[k].start = sg.words; sg.regions[k].words = std::max(1u, (caps[k] + 31) / 32); sg.words += sg.regions[k].words; }
        sg.owners.assign(static_cast<std::size_t>(sg.words) * 32, kFreeOwner);
        sg.word_key.assign(sg.words, kNone);
        for (std::size_t k = 0; k < caps.size(); ++k) for (std::uint32_t w = 0; w < sg.regions[k].words; ++w) sg.word_key[sg.regions[k].start + w] = static_cast<std::uint32_t>(k);
    };
    lay(c.camera, camera_cap);
    lay(c.shadow, shadow_cap);
    // positions in extraction order: a key's entries list in the order the scene holds them
    std::vector<std::uint8_t> placed(slots, 0);
    for (const std::uint32_t slot : slot_of_) if (slot < slots && placed[slot] == 0) { placed[slot] = 1; cull_place(slot, kind_of[slot]); }
    for (std::uint32_t slot = 0; slot < slots; ++slot) if (placed[slot] == 0) cull_place(slot, kind_of[slot]);
    c.relayout = true;
    c.all_records = true;
    c.lists_dirty = c.order_dirty = c.gpu_buckets_dirty = c.cpu_dirty = true;
    std::fill(c.union_dirty.begin(), c.union_dirty.end(), std::uint8_t{1});
    c.rebuild = false;
    c.share_loose = false;
    ++c.rebuilds;
    c.rebuild_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
}

// The keys' list places (each key's high-water mark of positions, behind the keys before it) and their info words.
void Renderer::cull_lists_layout() {
    CullState& c = *cull_;
    if (!c.lists_dirty) return;
    auto place = [](CullSegment& sg) {
        sg.entries = 0;
        for (CullRegion& g : sg.regions) { g.list = sg.entries; sg.entries += g.high; }
    };
    place(c.camera);
    place(c.shadow);
    c.camera_words = c.camera.words;
    c.shadow_words = c.shadow.words;
    c.dirty[CullState::kRCamKeys].all = c.dirty[CullState::kRShKeys].all = true;
    c.lists_dirty = false;
}

// Loose key boxes made exact again from their members, a bounded number of positions a frame in key order.
void Renderer::cull_tighten() {
    CullState& c = *cull_;
    std::uint32_t budget = kLoosePositions;
    for (CullSegment* sg : {&c.camera, &c.shadow}) {
        for (CullRegion& g : sg->regions) {
            if (!g.loose) continue;
            if (g.high > budget && budget != kLoosePositions) return;
            budget -= std::min(budget, g.high);
            g.box = kEmptyBox;
            g.layers = 0;
            for (std::uint32_t i = 0; i < g.high; ++i) {
                const std::uint32_t s = sg->owners[g.start * 32 + i] & kVisibleIndex;
                if (s < c.records.size()) grow(g, c.records[s]);
            }
            g.loose = false;
        }
    }
}

// The slot's mesh was bound, posed or rewritten since its record was made: the bounds are made again, but for a draw that brings its own.
void Renderer::cull_rebound(std::uint32_t slot, std::uint32_t mesh, const Mat4& world, bool own_bounds) {
    const GpuMesh* m = mesh != 0 ? meshes_->mesh(mesh) : nullptr;
    store_box_[slot] = store_box(m != nullptr ? mesh : 0u);
    if (own_bounds) { cull_->mark(slot); return; }
    GpuInstance gi = store_[slot];
    const float graph_ov = gi.bounds_min[3], user = gi.bounds_max[3];
    if (m != nullptr) world_bounds(world, *m, gi.bounds_min, gi.bounds_max);
    else { std::fill(std::begin(gi.bounds_min), std::end(gi.bounds_min), 0.0f); std::fill(std::begin(gi.bounds_max), std::end(gi.bounds_max), 0.0f); }
    gi.bounds_min[3] = graph_ov;
    gi.bounds_max[3] = user;
    store_probe(gi);
    gi.ambient = store_ambient(gi, store_entity_[slot]);
    store_put(slot, gi);
}

// The frame's start: the changed instances' sources compared on jobs, their slots placed again, the records made, the frame and the stage.
void Renderer::cull_begin(const RenderSettings& settings, const Mat4& view_projection) {
    if (!cull_) cull_.reset(new CullState);
    CullState& c = *cull_;
    const std::size_t n = extracted_.size();
    const std::uint32_t slots = transient_base_;
    if (c.sources.size() > slots) { cull_reset(); }
    const auto window = store_window_size(settings, slots);
    if (!c.rebuild && store_window_slots_ != window) c.rebuild_reason = "cull-rebuild-windows";
    if (store_window_slots_ != window) { store_window_slots_ = window; c.rebuild = true; }
    if (c.sources.size() != slots) {
        // the new slots stand outside the cells, as every vacant one
        for (std::uint32_t s = static_cast<std::uint32_t>(c.sources.size()); s < slots; ++s) c.range_free_slots.push_back(s);
        c.slot_cell.resize(slots, kNone);
        c.slot_out.resize(slots, 0);
        c.decide_dirty = true;
        c.sources.resize(slots);
        c.records.resize(slots);
        for (std::size_t s = c.slot_kind.size(); s < slots; ++s) { c.records[s].part0 = c.records[s].group = c.records[s].cell = c.records[s].camera_table = c.records[s].shadow_table = c.records[s].animate = c.records[s].lod = c.records[s].room = kNone; }
        c.slot_kind.resize(slots, kNone);
        c.slot_member.resize(slots, 0);
        c.parts.resize(slots);
        c.part_owner.resize(slots, kNone);
    }
    c.upload.resize((slots + 63) / 64, 0);
    c.written.resize((slots + 63) / 64, 0);
    c.unions.resize((slots + kCullChunk - 1) / kCullChunk);
    c.union_any.resize(c.unions.size(), 0);
    c.union_dirty.resize(c.unions.size(), 1);
    c.views = 0;
    c.camera_id = reference_frame_ ? ~camera_.entity : camera_.entity;  // a reference frame's counts and occlusion history are its own
    cull_groups();
    c.moved = 0;
    std::uint64_t sig = graph_remaps_;
    for (const RefusedCaster& r : refused_casters_) sig = cull_mix(sig, caster_refused(r.id) ? (static_cast<std::uint64_t>(r.id.material) << 33 | static_cast<std::uint64_t>(r.id.layout) << 1 | (r.id.flipped ? 1u : 0u)) + 1u : 0u);
    const auto material_signature = sig;
    sig = cull_mix(cull_mix(cull_mix(sig, impostor_mesh_), settings.shadows ? 1u : 0u), settings.lod_cross_fade ? 1u : 0u);
    std::uint64_t sync = cull_mix(cull_mix(binding_serial_ - indexed_bindings_, settings.impostors ? 1u : 0u), impostor_mesh_);
    sync = cull_mix(cull_mix(sync, hlod_cell_serial_), row_signature_);
    const bool whole = sync != c.sync_signature || c.rebuild || store_written_all_;
    std::vector<std::array<std::uint32_t, 2>> ranges;
    c.addresses.resize(slots);
    if (whole) ranges.push_back({0u, static_cast<std::uint32_t>(n)});
    else std::sort(store_written_spans_.begin(), store_written_spans_.end());
    std::size_t end = 0;
    if (!store_written_all_ || extract_spans_mismatch(extractor_.spans, n).empty()) {
        std::uint32_t last_chunk = 0, order = 0;
        for (const Extractor::Span& span : extractor_.spans) {
            end = static_cast<std::size_t>(span.first) + span.count;
            auto& chunk = store_chunks_.at(span.serial);
            const auto prior = std::exchange(chunk.last_order, order++);
            const bool crossed = prior < last_chunk;
            if (prior != kNone) last_chunk = std::max(last_chunk, prior);
            const bool written = whole || std::binary_search(store_written_spans_.begin(), store_written_spans_.end(), span.serial);
            if (!written && !crossed) continue;
            if (!whole && written) ranges.push_back({span.first, static_cast<std::uint32_t>(end)});
            std::uint32_t last_offset = 0;
            for (std::uint32_t i = 0; i < span.count; ++i) {
                const auto slot = slot_of_[span.first + i];
                auto& address = c.addresses[slot];
                if (const auto kind = c.slot_kind[slot]; kind != kNone) {
                    if (crossed || address.serial != span.serial || address.offset < last_offset) {
                        for (const auto& m : c.kinds[kind].camera_mult) c.camera.check(m.first);
                        for (const auto& m : c.kinds[kind].shadow_mult) c.shadow.check(m.first);
                    }
                    if (address.serial == span.serial) last_offset = std::max(last_offset, address.offset);
                }
                address = {span.serial, i};
            }
        }
    }
    for (std::size_t row = end; row < n; ++row) c.addresses[slot_of_[row]] = {0, static_cast<std::uint32_t>(row)};
    if (!whole && end < n) ranges.push_back({static_cast<std::uint32_t>(end), static_cast<std::uint32_t>(n)});
    // Kept chunks can shift together. The tail has no chunk and keeps its absolute row.
    auto row_of = [&, last = store_chunks_.end()](std::uint32_t slot) mutable {
        if (slot >= c.addresses.size()) return kNone;
        const auto [serial, offset] = c.addresses[slot];
        if (serial == 0 && offset >= end && offset < n && slot_of_[offset] == slot) return offset;
        if (last == store_chunks_.end() || last->first != serial) last = store_chunks_.find(serial);
        return last == store_chunks_.end() || offset >= last->second.slots.size() || last->second.slots[offset] != slot ? kNone : last->second.first + offset;
    };
    const auto indexed = [&](std::uint32_t slot) {
        if (whole) return;
        if (const std::uint32_t row = row_of(slot); row != kNone) ranges.push_back({row, row + 1});
    };
    // the meshes changed or released since the last frame: their slots are compared, and placed again where the tables read what changed
    std::vector<MeshHandle> remade;
    for (const MeshHandle h : meshes_->take_changed()) {
        const auto it = c.meshes.find(h);
        if (it == c.meshes.end()) continue;
        const GpuMesh* mesh = meshes_->mesh(h);
        const auto [levels, indices] = mesh != nullptr ? mesh_inputs(*mesh) : std::pair<std::uint64_t, std::uint64_t>{};
        if (mesh == nullptr || levels != it->second.levels) remade.push_back(h);
        // a draw's index count lives in both key regions, independent of the slots and their level picks
        else if (std::exchange(it->second.indices, indices) != indices) c.dirty[CullState::kRCamKeys].all = c.dirty[CullState::kRShKeys].all = true;
        for (const std::uint32_t kind : it->second.kinds) for (const std::uint32_t slot : c.kinds[kind].members) if (slot < slots) { indexed(slot); c.mark(slot); }
    }
    if (!whole) {
        for (const std::uint64_t id : rebound_meshes_) for (const auto slot : c.mesh_users.get(id)) indexed(slot);
        for (const std::uint64_t id : rebound_materials_) for (const auto slot : c.material_users.get(id)) indexed(slot);
        for (const std::uint32_t slot : c.group_moves) indexed(slot);
        for (const std::uint32_t row : c.cloth_rows) {
            if (row >= n || slot_of_[row] >= slots) continue;
            if (((c.sources[slot_of_[row]].kind & kSrcSkinned) != 0) != extracted_[row].skinned) ranges.push_back({row, row + 1});
        }
    }
    rebound_meshes_.clear();
    rebound_materials_.clear();
    c.group_moves.clear();
    // a row that draws another skinned mesh than the tables hold, and one that drew a skinned mesh in the last frame alone
    c.skin_slots.words.assign((slots + 63) / 64, 0);
    for (const auto& [row, mesh] : c.skin_rows) {
        if (row >= n || slot_of_[row] >= slots) continue;
        c.skin_slots.set(slot_of_[row]);
        if (!whole && c.sources[slot_of_[row]].mesh != mesh) ranges.push_back({row, row + 1});
    }
    for (std::size_t w = 0; w < c.skin_before.words.size(); ++w)
        for (std::uint64_t left = c.skin_before.words[w] & ~(w < c.skin_slots.words.size() ? c.skin_slots.words[w] : 0ull); left != 0; left &= left - 1)
            indexed(static_cast<std::uint32_t>(w * 64 + static_cast<std::size_t>(std::countr_zero(left))));
    std::swap(c.skin_before, c.skin_slots);

    // Each slot contributes three independent inputs: table keys, the instance source and bucket order.
    const std::size_t old_materials = c.material_seen.size();
    const bool fewer = materials_->count() < old_materials;
    std::vector<std::uint32_t> rekeyed;                    // the material slots whose flags, shader or material are others than the tables read
    std::vector<std::pair<std::uint32_t, bool>> resorted;  // those whose draws alone have another state or place, and whether their shadow keys too
    c.material_seen.resize(materials_->count());
    for (const auto shader : materials_->cull_graphs_) for (const auto slot : c.shader_materials.get(shader)) materials_->queue_cull(slot);
    materials_->cull_graphs_.clear();
    for (std::size_t i = old_materials; i < materials_->count(); ++i) materials_->queue_cull(i);
    c.material_reads = 0;
    for (const auto slot : materials_->cull_changes_) {
        materials_->cull_queued_[slot] = 0;
        if (slot >= materials_->count()) continue;
        ++c.material_reads;
        const std::uint32_t m = materials_->handle_at(slot);
        const GpuMaterial* rec = materials_->record(m);
        const std::uint64_t shader = std::hash<std::string_view>{}(materials_->shader_of(m));
        c.shader_materials.put(slot, shader);
        CullState::MaterialInputs now;
        now.table = cull_mix(cull_mix(rec != nullptr ? rec->flags : 0u, shader), m);
        if (rec != nullptr && rec->sways()) now.table = cull_mix(now.table, 1u);
        now.source = cull_mix(cull_mix(m, shader), fbits(rec != nullptr ? wind_sway_reach(*rec) : 0.0f));
        if (rec != nullptr) {
            now.cast = cull_mix(cull_mix(cull_mix(rec->variant, rec->queue), cull_mix(rec->extension, rec->features)), cull_mix(make_render_state(material_render_state(*rec)), materials_->window(m)));
            now.draw = cull_mix(cull_mix(now.cast, lit_material_bits(*rec)), cull_mix(cull_mix(materials_->stencil_state(m), materials_->stencil_ref(m)), materials_->order_of(m)));
        }
        const auto old = std::exchange(c.material_seen[slot], now);
        if (slot >= old_materials) continue;
        if (old.table != now.table) rekeyed.push_back(slot);
        else if (old.draw != now.draw) resorted.emplace_back(slot, old.cast != now.cast);
        for (const auto* users : {&c.record_users, &c.impostor_users}) {
            for (const auto owner : users->get(slot)) {
                if (old.source != now.source || old.table != now.table) indexed(owner);
                if (old.table != now.table) c.mark(owner);  // its record reads the flags
                if (c.sources[owner].lod_group != 0) c.check_groups.push_back(c.sources[owner].lod_group);
                c.caster_marks.set(owner);
                c.pick_marks.set(owner);
            }
        }
    }
    materials_->cull_changes_.clear();
    core::counter("cull-material-reads", "renderer", c.material_reads);
    // A row reached through both bindings and a written chunk is compared once.
    if (ranges.size() > 1) {
        std::sort(ranges.begin(), ranges.end());
        std::size_t used = 0;
        for (const auto& range : ranges) {
            if (used != 0 && range[0] <= ranges[used - 1][1]) ranges[used - 1][1] = std::max(ranges[used - 1][1], range[1]);
            else ranges[used++] = range;
        }
        ranges.resize(used);
    }
    c.sync_signature = sync;
    store_written_all_ = false;
    store_written_spans_.clear();
    if (c.missing_key.size() < slots) c.missing_key.resize(slots, 0);
    std::vector<std::array<std::uint32_t, 2>> chunk_ranges;
    for (const auto& rg : ranges) for (std::uint32_t f = rg[0]; f < std::min<std::uint32_t>(rg[1], static_cast<std::uint32_t>(n)); f += static_cast<std::uint32_t>(kCullChunk)) chunk_ranges.push_back({f, std::min<std::uint32_t>({rg[1], f + static_cast<std::uint32_t>(kCullChunk), static_cast<std::uint32_t>(n)})});
    for (const auto& range : chunk_ranges) cull_compared_ += range[1] - range[0];
    stats_.cull_compared = cull_compared_;
    core::counter("cull-compared", "renderer", cull_compared_);
    std::vector<CullState::SyncChunk>& chunks = c.sync;
    if (chunks.size() < chunk_ranges.size()) chunks.resize(chunk_ranges.size());
    cull_jobs("cull-sync-chunk", chunk_ranges.size(), [&](std::size_t first, std::size_t last) {
        for (std::size_t ci = first; ci < last; ++ci) {
            CullState::SyncChunk& ch = chunks[ci];
            ch.missed.clear(); ch.rebound.clear(); ch.rematerial.clear(); ch.changed.clear(); ch.sources.clear(); ch.foreign_local.clear();
            for (std::uint32_t i = chunk_ranges[ci][0]; i < chunk_ranges[ci][1]; ++i) {
                const ExtractedInstance& e = extracted_[i];
                const std::uint32_t p0 = e.part_offset <= i ? i - e.part_offset : i;
                const std::uint32_t slot = slot_of_[i];
                const auto mb = mesh_binding_.find(e.mesh_key);
                const std::uint32_t mesh = mb != mesh_binding_.end() ? mb->second : 0u;
                const bool live_mesh = mesh != 0 && meshes_->mesh(mesh) != nullptr;
                // a mesh bound, posed or rewritten since the record was made: its bounds are made again
                if (!(store_box_[slot] == store_box(live_mesh ? mesh : 0u))) ch.rebound.push_back(i);
                if (store_material_[slot] != e.material || store_graph_override_[slot] != e.graph_override) ch.rematerial.push_back(i);  // a material or per-instance graph override changed since
                const bool unbound = e.part == 0 && !live_mesh && e.mesh_key == e.renderer_mesh;
                const bool missing = unbound && !core::is_script_local_id(e.mesh_key);
                if (unbound && core::is_script_local_id(e.mesh_key) && !is_known_local(e.mesh_key)) ch.foreign_local.push_back(e.mesh_key);
                if (missing != (slot < c.missing_key.size() && c.missing_key[slot] != 0)) ch.missed.push_back(i);
                CullSource s;
                cull_source(e, mesh, slot_of_[p0], settings, s);
                if (store_waits(slot)) {
                    s = CullSource{};
                    s.lod_group = e.lod_group;
                    s.group_level = e.lod_level;
                }
                if (s == c.sources[slot]) continue;
                ch.changed.push_back(slot);
                ch.sources.push_back(s);
            }
        }
    });
    std::vector<std::uint32_t> replace;
    std::vector<std::pair<std::uint32_t, CullSource>> assigned;
    // the parts of a renderer whose primitive 0 changed follow it (their levels are its)
    const auto place_again = [&](std::uint32_t slot, bool first_part) {
        replace.push_back(slot);
        if (first_part) for (std::uint32_t part = c.parts[slot].head; part != kNone; part = c.parts[part].next) {
            ++c.part_visits;
            replace.push_back(part);
        }
    };
    if (!c.rebuild) for (const MeshHandle h : remade) {
        const CullState::Mesh& mesh = c.meshes.find(h)->second;
        for (const auto* kinds : {&mesh.kinds, &mesh.followers}) for (const std::uint32_t kind : *kinds) for (const std::uint32_t slot : c.kinds[kind].members) place_again(slot, (c.sources[slot].kind & kSrcPartZero) != 0);
    }
    if (!c.rebuild) {
        for (const std::uint32_t m : rekeyed)
            for (const auto* named : {&c.kind_materials, &c.kind_impostors})
                for (const std::uint32_t kind : named->get(m)) for (const std::uint32_t slot : c.kinds[kind].members) place_again(slot, false);
    }
    for (std::size_t ci = 0; ci < chunk_ranges.size(); ++ci) {
        CullState::SyncChunk& ch = chunks[ci];
        for (const std::uint64_t fid : ch.foreign_local) warn_foreign_local(fid, "MeshRenderer.mesh", "mesh");
        for (const std::uint32_t i : ch.missed) {
            const ExtractedInstance& e = extracted_[i];
            const std::uint32_t slot = slot_of_[i];
            const auto mb = mesh_binding_.find(e.mesh_key);
            const bool live_mesh = mb != mesh_binding_.end() && meshes_->mesh(mb->second) != nullptr;
            const bool missing = e.part == 0 && !live_mesh && e.mesh_key == e.renderer_mesh && !core::is_script_local_id(e.mesh_key);
            c.missing_key[slot] = missing ? e.mesh_key : 0u;
            if (missing) c.missing.push_back(slot);
        }
        for (const std::uint32_t i : ch.rebound) {
            const auto mb = mesh_binding_.find(extracted_[i].mesh_key);
            cull_rebound(slot_of_[i], mb != mesh_binding_.end() ? mb->second : 0u, extracted_[i].world, extracted_[i].has_bounds);
        }
        for (const std::uint32_t i : ch.rematerial) {
            const std::uint32_t slot = slot_of_[i];
            GpuInstance gi = store_[slot];
            gi.material = MaterialStore::gpu_index(extracted_[i].material);
            std::memcpy(&gi.bounds_min[3], &extracted_[i].graph_override, 4);
            store_put(slot, gi);
            store_material_[slot] = extracted_[i].material;
            store_graph_override_[slot] = extracted_[i].graph_override;
        }
        for (std::size_t k = 0; k < ch.changed.size(); ++k) {
            const std::uint32_t slot = ch.changed[k];
            const CullSource& old = c.sources[slot];
            if (!ch.sources[k].same_keys(old)) place_again(slot, ((old.kind | ch.sources[k].kind) & kSrcPartZero) != 0);
            assigned.emplace_back(slot, ch.sources[k]);
        }
    }
    std::erase_if(c.missing, [&](std::uint32_t s) { return s >= c.missing_key.size() || c.missing_key[s] == 0; });
    std::sort(c.missing.begin(), c.missing.end());
    c.missing.erase(std::unique(c.missing.begin(), c.missing.end()), c.missing.end());
    for (const std::uint32_t slot : c.missing) {
        const CullSource& s = c.sources[slot];
        const bool proxy = (s.kind & kSrcProxy) != 0;
        bool shows = true;
        if (s.cell != kNone && s.cell < hlod_cells_.size()) { const HlodState st = hlod_cells_[s.cell].state; shows = st == HlodState::Proxy ? proxy : st == HlodState::Fading ? true : !proxy; }
        if (shows) note_missed(c.missing_key[slot], MissedAsset::Mesh);
    }
    // the tables follow the materials and the settings their keys read
    if (std::exchange(c.census_serial, census_flipped_serial_) != census_flipped_serial_) c.order_dirty = true;
    if (!c.rebuild && (fewer || sig != c.signature)) {
        c.rebuild_reason = fewer || material_signature != c.material_signature ? "cull-rebuild-materials" :
                           c.quad != impostor_mesh_ ? "cull-rebuild-meshes" : "cull-rebuild-settings";
        c.rebuild = true;
    }
    if (sig != c.signature && !refused_casters_.empty()) {
        for (const RefusedCaster& refusal : refused_casters_)
            for (const auto slot : c.record_users.get(MaterialStore::gpu_index(refusal.id.material)))
                if (c.sources[slot].lod_group != 0) c.check_groups.push_back(c.sources[slot].lod_group);
    }
    c.signature = sig;
    c.material_signature = material_signature;
    c.quad = impostor_mesh_;
    {
        const core::ScopedZone zone("cull-records", "renderer");
        // the slots whose keys changed leave the tables before their sources change
        std::sort(replace.begin(), replace.end());
        replace.erase(std::unique(replace.begin(), replace.end()), replace.end());
        if (!c.rebuild) {
            for (const std::uint32_t slot : replace) cull_unplace(slot);
            for (const MeshHandle h : remade) c.drop_mesh(h);
            for (const std::uint32_t m : rekeyed) c.drop_material(m);
            for (const auto& [m, casts] : resorted) c.sort_material(m, casts);
        }
        for (const auto& [slot, s] : assigned) {
            const CullSource& old = c.sources[slot];
            if (old.lod_group != 0 && old.lod_group != s.lod_group) c.check_groups.push_back(old.lod_group);
            if (s.lod_group != 0 && (s.lod_group != old.lod_group || (s.group != kNone && old.group == kNone) || s.group_level != old.group_level || s.mesh != old.mesh || s.material != old.material || s.kind != old.kind))
                c.check_groups.push_back(s.lod_group);
            c.sources[slot] = s;
            c.mark(slot);
        }
        // a mesh posed or rewritten in place: the slots that draw it, not every instance
        for (const MeshHandle h : meshes_->take_moved()) {
            const auto it = c.meshes.find(h);
            if (it == c.meshes.end()) continue;
            for (const std::uint32_t kind : it->second.kinds) {
                for (const std::uint32_t slot : c.kinds[kind].members) {
                    if (slot >= slots || c.sources[slot].mesh != h) continue;
                    Mat4 world;
                    std::memcpy(world.m, store_[slot].world, 64);
                    if (!(store_box_[slot] == store_box(h))) cull_rebound(slot, h, world, (c.sources[slot].kind & kSrcBounds) != 0);
                    c.caster_marks.set(slot);
                    c.reach_marks.set(slot);
                }
            }
        }
        // the slots the store wrote since the last frame: their worlds, boxes and materials
        for (std::size_t w = 0; w < c.written.size() && w < store_dirty_.size(); ++w) c.written[w] |= store_dirty_[w];
        // other cells: every slot finds its cell again
        if (const std::uint64_t ps = portal_serial(); ps != c.portal_serial) { c.portal_serial = ps; for (std::uint32_t s = 0; s < slots; ++s) c.mark(s); }
        if (c.rebuild) {
            for (std::uint32_t s = 0; s < slots; ++s) cull_record(s);
        } else {
            for (std::size_t w = 0; w < c.written.size(); ++w) {
                std::uint64_t bits = c.written[w];
                while (bits != 0) { const int b = std::countr_zero(bits); bits &= bits - 1; const std::uint32_t s = static_cast<std::uint32_t>(w * 64 + static_cast<std::size_t>(b)); if (s < slots) cull_record(s); }
            }
        }
        std::fill(c.written.begin(), c.written.end(), 0ull);
        const core::ScopedZone tables("cull-tables", "renderer");
        if (makes_side_by_side() && (c.rebuild || !replace.empty())) {
            std::vector<std::uint32_t> drawn;
            for (const CullSource& s : c.sources) if ((s.kind & kSrcLive) != 0 && s.mesh != 0 && meshes_->mesh(s.mesh) != nullptr) drawn.push_back(s.material);
            make_graph_programs(std::move(drawn));
        }
        c.kinds_made = 0;
        if (c.rebuild) cull_rebuild(settings);
        else {
            // in the order of the extracted rows, as a rebuild places them: equal transparent draws of one key blend in it
            struct Placement { std::uint32_t row, slot, kind; };
            std::vector<Placement> rows;
            rows.reserve(replace.size());
            for (const auto slot : replace) rows.push_back({row_of(slot), slot, kNone});
            std::sort(rows.begin(), rows.end(), [](const Placement& a, const Placement& b) { return std::tie(a.row, a.slot) < std::tie(b.row, b.slot); });
            // Reserve a batch at the first new member of each key.
            for (auto& [row, slot, kind] : rows) {
                kind = cull_kind(slot, settings);
                const auto count = [&](CullSegment& sg, const auto& keys) {
                    for (const auto& [key, mult] : keys) {
                        auto& g = sg.regions[key];
                        if (g.incoming == 0 && g.high != 0 && (!g.free1.empty() || !g.free2.empty() || row_of(sg.owners[g.start * 32 + g.high - 1] & kVisibleIndex) > row)) sg.check(key);
                        g.incoming += mult;
                    }
                };
                if (kind != kNone) {
                    count(c.camera, c.kinds[kind].camera_mult);
                    count(c.shadow, c.kinds[kind].shadow_mult);
                }
            }
            for (const auto& entry : rows) cull_place(entry.slot, entry.kind);
            c.order_positions(row_of);
            if (c.share_loose) cull_share();
            c.trim_kinds();
        }
        cull_lists_layout();
        cull_tighten();
        core::counter("cull-moved", "renderer", c.moved);
        core::counter("cull-hole-words", "renderer", c.camera.holes + c.shadow.holes);
        core::counter("cull-free-words", "renderer", c.table_waste);
        core::counter("cull-sort-groups", "renderer", static_cast<std::int64_t>(c.sort_group_ids.size()));
        core::counter("cull-placed", "renderer", c.placed);
        core::counter("cull-records-made", "renderer", static_cast<std::int64_t>(c.records_made));
        core::counter("cull-part-visits", "renderer", std::exchange(c.part_visits, 0));
    }
    for (const auto& range : ranges) for (std::uint32_t row = range[0]; row < range[1]; ++row) {
        const auto slot = slot_of_[row];
        const auto& e = extracted_[row];
        const auto& source = c.sources[slot];
        c.mesh_users.put(slot, e.mesh_key);
        c.material_users.put(slot, e.material_key);
        c.record_users.put(slot, MaterialStore::gpu_index(e.material));
        if (source.impostor == kNone) c.impostor_users.erase(slot);
        else c.impostor_users.put(slot, MaterialStore::gpu_index(source.impostor));
        if (source.lod_group == 0) c.group_users.erase(slot);
        else c.group_users.put(slot, source.lod_group);
    }
    for (const std::uint32_t slot : store_overridden_) if (slot < slots) c.caster_marks.set(slot);
    store_overridden_.clear();
    if (c.cpu_dirty) {
        c.cpu_slots.clear();
        c.camera_places.assign(c.camera_keys.size(), ~std::uint64_t{0});
        for (const CullKind& kind : c.kinds) {
            if (!kind.cpu || kind.camera_mult.empty() || kind.members.empty()) continue;
            c.cpu_slots.insert(c.cpu_slots.end(), kind.members.begin(), kind.members.end());
            const std::uint64_t first = std::uint64_t{*std::min_element(kind.members.begin(), kind.members.end())} << 8;
            for (std::size_t i = 0; i < kind.camera.size(); ++i) if (kind.camera[i] != kNone) c.camera_places[kind.camera[i]] = std::min(c.camera_places[kind.camera[i]], first | i);
        }
        std::sort(c.cpu_slots.begin(), c.cpu_slots.end());
        c.cpu_dirty = false;
    }
    const auto keys = static_cast<std::uint32_t>(c.shadow_keys.size());
    const auto arrange = [&](const auto& entry) {
        if (!c.order_dirty) { reorder(c.shadow_order, c.shadow_changes, keys, [](std::uint32_t) { return true; }, [&](std::uint32_t a, std::uint32_t b) { return entry(a) < entry(b); }); return; }
        std::vector<decltype(entry(0u))> entries;
        entries.reserve(keys);
        for (std::uint32_t k = 0; k < keys; ++k) entries.push_back(entry(k));
        c.shadow_order.resize(keys);
        std::iota(c.shadow_order.begin(), c.shadow_order.end(), 0u);
        std::sort(c.shadow_order.begin(), c.shadow_order.end(), [&](std::uint32_t a, std::uint32_t b) { return entries[a] < entries[b]; });
    };
    if (c.order_dirty || !c.shadow_changes.empty()) {
        const core::ScopedZone order("cull-order", "renderer");
        if (device_.capabilities().binding == rhi::BindingModel::TextureSlots) {
            // texture slots: generic casters by their whole pipeline key, own-stage casters by program and state, then window, mesh, LOD, material
            arrange([&](std::uint32_t i) {
                const CullShadowKey& k = c.shadow_keys[i];
                Bucket b;
                b.outline = k.clip; b.shadow_cull = k.cull; b.flipped = k.flipped; b.shared_graph_shadow = k.shared;
                const GpuMesh* mesh = meshes_->mesh(k.mesh);
                b.layout = mesh != nullptr ? mesh->layout : 0u;
                const bool own = !k.shared && program_has_shadow_stages(k.program);
                const ShadowCasterKey pipeline = !own && mesh != nullptr && k.lod < mesh->lods.size() ? generic_shadow_key(b, mesh->lods[k.lod], materials_->record(k.material)) : ShadowCasterKey{k.clip, k.cull, false, b.layout, k.flipped};
                return std::tuple(own, own ? k.program : 0u, pipeline.clip, pipeline.cull, pipeline.packed, pipeline.layout, pipeline.flipped, pipeline.less_equal, materials_->window(k.material), k.store_first, k.mesh, k.lod, k.material, i);
            });
        } else {
            arrange([&](std::uint32_t i) {
                const CullShadowKey& k = c.shadow_keys[i];
                return std::tuple(materials_->window(k.material), k.program, k.clip, k.cull, k.flipped, k.store_first, k.mesh, k.lod, k.material, i);
            });
        }
        c.shadow_changes.clear();
        c.order_dirty = false;
    }
    // without a GPU camera nobody takes these
    if (c.camera_changes.size() > c.camera_keys.size()) { c.camera_changes.clear(); c.gpu_buckets_dirty = true; }
    check_group_levels(settings);
    cull_frame(settings, view_projection);
}

namespace {
// a range cell by 64 m steps of a reference point; points far past the grid share cells, which only widens their boxes
std::uint64_t range_cell_key(const float p[3]) noexcept {
    std::uint64_t key = 0;
    for (int a = 0; a < 3; ++a) key = (key << 21) | (static_cast<std::uint64_t>(core::saturate_cast<std::int64_t>(std::floor(p[a] * (1.0f / 64.0f)))) & 0x1FFFFFu);
    return key;
}
void expand_point(std::array<float, 6>& box, const float p[3]) noexcept {
    for (int k = 0; k < 3; ++k) { box[static_cast<std::size_t>(k)] = std::min(box[static_cast<std::size_t>(k)], p[k]); box[static_cast<std::size_t>(k) + 3] = std::max(box[static_cast<std::size_t>(k) + 3], p[k]); }
}
}  // namespace

// Both the live eye and the one held for level changes must be past the box's range.
bool Renderer::CullState::range_out(const std::array<float, 6>& box, float factor) const noexcept {
    if (factor < 0 || box[0] > box[3]) return false;
    float d2 = 0;
    for (int k = 0; k < 3; ++k) {
        const float d = std::max({box[static_cast<std::size_t>(k)] - range_eye[k], 0.0f, range_eye[k] - box[static_cast<std::size_t>(k) + 3]});
        d2 += d * d;
    }
    return (std::sqrt(d2) - range_sway) * range_tan > factor * range_reach;
}

// The LOD groups and their ranges, following the extractor's changes. A group keeps its number while it stands, one that comes takes the lowest free one;
// all cells are made again only when the origin moves or many groups widened theirs.
void Renderer::cull_groups() {
    CullState& c = *cull_;
    const std::array<float, 3> origin{render_origin_.x, render_origin_.y, render_origin_.z};
    const std::uint64_t version = extractor_.lod_groups_version();
    if (version == c.range_version && origin == c.range_origin) return;
    const std::vector<ExtractedLodGroup>& groups = extractor_.lod_groups;
    // the range: no level draws once distance * tan(fov / 2) passes size * scale * 2^bias / (2 * the lowest level height)
    const auto make = [&](std::uint32_t i) {
        CullState::RangeGroup rg;
        rg.source = i;
        const LodGroup& lg = groups[i].group;
        rg.levels = static_cast<std::uint32_t>(lg.levels.size());
        float lowest = 3.4e38f;
        for (const LodLevel& l : lg.levels) lowest = std::min(lowest, l.screen_height);
        const schema::Vec3 pt = group_point(groups[i]);
        rg.point[0] = pt.x; rg.point[1] = pt.y; rg.point[2] = pt.z;
        const float factor = lg.size * group_scale(groups[i]) / (2 * lowest);
        // one with a bound impostor draws past every level, so it keeps none
        const bool ranged = !lg.levels.empty() && lowest > 0 && !(groups[i].impostor_height > 0) && std::isfinite(factor) && factor >= 0 && std::isfinite(pt.x) && std::isfinite(pt.y) && std::isfinite(pt.z);
        rg.factor = ranged ? factor : -1.0f;
        rg.leaves = lg.cross_fade && lg.animate_cross_fade;
        return rg;
    };
    // its own words for the shadow views' pick, their device pages where they changed
    const auto describe = [&](std::uint32_t g, std::uint32_t i, bool fresh) {
        const LodGroup& lg = groups[i].group;
        const schema::Vec3 pt = group_point(groups[i]);
        std::array<std::uint32_t, cull::kGroupInfoWords> w{};
        w[cull::kGHalf] = fbits(lg.size * group_scale(groups[i]) * 0.5f);
        w[cull::kGPoint] = fbits(pt.x); w[cull::kGPoint + 1] = fbits(pt.y); w[cull::kGPoint + 2] = fbits(pt.z);
        w[cull::kGLevels] = static_cast<std::uint32_t>(lg.levels.size());
        for (std::size_t l = 0; l < std::min<std::size_t>(lg.levels.size(), cull::kGroupLevels - 1); ++l) w[cull::kGHeights + l] = fbits(lg.levels[l].screen_height);
        std::uint32_t* at = c.group_info.data() + static_cast<std::size_t>(g) * cull::kGroupInfoWords;
        if (fresh || at[cull::kGLevels] != w[cull::kGLevels]) c.check_groups.push_back(groups[i].entity);
        if (std::equal(w.begin(), w.end(), at)) return;
        std::copy(w.begin(), w.end(), at);
        c.dirty[CullState::kRGroups].mark(static_cast<std::size_t>(g) * cull::kGroupInfoWords, cull::kGroupInfoWords);
        for (const std::uint32_t slot : c.group_users.get(groups[i].entity)) c.pick_marks.set(slot);
    };
    const bool moved = origin != c.range_origin, followed = !moved && version == c.range_version + 1;
    // a changed group keeps its cell when its level count and kind of range stay: a group without a range in place, a ranged one
    // widening the box of the cell it is in, which only grows until its groups change; any other finds its cell again
    const auto update = [&](std::uint32_t g, CullState::RangeGroup next) {
        CullState::RangeGroup& rg = c.range_groups[g];
        next.cell = rg.cell; next.listed = rg.listed;
        const bool same = rg.point[0] == next.point[0] && rg.point[1] == next.point[1] && rg.point[2] == next.point[2] && rg.factor == next.factor && rg.levels == next.levels && rg.leaves == next.leaves;
        const bool stays = rg.levels == next.levels && (rg.factor < 0) == (next.factor < 0) && (next.factor < 0 || rg.cell != kNone);
        rg = next;
        if (same || moved || c.range_dirty) return;  // all cells are made again
        if (!stays) { c.mark_group(g); return; }
        const std::uint32_t cell = rg.cell;
        if (cell == kNone) return;
        CullState::RangeCell& rc = c.range_cells[cell];
        expand_point(rc.box, rg.point);
        rc.factor = std::max(rc.factor, rg.factor);
        rc.leaves = rc.leaves || rg.leaves;
        rc.left = false;
        rc.words_out = rc.picks_out = false;
        // and the keys its members draw with
        for (const std::uint32_t s : rc.slots) {
            const std::uint32_t kind = s < c.records.size() && c.records[s].group == g && s < c.slot_kind.size() ? c.slot_kind[s] : kNone;
            if (kind == kNone) continue;
            for (const auto& m : c.kinds[kind].camera_mult) if (m.first < c.camera_ranges.size() && c.camera_ranges[m.first].factor >= 0) { expand_point(c.camera_ranges[m.first].box, rg.point); c.camera_ranges[m.first].factor = std::max(c.camera_ranges[m.first].factor, rg.factor); }
            for (const auto& m : c.kinds[kind].shadow_mult) if (m.first < c.shadow_ranges.size() && c.shadow_ranges[m.first].factor >= 0) { expand_point(c.shadow_ranges[m.first].box, rg.point); c.shadow_ranges[m.first].factor = std::max(c.shadow_ranges[m.first].factor, rg.factor); }
        }
        ++c.range_widened;
    };
    const std::span<const std::array<std::uint32_t, 2>> changes = extractor_.lod_group_changes();
    bool same_rows = followed && !extractor_.lod_groups_whole() && c.group_rows.size() == groups.size();
    for (const auto& [first, count] : same_rows ? changes : std::span<const std::array<std::uint32_t, 2>>{})
        for (std::uint32_t i = first; same_rows && i < first + count; ++i) same_rows = c.groups[c.group_rows[i]] == groups[i].entity;
    if (!same_rows) {
        // the rows moved: a group is found where the ones before it went, else by its entity
        const bool anew = c.groups.empty();
        std::vector<std::uint32_t> rows(groups.size(), kNone), fresh;
        std::vector<std::uint8_t> stands(c.groups.size(), 0);
        std::int64_t shift = 0;
        for (std::uint32_t i = 0; i < groups.size(); ++i) {
            const std::int64_t was = i + shift;
            std::uint32_t g = was >= 0 && was < static_cast<std::int64_t>(c.group_rows.size()) ? c.group_rows[static_cast<std::size_t>(was)] : kNone;
            if (g == kNone || c.groups[g] != groups[i].entity) {
                const auto it = c.group_index.find(groups[i].entity);
                if (it == c.group_index.end()) { fresh.push_back(i); continue; }
                g = it->second;
                shift = static_cast<std::int64_t>(c.range_groups[g].source) - i;
            }
            rows[i] = g;
            if (std::exchange(stands[g], std::uint8_t{1}) == 0) c.range_groups[g].source = i;
        }
        const auto members_move = [&](std::uint64_t entity) { const auto members = c.group_users.get(entity); c.group_moves.insert(c.group_moves.end(), members.begin(), members.end()); };
        for (std::uint32_t g = 0; g < stands.size(); ++g) {
            const std::uint64_t entity = c.groups[g];
            if (entity == 0 || stands[g] != 0) continue;
            // its frame words and its own stay as they are: nobody reads them until the next group writes its own
            members_move(entity);
            c.group_index.erase(entity);
            c.partial_groups.erase(entity);
            group_fade_states_.erase(entity);
            c.groups[g] = 0;
            CullState::RangeGroup none;
            none.cell = c.range_groups[g].cell; none.listed = c.range_groups[g].listed;
            c.range_groups[g] = none;
            c.mark_group(g);
            c.free_groups.push_back(g);
            std::push_heap(c.free_groups.begin(), c.free_groups.end(), std::greater{});
        }
        for (const std::uint32_t i : fresh) {
            const auto [it, added] = c.group_index.try_emplace(groups[i].entity, kNone);
            if (added) {
                if (c.free_groups.empty()) {
                    it->second = static_cast<std::uint32_t>(c.groups.size());
                    c.groups.push_back(0);
                    c.range_groups.emplace_back();
                    c.group_info.resize(c.groups.size() * cull::kGroupInfoWords, 0u);
                    c.group_words.resize(c.groups.size() * cull::kGroupWords, 0u);
                } else {
                    std::pop_heap(c.free_groups.begin(), c.free_groups.end(), std::greater{});
                    it->second = c.free_groups.back();
                    c.free_groups.pop_back();
                }
                const std::uint32_t g = it->second;
                c.groups[g] = groups[i].entity;
                CullState::RangeGroup rg = make(i);
                rg.cell = c.range_groups[g].cell; rg.listed = c.range_groups[g].listed;
                c.range_groups[g] = rg;
                describe(g, i, true);
                c.mark_group(g);
                members_move(groups[i].entity);
            }
            rows[i] = it->second;
        }
        // tables made anew name no group that left meanwhile
        if (anew) std::erase_if(group_fade_states_, [&](const auto& row) { return !c.group_index.contains(row.first); });
        c.group_rows = std::move(rows);
    }
    const auto follow = [&](std::uint32_t first, std::uint32_t count) {
        for (std::uint32_t i = first; i < first + count; ++i) {
            const std::uint32_t g = c.group_rows[i];
            if (c.range_groups[g].source != i) continue;  // named twice: its first row counts
            update(g, make(i));
            describe(g, i, false);
        }
    };
    if (!followed) follow(0, static_cast<std::uint32_t>(groups.size()));
    else for (const auto& [first, count] : changes) follow(first, count);
    // widened for an eighth of the groups since they were made, the cells lose their tightness: they are made again
    if (moved || static_cast<std::uint64_t>(c.range_widened) * 8 > groups.size()) c.range_dirty = true;
    c.range_version = version;
    c.range_origin = origin;
}

Renderer::LodChoice Renderer::mesh_choice(std::uint32_t slot) const {
    const auto& c = *cull_;
    const auto& record = c.records[slot];
    const auto* mesh = meshes_->mesh(c.sources[slot].mesh);
    if (!mesh || (record.flags & cull::kPickable) == 0) return {};
    const auto pick = cull::pick_of(c.frame.data(), c.tables.data(), record);
    const auto drawn = mesh->level_number(pick.lod);
    if (!mesh->partial || pick.lod >= mesh->lods.size()) return {drawn, drawn};
    const auto& fractions = mesh->partial->fractions;
    std::uint32_t table[1 + cull::kMaxLevels]{};
    table[0] = static_cast<std::uint32_t>(std::min<std::size_t>(fractions.size(), cull::kMaxLevels));
    for (std::uint32_t i = 0; i < table[0]; ++i) table[1 + i] = fbits(fractions[i]);
    return {cull::select_lod(table, false, 0, cull::size_of(c.frame.data(), record)), drawn};
}

Renderer::LodChoice Renderer::lod_choice(std::uint64_t entity, std::uint64_t world) const {
    if (!cull_ || entity == 0 || (world != 0 && world != extractor_.world_id())) return {};
    const auto& c = *cull_;
    if (c.frame.size() < cull::kFHeader) return {};
    auto group = c.group_index.find(entity);
    if (group == c.group_index.end()) {
        index_store_entities();
        auto it = std::lower_bound(store_entity_index_.begin(), store_entity_index_.end(), std::make_pair(entity, 0u));
        for (; it != store_entity_index_.end() && it->first == entity; ++it) {
            const auto slot = it->second;
            if (slot >= c.sources.size()) continue;
            const auto& s = c.sources[slot];
            if (s.entity != entity || (s.kind & kSrcPartZero) == 0) continue;
            group = c.group_index.find(s.lod_group);
            if (group == c.group_index.end()) return mesh_choice(slot);
            break;
        }
    }
    if (group == c.group_index.end()) {
        for (const auto& member : c.waiting_levels) if (member.entity == entity) {
            group = c.group_index.find(member.group);
            break;
        }
        if (group == c.group_index.end()) return {};
    }
    const auto g = group->second;
    if (g >= c.range_groups.size() || g >= c.group_words.size() / cull::kGroupWords) return {};
    const auto& range = c.range_groups[g];
    if (range.source >= extractor_.lod_groups.size() || (range.cell < c.range_cells.size() && c.range_cells[range.cell].out)) return {};
    const auto drawn = c.group_words[static_cast<std::size_t>(g) * cull::kGroupWords];
    if (drawn == range.levels && !(extractor_.lod_groups[range.source].impostor_height > 0)) return {};
    const auto pending = c.partial_groups.find(group->first);
    return {pending != c.partial_groups.end() ? pending->second.wanted : drawn, drawn};
}

// Only the LOD view writes a wanted colour and the level's original number into the high flag bits.
void Renderer::show_lod_choices(bool show) {
    auto& c = *cull_;
    c.showing_choices = show;
    for (std::uint32_t slot = 0; slot < c.sources.size(); ++slot) {
        const auto& s = c.sources[slot];
        if ((s.kind & kSrcLive) == 0) continue;
        auto gi = store_[slot];
        gi.flags &= 0x001FFFFFu;
        if (show) {
            LodChoice choice;
            if (s.group != kNone) {
                if (const auto it = c.partial_groups.find(s.lod_group); it != c.partial_groups.end()) choice = {it->second.wanted, s.group_level};
            } else if (const auto* mesh = meshes_->mesh(s.mesh); mesh && mesh->partial && s.part0 < c.sources.size()) {
                choice = mesh_choice(s.part0);
            }
            if (choice.drawn != kNone && choice.wanted != kNone && choice.wanted != choice.drawn)
                gi.flags |= (1u << 31) | (std::min(choice.wanted, 31u) << 26) | (std::min(choice.drawn, 31u) << 21);
        }
        if (store_[slot].flags != gi.flags) store_put(slot, gi);
    }
}

// Group membership changes with the store. A camera move alone never visits a group's members.
void Renderer::check_group_levels(const RenderSettings& settings) {
    CullState& c = *cull_;
    if (c.waiting_levels != extractor_.waiting_levels) {
        for (const auto& member : c.waiting_levels) c.check_groups.push_back(member.group);
        c.waiting_levels = extractor_.waiting_levels;
        for (const auto& member : c.waiting_levels) c.check_groups.push_back(member.group);
    }
    stats_.lod_groups_checked = 0;
    for (const auto texture : textures_->removed_indices_) {
        const auto users = materials_->texture_materials_.find(texture);
        if (users == materials_->texture_materials_.end()) continue;
        for (const auto material : users->second) for (const auto slot : c.record_users.get(material))
            if (c.sources[slot].lod_group != 0) c.check_groups.push_back(c.sources[slot].lod_group);
    }
    textures_->removed_indices_.clear();
    if (c.check_groups.empty()) return;
    std::sort(c.check_groups.begin(), c.check_groups.end());
    c.check_groups.erase(std::unique(c.check_groups.begin(), c.check_groups.end()), c.check_groups.end());
    std::vector<std::uint64_t> retry;
    std::vector<std::uint8_t> ready, plain;  // plain: 1 where each part has its program or its stand-in, 0 without a part
    std::unordered_multimap<std::uint64_t, std::uint32_t> withheld;
    for (const auto& member : c.waiting_levels) withheld.emplace(member.group, member.level);
    for (const auto id : c.check_groups) {
        const auto it = c.group_index.find(id);
        if (it == c.group_index.end()) continue;
        ++stats_.lod_groups_checked;
        const auto count = c.range_groups[it->second].levels;
        ready.assign(count, 1);
        plain.assign(count, 0);
        const auto existing = c.partial_groups.find(id);
        bool making = false;
        for (const auto slot : c.group_users.get(id)) {
            const auto& s = c.sources[slot];
            if (s.group_level >= count) continue;
            auto& state = ready[s.group_level];
            auto& stands = plain[s.group_level];
            const GpuMesh* mesh = s.mesh != 0 ? meshes_->mesh(s.mesh) : nullptr;
            if ((s.kind & kSrcNoPart) != 0) continue;
            if ((s.kind & kSrcLive) == 0) { state = stands = 2; continue; }
            const auto missing = [&](std::uint64_t asset, const char* kind) {
                if (asset && !await_.contains(asset) && c.warned_assets.insert(asset).second)
                    core::emit(core::Severity::Warning, "renderer", "LOD group " + std::to_string(id) + " waits for " + kind + " asset " + std::to_string(asset));
            };
            const bool no_mesh = mesh == nullptr || mesh->lods.empty();
            if (no_mesh || (s.kind & kSrcMissingMaterial) != 0 || !materials_->record(s.material)) {
                if (no_mesh) missing(c.mesh_users.links[slot].key, "mesh");
                else missing(c.material_users.links[slot].key, "material");
                state = stands = 2;
                continue;
            }
            if (std::ranges::any_of(materials_->texture_sources(s.material), [&](auto index) {
                if (!textures_->key_of(index).empty()) return false;
                const auto users = materials_->texture_materials_.find(index);
                return users != materials_->texture_materials_.end() && users->second.contains(MaterialStore::gpu_index(s.material));
            })) {
                missing(c.material_users.links[slot].key, "a texture of material");
                state = stands = 2;
                making = true;
                continue;
            }
            if ((s.kind & kSrcCamera) != 0 && (!refused_casters_.empty() || (pipeline_maker_ && !capture_waits()))) {
                const CasterId key{s.material, mesh->layout, effective_bucket_flipped(s.material, (s.kind & kSrcFlipped) != 0, false)};
                if (caster_refused(key)) { state = stands = 2; making = true; continue; }
                if (pipeline_maker_ && !capture_waits() &&
                    (c.waiting_programs.contains(key) || !group_program_ready(key, settings))) {
                    c.waiting_programs.insert(key);
                    state = 2;
                    if (stands != 2) stands = group_stand_in_ready(key, settings) ? 1 : 2;
                    making = true;
                    continue;
                }
            }
            if (stands == 0) stands = 1;
        }
        if (making || (pipeline_maker_ && !reads_history())) retry.push_back(id);
        if (!withheld.empty()) {
            const auto [first, last] = withheld.equal_range(id);
            for (auto part = first; part != last; ++part) if (part->second < count) ready[part->second] = plain[part->second] = 2;
        }
        // no level with a part has its program: those whose stand-in is made draw in it
        bool drawn = false;
        for (std::size_t l = 0; l < count; ++l) drawn = drawn || (plain[l] != 0 && ready[l] == 1);
        if (!drawn) for (std::size_t l = 0; l < count; ++l) if (plain[l] == 1) ready[l] = 1;
        const bool whole = std::all_of(ready.begin(), ready.end(), [](auto state) { return state == 1; });
        if (whole && existing == c.partial_groups.end()) continue;
        for (const auto slot : c.group_users.get(id)) {
            auto& record = c.records[slot];
            const auto handle = c.sources[slot].mesh;
            const auto* mesh = handle != 0 ? meshes_->mesh(handle) : nullptr;
            const auto before = record.flags;
            if (!whole || (mesh && mesh->partial)) record.flags |= cull::kResidentOnly;
            else record.flags &= ~cull::kResidentOnly;
            if (before != record.flags) { c.touch(slot); c.caster_marks.set(slot); }
        }
        auto& pending = c.partial_groups[id];
        pending.changed = pending.changed || pending.ready != ready;
        pending.ready = ready;
        pending.whole = whole;
    }
    c.check_groups = std::move(retry);
}

// The groups that came, left or changed and the slots whose group did go to their cells, every other one stays where it is. The lists stay in the order
// a whole build gives them.
void Renderer::cull_seats() {
    CullState& c = *cull_;
    using Seat = std::pair<std::uint32_t, std::uint32_t>;  // a cell, kNone outside them, and who goes there
    std::vector<Seat> left, joined;
    std::vector<std::uint32_t> cells, list;
    const auto seat = [&](const auto& list_of) {
        std::sort(left.begin(), left.end());
        std::sort(joined.begin(), joined.end());
        auto out = left.begin(), in = joined.begin();
        while (out != left.end() || in != joined.end()) {
            const std::uint32_t cell = in == joined.end() || (out != left.end() && out->first < in->first) ? out->first : in->first;
            std::vector<std::uint32_t>& held = list_of(cell);
            list.clear();
            for (const std::uint32_t id : held) {
                const Seat here{cell, id};
                while (out != left.end() && *out < here) ++out;
                if (out != left.end() && *out == here) continue;
                for (; in != joined.end() && *in < here; ++in) list.push_back(in->second);
                list.push_back(id);
            }
            for (; in != joined.end() && in->first == cell; ++in) list.push_back(in->second);
            while (out != left.end() && out->first == cell) ++out;
            held.assign(list.begin(), list.end());
        }
        left.clear();
        joined.clear();
    };
    c.group_marks.each([&](std::uint32_t g) {
        CullState::RangeGroup& rg = c.range_groups[g];
        const std::uint64_t entity = c.groups[g];
        const std::span<const std::uint32_t> members = entity != 0 ? c.group_users.get(entity) : std::span<const std::uint32_t>{};
        // a member at a level past its group's levels draws while the group picks none, so its group keeps no range
        const bool ranged = entity != 0 && rg.factor >= 0 && std::none_of(members.begin(), members.end(), [&](std::uint32_t s) {
            const cull::Record& r = c.records[s];
            return (r.flags & cull::kLive) != 0 && r.group == g && r.group_level >= rg.levels;
        });
        std::uint32_t cell = kNone;
        if (ranged) {
            const auto [it, added] = c.range_cell_ids.try_emplace(range_cell_key(rg.point), kNone);
            if (added) {
                if (c.free_cells.empty()) { it->second = static_cast<std::uint32_t>(c.range_cells.size()); c.range_cells.emplace_back(); }
                else { it->second = c.free_cells.back(); c.free_cells.pop_back(); }
                c.range_cells[it->second].key = it->first;
            }
            cell = it->second;
        }
        const bool listed = entity != 0 && cell == kNone;
        if (rg.cell != kNone) cells.push_back(rg.cell);
        if (cell != kNone && cell != rg.cell) cells.push_back(cell);
        if (cell != rg.cell || listed != rg.listed) {
            if (rg.cell != kNone || rg.listed) left.emplace_back(rg.cell, g);
            if (cell != kNone || listed) joined.emplace_back(cell, g);
            rg.cell = cell;
            rg.listed = listed;
        }
        for (const std::uint32_t s : members) c.seat_marks.set(s);
    });
    seat([&](std::uint32_t cell) -> std::vector<std::uint32_t>& { return cell == kNone ? c.range_free_groups : c.range_cells[cell].groups; });
    c.seat_marks.each([&](std::uint32_t s) {
        if (s >= c.records.size()) return;
        const std::uint32_t g = c.records[s].group, cell = g < c.range_groups.size() ? c.range_groups[g].cell : kNone;
        // the points its keys span are others
        if (const std::uint32_t kind = c.slot_kind[s]; kind != kNone) {
            for (const auto& m : c.kinds[kind].camera_mult) c.camera.regions[m.first].regrouped = true;
            for (const auto& m : c.kinds[kind].shadow_mult) c.shadow.regions[m.first].regrouped = true;
            c.key_ranges_dirty = true;
        }
        if (c.slot_cell[s] == cell) return;
        left.emplace_back(c.slot_cell[s], s);
        joined.emplace_back(cell, s);
        c.slot_cell[s] = cell;
        c.slot_out[s] = cell != kNone && c.range_cells[cell].out ? 1 : 0;
        c.pick_marks.set(s);
        c.caster_marks.set(s);
        c.decide_dirty = true;
        ++c.slots_seated;
    });
    seat([&](std::uint32_t cell) -> std::vector<std::uint32_t>& { return cell == kNone ? c.range_free_slots : c.range_cells[cell].slots; });
    std::sort(cells.begin(), cells.end());
    cells.erase(std::unique(cells.begin(), cells.end()), cells.end());
    for (const std::uint32_t cell : cells) {
        CullState::RangeCell& rc = c.range_cells[cell];
        if (rc.groups.empty()) {
            c.range_cell_ids.erase(rc.key);
            rc = {};
            c.free_cells.push_back(cell);
            continue;
        }
        rc.box = kEmptyBox;
        rc.factor = 0;
        rc.words_out = rc.leaves = rc.left = false;
        for (const std::uint32_t g : rc.groups) {
            expand_point(rc.box, c.range_groups[g].point);
            rc.factor = std::max(rc.factor, c.range_groups[g].factor);
            rc.leaves = rc.leaves || c.range_groups[g].leaves;
        }
    }
}

// Once a frame with the culling camera: the range cells out of range, the slots every pass decides, the picks of the groups in range.
void Renderer::cull_ranges(const RenderSettings& settings) {
    const core::ScopedZone zone("range-cells", "renderer");
    CullState& c = *cull_;
    const std::uint32_t slots = static_cast<std::uint32_t>(c.records.size());
    const std::uint32_t groups = static_cast<std::uint32_t>(c.groups.size());
    ++c.range_pass;
    if (history()) fade_stands_ = std::exchange(fade_time_, settings.time_seconds) == settings.time_seconds ? fade_stands_ + 1 : 0;
    if (c.range_dirty) {
        // the groups' cells and slots; a member at a level past its group's levels draws while the group picks none, so its group keeps no range
        std::vector<std::uint8_t> free(groups, 0);
        for (std::uint32_t g = 0; g < groups; ++g) free[g] = c.range_groups[g].factor < 0 ? 1 : 0;
        for (std::uint32_t s = 0; s < slots; ++s) {
            const cull::Record& r = c.records[s];
            if ((r.flags & cull::kLive) != 0 && r.group < groups && r.group_level >= c.range_groups[r.group].levels) free[r.group] = 1;
        }
        c.range_cells.clear();
        c.range_cell_ids.clear();
        c.free_cells.clear();
        c.range_free_groups.clear();
        c.range_free_slots.clear();
        for (std::uint32_t g = 0; g < groups; ++g) {
            CullState::RangeGroup& rg = c.range_groups[g];
            rg.cell = kNone;
            rg.listed = c.groups[g] != 0 && free[g] != 0;
            if (rg.listed) c.range_free_groups.push_back(g);
            if (free[g] != 0) continue;
            const auto [it, added] = c.range_cell_ids.try_emplace(range_cell_key(rg.point), static_cast<std::uint32_t>(c.range_cells.size()));
            if (added) c.range_cells.emplace_back().key = it->first;
            CullState::RangeCell& cell = c.range_cells[it->second];
            rg.cell = it->second;
            cell.groups.push_back(g);
            expand_point(cell.box, rg.point);
            cell.factor = std::max(cell.factor, rg.factor);
            cell.leaves = cell.leaves || rg.leaves;
        }
        for (std::uint32_t s = 0; s < slots; ++s) {
            const std::uint32_t g = c.records[s].group;
            c.slot_cell[s] = g < groups ? c.range_groups[g].cell : kNone;
            (c.slot_cell[s] != kNone ? c.range_cells[c.slot_cell[s]].slots : c.range_free_slots).push_back(s);
        }
        c.slots_seated += slots;
        c.slot_out.assign(slots, 0);
        c.range_widened = 0;
        c.range_dirty = false;
        c.decide_dirty = true;
        ++c.range_builds;
        c.key_ranges_dirty = c.key_ranges_all = true;
        c.casters_dirty = true;
    } else if (c.seats_dirty) cull_seats();
    core::counter("range-slots-seated", "renderer", static_cast<std::int64_t>(c.slots_seated));
    // per group and level the layers its casters are on, and the members a far-field proxy can stand for
    const bool group_levels = settings.shadow_lod_groups && settings.shadow_lod_threshold > 0;
    const auto count = [&](std::uint32_t s) {
        const cull::Record& r = c.records[s];
        c.group_cell_slots.put(s, r.group < groups && r.cell != kNone && (r.flags & cull::kLive) != 0);
        if (r.group < groups && r.group_level < cull::kGroupLevels && (r.flags & (cull::kLive | cull::kCaster | cull::kCoverOnly)) == (cull::kLive | cull::kCaster)) c.group_casters[static_cast<std::size_t>(r.group) * cull::kGroupLevels + r.group_level] |= r.layers;
    };
    if (!group_levels) c.casters_dirty = true;  // made when a view asks for them
    else if (c.casters_dirty) {
        c.group_casters.assign(static_cast<std::size_t>(groups) * cull::kGroupLevels, 0u);
        c.group_cell_slots.none();
        for (std::uint32_t s = 0; s < slots; ++s) count(s);
        c.casters_dirty = false;
    } else if (c.seats_dirty) {
        c.group_casters.resize(static_cast<std::size_t>(groups) * cull::kGroupLevels, 0u);
        c.group_marks.each([&](std::uint32_t g) { std::fill_n(c.group_casters.data() + std::size_t{g} * cull::kGroupLevels, cull::kGroupLevels, 0u); });
        c.seat_marks.each([&](std::uint32_t s) { if (s < slots) count(s); });
    }
    if (std::exchange(c.seats_dirty, false)) { c.group_marks.none(); c.seat_marks.none(); }
    if (c.key_ranges_dirty) {
        // per key the reference points and largest range of its members' groups; a member outside a ranged group keeps the key in range
        auto walk = [&](CullSegment& sg, std::vector<CullState::KeyRange>& out) {
            out.resize(sg.regions.size());
            for (std::size_t k = 0; k < sg.regions.size(); ++k) {
                CullRegion& g = sg.regions[k];
                if (!c.key_ranges_all && !g.regrouped) continue;
                g.regrouped = false;
                g.ungrouped = 0;
                CullState::KeyRange& kr = out[k];
                kr = CullState::KeyRange{};
                for (std::uint32_t i = 0; i < g.high; ++i) {
                    const std::uint32_t s = sg.owners[g.start * 32 + i] & kVisibleIndex;
                    if (s >= slots) continue;
                    const std::uint32_t grp = c.records[s].group;
                    if (grp == kNone) { ++g.ungrouped; continue; }
                    if (kr.factor < 0 || grp >= groups || c.range_groups[grp].cell == kNone) { kr.factor = -1; continue; }
                    expand_point(kr.box, c.range_groups[grp].point);
                    kr.factor = std::max(kr.factor, c.range_groups[grp].factor);
                }
            }
        };
        walk(c.camera, c.camera_ranges);
        walk(c.shadow, c.shadow_ranges);
        c.key_ranges_dirty = c.key_ranges_all = false;
    }
    // the cells past range: every group in one picks no level, measured as pick_group measures, with a margin of 2^-10 over its rounding
    const schema::Vec3 eye = camera_.world.transform_point({0, 0, 0});
    const float tan_half = static_cast<float>(core::detmath::tan(static_cast<double>(camera_.camera.fov * 3.14159265f / 360)));
    c.range_eye[0] = eye.x; c.range_eye[1] = eye.y; c.range_eye[2] = eye.z;
    const schema::Vec3 held = level_eye(eye);
    const float dx = eye.x - held.x, dy = eye.y - held.y, dz = eye.z - held.z;
    c.range_sway = std::sqrt((dx * dx + dy * dy) + dz * dz);
    c.range_tan = tan_half;
    c.range_reach = std::pow(2.0f, settings.lod_bias) * 1.0009765625f;
    c.range_ortho = camera_.camera.orthographic;
    c.range_out_slots = c.range_out_cells = 0;
    c.group_fades = false;
    stats_.lod_group_picks = static_cast<std::uint32_t>(c.range_free_groups.size());
    stats_.lod_fallback_searches = 0;
    const auto write = [&](std::uint32_t g, const GroupPick& p) {
        std::uint32_t* w = c.group_words.data() + static_cast<std::size_t>(g) * cull::kGroupWords;
        w[0] = p.level; w[1] = p.other; w[2] = fbits(p.fade); w[3] = 1u;
        if (group_levels && (c.partial_groups.empty() || !c.partial_groups.contains(c.groups[g]))) for (std::uint32_t l = 0; l < cull::kGroupLevels; ++l) if ((c.group_casters[static_cast<std::size_t>(g) * cull::kGroupLevels + l] & camera_.camera.layers) != 0) w[3] |= 1u << (cull::kGroupCasters + l);
        if (settings.triangle_budget != 0 && triangle_frame_.heroes.contains(c.groups[g])) w[3] |= cull::kKeepLevel;
        c.group_fades = c.group_fades || p.other != kNone;
    };
    const std::vector<ExtractedLodGroup>& extracted = extractor_.lod_groups;
    const auto pick = [&](std::uint32_t source) { return pick_group(extracted[source], settings, eye, tan_half); };
    // A group can leave before the other groups in its cell.
    const auto hold_keys = [&](const CullState::RangeCell& cell) {
        for (const std::uint32_t s : cell.slots) {
            const std::uint32_t g = c.records[s].group;
            if (c.group_words[static_cast<std::size_t>(g) * cull::kGroupWords + 1] == kNone) continue;
            const std::uint32_t kind = s < c.slot_kind.size() ? c.slot_kind[s] : kNone;
            if (kind == kNone) continue;
            for (const auto& m : c.kinds[kind].camera_mult) if (m.first < c.camera_ranges.size()) c.camera_ranges[m.first].leaving = c.range_pass;
            for (const auto& m : c.kinds[kind].shadow_mult) if (m.first < c.shadow_ranges.size()) c.shadow_ranges[m.first].leaving = c.range_pass;
        }
    };
    for (CullState::RangeCell& cell : c.range_cells) {
        if (cell.groups.empty()) continue;
        const bool was = cell.out;
        cell.out = !c.range_ortho && c.range_out(cell.box, cell.factor);
        if (!cell.out) cell.left = cell.left && !history();
        if (!cell.out || (cell.leaves && !cell.left && settings.lod_cross_fade)) {
            stats_.lod_group_picks += static_cast<std::uint32_t>(cell.groups.size());
            bool leaving = false;
            for (const std::uint32_t g : cell.groups) {
                const CullState::RangeGroup& rg = c.range_groups[g];
                const GroupPick p = pick(rg.source);
                write(g, p);
                leaving = leaving || (p.other != kNone && rg.leaves);
            }
            cell.words_out = false;
            if (leaving) hold_keys(cell);
            if (cell.out) {
                cell.out = !leaving;
                cell.left = cell.out && history();
            }
        }
        if (cell.out != was) { for (const std::uint32_t s : cell.slots) c.slot_out[s] = cell.out ? 1 : 0; c.decide_dirty = true; }
        if (cell.out) {
            ++c.range_out_cells;
            c.range_out_slots += static_cast<std::uint32_t>(cell.slots.size());
            if (!cell.words_out) for (const std::uint32_t g : cell.groups) write(g, GroupPick{kNone, kNone, 0.0f});
            cell.words_out = true;
        }
    }
    for (const std::uint32_t g : c.range_free_groups) {
        const std::uint32_t src = c.range_groups[g].source;
        if (src < extracted.size()) write(g, pick(src));
    }
    // Keep the camera's group choice while a proxy replaces or fades any member.
    if (group_levels) c.group_cell_slots.each([&](std::uint32_t slot) {
        const cull::Record& r = c.records[slot];
        if (r.cell >= hlod_cells_.size()) return;
        const HlodState state = hlod_cells_[r.cell].state;
        if (state == HlodState::Proxy || state == HlodState::Fading)
            c.group_words[static_cast<std::size_t>(r.group) * cull::kGroupWords + 3] &= ~(((1u << cull::kGroupLevels) - 1u) << cull::kGroupCasters);
    });
    if (c.decide_dirty) {
        c.decisions.remap = true;
        c.decide.assign(c.range_free_slots.begin(), c.range_free_slots.end());
        for (const CullState::RangeCell& cell : c.range_cells) if (!cell.out) c.decide.insert(c.decide.end(), cell.slots.begin(), cell.slots.end());
        c.decide_dirty = false;
    }
    stats_.range_culled = c.range_out_slots;
    stats_.range_cells = static_cast<std::uint32_t>(c.range_cells.size() - c.free_cells.size());
    stats_.range_cells_out = c.range_out_cells;
}

// The frame words: the camera, the cells, the groups, the CPU's picks; then the stage this camera takes.
std::uint64_t Renderer::cull_binding_reach() const noexcept {
    // A test can narrow just the instance binding below the compute stage's minimum.
    return std::min(device_.capabilities().max_storage_range, std::max<std::uint64_t>(store_reach(), 128ull << 20));
}

// Decisions read positions and groups, the other kernels read owners and keys from a separate binding of the same buffer.
bool Renderer::CullState::plan_tables(std::uint64_t reach) {
    const std::array<std::uint64_t, kRegions> sizes{tables.size(), group_info.size(), camera.owners.size(), shadow.owners.size(), camera.word_key.size(), shadow.word_key.size(),
                                                  camera_keys.size() * cull::kKeyWords, shadow_keys.size() * cull::kKeyWords};
    if ((sizes[kRTables] + sizes[kRGroups]) * 4 > reach) return false;
    for (std::size_t g = 0; g < sizes.size(); ++g) relayout = relayout || sizes[g] > region_cap[g];
    if (!relayout) return true;
    for (bool compact : {false, true}) {
        std::uint64_t at = 0;
        for (std::size_t g = 0; g < sizes.size(); ++g) {
            const auto n = std::max<std::uint64_t>(sizes[g], 256);
            region_at[g] = static_cast<std::uint32_t>(at);
            region_cap[g] = static_cast<std::uint32_t>(compact ? (n + 255) & ~255ull : std::bit_ceil(n));
            at += region_cap[g];
        }
        if (std::max<std::uint64_t>(region_at[kRCamOwners], at - region_at[kRCamOwners]) * 4 <= reach) return true;
    }
    return false;
}

bool Renderer::CullState::work_fits(std::uint64_t reach, std::uint64_t view_count) const noexcept {
    const std::uint64_t total = camera.words + view_count * shadow.words;
    const auto blocks = (total + cull::kBlockWords - 1) / cull::kBlockWords;
    const auto words = total * 2 + blocks + 2 + (camera.words + shadow.words) * 32ull +
                       records.size() * (1 + cull::kDecideWords) + (records.size() + 1023) / 1024 * cull::kTallyWords;
    return words * 4 <= reach && (camera_keys.size() + view_count * shadow_keys.size()) * 20 <= reach;
}

void Renderer::cull_frame(const RenderSettings& settings, const Mat4& view_projection) {
    CullState& c = *cull_;
    const std::size_t n = extracted_.size();
    const std::uint32_t slots = static_cast<std::uint32_t>(c.sources.size());
    c.frame.assign(cull::kFHeader, 0u);
    const Frustum frustum = Frustum::from(view_projection);
    for (int p = 0; p < 6; ++p) for (int k = 0; k < 4; ++k) c.frame[cull::kFPlanes + static_cast<std::uint32_t>(p * 4 + k)] = fbits(frustum.planes[p][k]);
    const schema::Vec3 eye = camera_.world.transform_point({0, 0, 0});
    c.frame[cull::kFEye] = fbits(eye.x); c.frame[cull::kFEye + 1] = fbits(eye.y); c.frame[cull::kFEye + 2] = fbits(eye.z);
    const schema::Vec3 held = level_eye(eye);
    if (history()) { level_eye_ = held; level_eye_held_ = true; }
    c.frame[cull::kFLevelEye] = fbits(held.x); c.frame[cull::kFLevelEye + 1] = fbits(held.y); c.frame[cull::kFLevelEye + 2] = fbits(held.z);
    const float t = static_cast<float>(core::detmath::tan(static_cast<double>(camera_.camera.fov * 3.14159265f / 180 / 2)));
    const float per_view = 1.0f / mesh_lod_scale(settings);
    c.frame[cull::kFTan2] = fbits((t * per_view) * (t * per_view));
    c.frame[cull::kFOrtho2] = fbits((camera_.camera.ortho_size * per_view) * (camera_.camera.ortho_size * per_view));
    c.frame[cull::kFImpostorScale] = fbits(impostor_lod_scale(settings));
    const float group_bias = std::pow(2.0f, settings.lod_bias);
    c.frame[cull::kFGroupBias2] = fbits(group_bias * group_bias);
    c.frame[cull::kFFlags] = (camera_.camera.orthographic ? cull::kOrtho : 0u) | (settings.frustum_culling ? cull::kFrustum : 0u) | (settings.lod_cross_fade ? cull::kCrossFade : 0u) | (settings.impostor_cross_fade ? cull::kImpostorCrossFade : 0u);
    c.shadow_threshold = settings.shadow_lod_threshold;
    if (c.shadow_threshold > 0) c.frame[cull::kFFlags] |= cull::kShadowLevels | (settings.shadow_lod_groups ? cull::kShadowGroups : 0u);
    c.frame[cull::kFLayers] = camera_.camera.layers;
    c.frame[cull::kFSlots] = slots;
    c.frame[cull::kFTableWords] = static_cast<std::uint32_t>(c.tables.size());
    c.frame[cull::kFCamWords] = c.camera_words;
    c.frame[cull::kFShWords] = c.shadow_words;
    c.frame[cull::kFCamKeys] = static_cast<std::uint32_t>(c.camera_keys.size());
    c.frame[cull::kFShKeys] = static_cast<std::uint32_t>(c.shadow_keys.size());
    c.frame[cull::kFCamEntries] = c.camera.entries;
    c.frame[cull::kFShEntries] = c.shadow.entries;
    // a fading key is reached only by a cross-fade, a fading cell or group, or an Animate pick that fades
    bool fades = settings.lod_cross_fade;
    c.frame[cull::kFCells] = static_cast<std::uint32_t>(hlod_cells_.size());
    c.frame[cull::kFCellsAt] = static_cast<std::uint32_t>(c.frame.size());
    for (const HlodCell& cell : hlod_cells_) {
        c.frame.push_back(cell.state == HlodState::Proxy ? cull::kCellProxy : cell.state == HlodState::Fading ? cull::kCellFading : cull::kCellSources);
        c.frame.push_back(fbits(cell.fade));
        fades = fades || cell.state == HlodState::Fading;
    }
    triangle_frame_.prepared = false;
    if (settings.triangle_budget != 0) price_camera(settings, view_projection);
    const float error = settings.triangle_budget != 0 ? level_error(triangle_frame_.step) : 1.0f;
    c.frame[cull::kFError2] = fbits(error * error);
    cull_ranges(settings);
    c.frame[cull::kFGroups] = static_cast<std::uint32_t>(c.groups.size());
    c.frame[cull::kFGroupsAt] = static_cast<std::uint32_t>(c.frame.size());
    c.frame.insert(c.frame.end(), c.group_words.begin(), c.group_words.end());
    fades = fades || c.group_fades;
    if (settings.triangle_budget == 0) portal_walk(settings, view_projection, c.frame);
    // Animate Cross-fading keeps its fade states on the CPU: those picks run here in slot order
    c.frame[cull::kFAnimates] = static_cast<std::uint32_t>(c.animate_slots.size());
    c.frame[cull::kFAnimatesAt] = static_cast<std::uint32_t>(c.frame.size());
    c.frame.resize(c.frame.size() + c.animate_slots.size() * cull::kAnimateWords, 0u);
    if (!c.animate_slots.empty()) {
        std::vector<std::uint32_t> extracted_of(slots, kNone);
        for (std::size_t i = 0; i < n; ++i) if (extracted_[i].part == 0 && extracted_[i].lod_fade_animate && slot_of_[i] < slots) extracted_of[slot_of_[i]] = static_cast<std::uint32_t>(i);
        for (std::size_t a = 0; a < c.animate_slots.size(); ++a) {
            const std::uint32_t i = extracted_of[c.animate_slots[a]];
            if (i == kNone) continue;
            const ExtractedInstance& e = extracted_[i];
            float fade = 0;
            const auto mb = mesh_binding_.find(e.mesh_key);
            const GpuMesh* m0 = mb != mesh_binding_.end() ? meshes_->mesh(mb->second) : nullptr;
            if (m0 == nullptr || !instance_shows(i, fade)) continue;
            const LodPick p = pick_lod(*m0, e, settings);
            const cull::Record& r = c.records[c.animate_slots[a]];
            if (e.lod_group != 0 && history() && !group_member(e, fade) && camera_sees(c.frame.data(), r)) { lod_fade_states_.erase(e.entity.id()); continue; }
            const std::uint32_t at = c.frame[cull::kFAnimatesAt] + static_cast<std::uint32_t>(a) * cull::kAnimateWords;
            c.frame[at] = p.lod; c.frame[at + 1] = p.other; c.frame[at + 2] = fbits(p.fade); c.frame[at + 3] = (p.levels & 0xFFFFu) | 0x80000000u;
            fades = fades || p.other != kNone;
        }
    }
    c.fades = fades;
    const bool show = settings.debug_view == kLodDebugView && (c.partial_meshes != 0 || !c.partial_groups.empty());
    if (show || c.showing_choices) show_lod_choices(show);
    if (history()) std::erase_if(lod_fade_states_, [&](const auto& kv) { return kv.second.seen != pick_stamp_; });
    // the path: Auto takes the CPU stage (no measured scene draws its frame faster on the GPU stage), Gpu where the device has it and the draws are indirect
    const CullStage stage = settings.cull_stage;
    const auto reach = cull_binding_reach();
    const bool fits = stage == CullStage::Gpu && static_cast<std::uint64_t>(slots) * sizeof(cull::Record) <= reach &&
                      c.work_fits(reach, 0) && c.plan_tables(reach);
    CullState::Camera& cam = c.cameras[c.camera_id];
    cam.frame = frame_;
    if (takes_gpu_cull(settings) && !c.build.done()) {
        const bool warming = warming_;
        warming_ = true;  // made before recording, as the buckets' pipelines are
        cull_build();
        warming_ = warming;
    }
    c.gpu = c.build.done() && c.ready && settings.indirect && !capturing_ && fits && stage == CullStage::Gpu;
    // a camera that changed stages drops its counts in flight: they belong to the other stage's frames
    if (c.gpu != cam.gpu) for (CullState::Late& lt : cam.late) lt.pending = false;
    cam.gpu = c.gpu;
    c.runs = c.gpu && settings.draw_count && device_.capabilities().draw_count;
    stats_.gpu_cull = c.gpu;
    cam.applied = {};
    cam.submitted = kNone;
    // the slots of frames already submitted ask for their counts; a slot is read on its turn once the device answered
    for (CullState::Late& lt : cam.late) if (lt.pending && lt.done && lt.done->load(std::memory_order_acquire)) lt.read.ask(device_, lt.buffer);
    if (!capturing_ && !cam.late.empty() && cam.late[frame_ % cam.late.size()].pending) {
        CullState::Late& lt = cam.late[frame_ % cam.late.size()];
        // a dropped graph's slot holds no counts
        const bool ran = lt.done && lt.done->load(std::memory_order_acquire);
        if (ran && lt.read.ready(device_)) { cam.applied = cull_counts(c.camera_id, frame_ % cam.late.size()); cull_apply(cam.applied, true); }
        if (!ran || !lt.read.open(device_)) { lt.pending = false; lt.read.clear(); }
    }
    // cameras that stopped rendering give their readback buffers back
    for (auto it = c.cameras.begin(); it != c.cameras.end();) {
        if (frame_ - it->second.frame <= 256) { ++it; continue; }
        for (CullState::Late& lt : it->second.late) if (lt.buffer.valid()) device_.destroy(lt.buffer);
        it = c.cameras.erase(it);
    }
    stats_.cull_rebuilds = c.rebuilds;
    stats_.cull_placed = c.placed;
    stats_.cull_rebuild_ms = c.rebuild_ms;
}

// ---- the camera's lists

// Chunks that share a primitive zero must pick and count it together.
void CameraDecisions::map_chunks(std::span<const std::uint32_t> slots, std::span<const std::uint32_t> owners) {
    chunk_of.assign(owners.size(), kNone);
    for (std::size_t i = 0; i < chunks.size(); ++i) chunks[i].group = static_cast<std::uint32_t>(i);
    for (std::size_t i = 0; i < slots.size(); ++i) chunk_of[slots[i]] = static_cast<std::uint32_t>(i / kCullChunk);
    const auto root = [&](std::uint32_t i) {
        while (chunks[i].group != i) {
            chunks[i].group = chunks[chunks[i].group].group;
            i = chunks[i].group;
        }
        return i;
    };
    for (const auto slot : slots) {
        const auto owner = owners[slot];
        if (owner >= owners.size() || owner == slot) continue;
        auto& first = chunk_of[owner];
        if (first == kNone) first = chunk_of[slot];  // primitive zero outside the range
        if (first == chunk_of[slot]) continue;
        const auto other = root(chunk_of[slot]);
        chunks[other].group = root(first);
    }
    for (auto& ch : chunks) ch.group = root(ch.group);
}

void Renderer::CullState::decide_camera(RenderStats& stats) {
    auto& d = decisions;
    const auto& candidates = gpu ? cpu_slots : decide;
    const auto slots = frame[cull::kFSlots];
    const std::size_t count = candidates.size(), chunk_count = (count + kCullChunk - 1) / kCullChunk;
    const bool all = gpu || d.remap || d.previous != frame;
    d.chunks.resize(chunk_count);
    if (!gpu && d.remap) d.map_chunks(candidates, part_owner);
    d.remap = gpu;
    if (all && !gpu) d.previous = frame;
    d.work.clear();
    d.decided = 0;
    for (std::size_t i = 0; i < chunk_count; ++i) {
        if (!all && !d.chunks[d.chunks[i].group].dirty) continue;
        d.work.push_back(static_cast<std::uint32_t>(i));
        d.decided += static_cast<std::uint32_t>(std::min(kCullChunk, count - i * kCullChunk));
    }
    core::counter("cull-camera-decided", "renderer", d.decided);
    const bool clear = d.work.size() == chunk_count;
    if (clear) d.bits.assign(camera_words, 0u);
    camera_fades.resize(static_cast<std::size_t>(camera_words) * 32);
    if (!d.work.empty()) counted.assign(slots, 0);
    core::ZoneSequence part("cull-camera-jobs", "renderer");
    cull_jobs("cull-camera-chunk", d.work.size(), [&](std::size_t first, std::size_t last) {
        for (std::size_t j = first; j < last; ++j) {
            const std::size_t ci = d.work[j];
            CameraDecisions::Chunk& ch = d.chunks[ci];
            ch.dirty = false;
            // Other chunks can own other bits of the same word.
            if (!clear) for (const auto pos : ch.positions)
                std::atomic_ref<std::uint32_t>(d.bits[pos >> 5]).fetch_and(~(1u << (pos & 31)), std::memory_order_relaxed);
            ch.positions.clear();
            ch.histogram.clear();
            CameraDecisions::Counts& st = ch.counts;
            st = {};
            for (std::size_t k = ci * kCullChunk, end = std::min(count, k + kCullChunk); k < end; ++k) {
                const std::uint32_t slot = candidates[k];
                if (slot >= slots) continue;
                cull::CameraOut out;
                cull::decide_camera(frame.data(), tables.data(), records.data(), slot, out);
                st.hlod_culled += out.hlod_culled ? 1u : 0u;
                st.box_culled += out.box_culled ? 1u : 0u;
                st.portal_culled += out.portal_culled ? 1u : 0u;
                if (!out.visible) continue;
                st.impostors += out.impostors;
                for (std::uint32_t e = 0; e < out.count; ++e) {
                    const std::uint32_t pos = out.entries[e].pos;
                    if (pos >= camera_words * 32u) continue;
                    ch.positions.push_back(pos);
                    set_bit(d.bits, pos >> 5, pos & 31);
                    camera_fades[pos] = out.entries[e].fade;
                }
                const std::uint32_t p0 = records[slot].part0 < slots ? records[slot].part0 : slot;
                if (std::atomic_ref<std::uint8_t>(counted[p0]).exchange(1, std::memory_order_relaxed) != 0) continue;
                if (ch.histogram.size() <= out.lod) ch.histogram.resize(out.lod + 1, 0);
                ++ch.histogram[out.lod]; ++st.visible;
                if (out.fading) ++st.fading;
                if ((records[slot].flags & cull::kDrawn) != 0) ++st.drawn;
            }
        }
    });
    part.next("cull-camera-counts");
    for (const CameraDecisions::Chunk& ch : d.chunks) {
        const CameraDecisions::Counts& st = ch.counts;
        stats.hlod_culled_sources += st.hlod_culled; stats.box_culled += st.box_culled; stats.portal_instances_culled += st.portal_culled; stats.impostors += st.impostors;
        stats.visible += st.visible; stats.lod_fading += st.fading; stats.drawn_instances += st.drawn;
        if (stats.lod_histogram.size() < ch.histogram.size()) stats.lod_histogram.resize(ch.histogram.size(), 0);
        for (std::size_t l = 0; l < ch.histogram.size(); ++l) stats.lod_histogram[l] += ch.histogram[l];
    }
}

void Renderer::cull_camera(const RenderSettings& settings, const Mat4& view, std::uint32_t lit_frame, bool low_profile) {
    CullState& c = *cull_;
    const std::uint32_t entry_bits = (motion() ? 0u : kVisibleNoMotion) | (capturing_ ? kVisibleNoProbe : 0u);
    c.frame[cull::kFEntryBits] = entry_bits;
    if (c.gpu) c.frame[cull::kFFlags] |= cull::kGpuCamera;
    c.decide_camera(stats_);
    const core::ScopedZone gather("cull-camera-lists", "renderer");
    // the CPU's lists: per key its entries in position order, the keys behind each other in the order of their ids
    const std::uint32_t* owners = c.camera.owners.data();
    // a sprite's entry is a unit of the transparent order (manual 46): its row of the extract by slot, read for its key's fields
    sprite_units_.clear();
    if (extractor_.sprite_rows_extracted != 0) {
        if (sprite_slot_row_.size() < store_.size()) sprite_slot_row_.resize(store_.size(), kNone);
        const std::size_t end = std::min<std::size_t>(extracted_.size(), std::size_t{extractor_.sprite_first} + extractor_.sprite_rows_extracted);
        for (std::size_t i = extractor_.sprite_first; i < end && i < slot_of_.size(); ++i) if (slot_of_[i] < sprite_slot_row_.size()) sprite_slot_row_[slot_of_[i]] = static_cast<std::uint32_t>(i);
    }
    for (std::uint32_t k = 0; k < c.camera_keys.size(); ++k) {
        const CullRegion& g = c.camera.regions[k];
        if (g.high == 0 || (c.gpu && c.camera_cpu[k] == 0)) continue;
        const std::uint32_t key_program = material_program(materials_->shader_of(c.camera_keys[k].material));
        if (c.camera_keys[k].outline == 0 && extractor_.sprite_rows_extracted != 0 && (key_program == kSpriteProgram || key_program == kSpriteMaskProgram) && materials_->transparent(c.camera_keys[k].material)) {
            const GpuMaterial* rec = materials_->record(c.camera_keys[k].material);
            const std::uint32_t queue = rec != nullptr && rec->queue != 0 ? rec->queue : 3000u;
            for (std::uint32_t w = g.start; w < g.start + g.words; ++w) {
                std::uint32_t bits = c.decisions.bits[w];
                while (bits != 0) {
                    const std::uint32_t p = w * 32 + static_cast<std::uint32_t>(std::countr_zero(bits));
                    bits &= bits - 1;
                    const std::uint32_t slot = owners[p] & kVisibleIndex;
                    SpriteUnit u;
                    u.camera_key = k;
                    u.entry = {owners[p] | entry_bits, fbits(c.camera_fades[p])};
                    u.key.queue = static_cast<std::uint16_t>(std::min(queue, 65535u));
                    u.key.cls = 3;
                    // without its extract row a sprite still keys uniquely: by its slot's entity, else the slot itself
                    u.key.value = slot < store_entity_.size() && store_entity_[slot] != 0 ? store_entity_[slot] : (std::uint64_t{1} << 63) | slot;
                    const cull::Record& r = c.records[slot];
                    u.point = schema::Vec3{r.centre[0], r.centre[1], r.centre[2]};
                    const std::uint32_t row = slot < sprite_slot_row_.size() ? sprite_slot_row_[slot] : kNone;
                    if (row < extracted_.size() && extracted_[row].sprite_entry != 0 && extracted_[row].sprite_entry <= extractor_.sprites.size()) {
                        const ExtractedInstance& e = extracted_[row];
                        const SpriteExtract& x = extractor_.sprites[e.sprite_entry - 1];
                        u.layer = e.sorting_layer;
                        u.key.order = static_cast<std::uint16_t>(static_cast<std::int32_t>(e.order_in_layer) + 32768);
                        u.key.material = e.material_key;
                        u.key.atlas = x.page;
                        u.key.mesh = e.mesh_key;
                        u.key.stencil = x.interaction;
                        u.key.value = e.entity.id();
                        u.group = e.sorting_group <= extractor_.sorting_groups.size() ? e.sorting_group : 0u;
                        u.sprite = e.sprite_entry - 1;
                        if (x.sort_point == static_cast<std::uint8_t>(SpriteSortPoint::Pivot) && slot < store_.size()) {
                            Mat4 world;
                            std::memcpy(world.m, store_[slot].world, 64);
                            u.point = world.transform_point(schema::Vec3{x.pivot[0], x.pivot[1], 0.0f});
                        }
                    }
                    sprite_units_.push_back(u);
                }
            }
            continue;
        }
        const std::uint32_t first = static_cast<std::uint32_t>(visible_.size());
        for (std::uint32_t w = g.start; w < g.start + g.words; ++w) {
            std::uint32_t bits = c.decisions.bits[w];
            while (bits != 0) {
                const std::uint32_t p = w * 32 + static_cast<std::uint32_t>(std::countr_zero(bits));
                bits &= bits - 1;
                visible_.push_back({owners[p] | entry_bits, fbits(c.camera_fades[p])});
            }
        }
        const std::uint32_t n = static_cast<std::uint32_t>(visible_.size()) - first;
        if (n == 0) continue;
        const CullCameraKey& key = c.camera_keys[k];
        Bucket b = instance_bucket(key.material, key.mesh, key.lod, key.outline != 0, key.fading != 0, key.flipped != 0, settings, lit_frame, low_profile);
        b.cull_key = k;
        b.store_first = key.store_first;
        b.first_instance = first;
        b.instance_count = n;
        if (b.transparent) {
            const CullSortGroup& sg = c.sort_groups[key.sort_group < c.sort_groups.size() ? key.sort_group : 0];
            b.sorting_layer = sg.layer; b.order_in_layer = sg.order; b.sorting_group = sg.group;
            if (sprite_settings_.transparency_sort == TransparencySort::Default || sprite_settings_.transparency_sort == TransparencySort::Orthographic) {
                float depth_sum = 0;
                for (std::uint32_t m = 0; m < n; ++m) {
                    const cull::Record& r = c.records[visible_[first + m][0] & kVisibleIndex];
                    depth_sum += -view.transform_point({r.centre[0], r.centre[1], r.centre[2]}).z;
                }
                b.depth = depth_sum / static_cast<float>(n);
            } else {
                // the other metrics measure the instances' mean centre
                double sum[3] = {0, 0, 0};
                for (std::uint32_t m = 0; m < n; ++m) {
                    const cull::Record& r = c.records[visible_[first + m][0] & kVisibleIndex];
                    for (int a = 0; a < 3; ++a) sum[a] += static_cast<double>(r.centre[a]);
                }
                const double inv = 1.0 / static_cast<double>(n);
                b.depth = sort_metric(schema::Vec3{static_cast<float>(sum[0] * inv), static_cast<float>(sum[1] * inv), static_cast<float>(sum[2] * inv)}, view);
            }
        }
        buckets_.push_back(std::move(b));
    }
    c.frame_buckets.clear();
    if (c.gpu) cull_gpu_buckets(settings, lit_frame, low_profile);
}

// The GPU stage's camera buckets: all made and sorted when a setting they read changes, else those of the changed keys and materials alone; per frame the keys that can draw.
void Renderer::cull_gpu_buckets(const RenderSettings& settings, std::uint32_t lit_frame, bool low_profile) {
    CullState& c = *cull_;
    std::uint64_t sig = cull_mix(cull_mix(lit_frame, low_profile ? 1u : 0u), c.census_serial);
    sig = cull_mix(cull_mix(cull_mix(sig, static_cast<std::uint64_t>(settings.debug_view)), settings.reflection_probe_blending ? 1u : 0u), cull_mix(cull_mix(settings.impostor_blend ? 1u : 0u, settings.impostor_parallax ? 1u : 0u), settings.impostor_march_steps > 0u ? 1u : 0u));
    sig = cull_mix(cull_mix(cull_mix(sig, static_cast<std::uint64_t>(settings.sh_evaluation)), static_cast<std::uint64_t>(settings.additional_lights)), cull_mix(static_cast<std::uint64_t>(settings.shadow_filter), stencil_active_ ? 1u : 0u));
    sig = cull_mix(sig, bounce_bit(settings) | (settings.shadow_straight_edges ? 1u : 0u));
    const bool all = c.gpu_buckets_dirty || sig != c.gpu_bucket_signature;
    if (all || !c.camera_changes.empty()) {
        const core::ScopedZone zone("cull-buckets", "renderer");
        // the draw counts of these buckets come from the GPU's arguments, late
        const std::uint32_t impostor_draws = stats_.impostor_draws, hlod_draws = stats_.hlod_proxy_draws;
        const std::uint64_t hlod_triangles = stats_.hlod_proxy_triangles;
        const std::uint32_t keys = static_cast<std::uint32_t>(c.camera_keys.size());
        const auto listed = [&](std::uint32_t k) { return c.camera_keys[k].mesh != 0 && c.camera_cpu[k] == 0; };
        const auto make = [&](std::uint32_t k) {
            const CullCameraKey& key = c.camera_keys[k];
            Bucket b = instance_bucket(key.material, key.mesh, key.lod, key.outline != 0, key.fading != 0, key.flipped != 0, settings, lit_frame, low_profile, false);
            b.cull_key = k;
            b.store_first = key.store_first;
            b.gpu_arg = k;
            order_bucket(b);
            c.gpu_buckets[k] = std::move(b);
        };
        const auto before = [&, order = bucket_order(device_.capabilities())](std::uint32_t a, std::uint32_t b) { return order(c.gpu_buckets[a], c.gpu_buckets[b]); };
        c.gpu_buckets.resize(keys);
        if (all) {
            c.gpu_order.clear();
            for (std::uint32_t k = 0; k < keys; ++k) if (listed(k)) { make(k); c.gpu_order.push_back(k); }
            std::stable_sort(c.gpu_order.begin(), c.gpu_order.end(), before);
            c.camera_changes.clear();
        } else {
            std::vector<std::uint8_t> made(keys, 0);
            for (const std::uint32_t k : c.camera_changes) if (listed(k) && std::exchange(made[k], std::uint8_t{1}) == 0) make(k);
            reorder(c.gpu_order, c.camera_changes, keys, listed, before);
        }
        stats_.impostor_draws = impostor_draws; stats_.hlod_proxy_draws = hlod_draws; stats_.hlod_proxy_triangles = hlod_triangles;
        c.gpu_bucket_signature = sig;
        c.gpu_buckets_dirty = false;
    }
    // a key draws nothing when it has no members on the camera's layers, its members' box is outside the frustum, or it fades on a frame without fades
    const bool frustum = (c.frame[cull::kFFlags] & cull::kFrustum) != 0;
    const std::uint32_t* planes = c.frame.data() + cull::kFPlanes;
    for (const std::uint32_t k : c.gpu_order) {
        const CullRegion& g = c.camera.regions[k];
        if (g.members == 0 || g.high == 0 || (g.layers & c.frame[cull::kFLayers]) == 0 || (!c.fades && c.camera_fading[k] != 0)) continue;
        if (frustum && cull::box_outside(planes, g.box.data(), g.box.data() + 3)) continue;
        // every member's group past its range (manual 15, "Range cells")
        if (!c.range_ortho && g.ungrouped == 0 && k < c.camera_ranges.size() && c.key_out(c.camera_ranges[k])) continue;
        if (c.camera_keys[k].flipped != 0) (void)effective_bucket_flipped(c.camera_keys[k].material, true, true);
        c.frame_buckets.push_back(k);
    }
}

// A renderer on the camera's layers may cast: by the keys of the shadow lists, whose members the shadow views take.
bool Renderer::casters_on_layers(std::uint32_t layers) const {
    if (!cull_) return false;
    return std::ranges::any_of(cull_->shadow.regions, [layers](const CullRegion& g) { return g.members != 0 && (g.layers & layers) != 0; });
}

float Renderer::bucket_view_size(const Bucket& b, bool first) {
    if (!cull_ || cull_->frame.size() < cull::kFHeader) return 0;
    CullState& c = *cull_;
    cull::ViewSizes& sizes = c.cameras[c.camera_id].sizes;
    if (first) sizes.begin(c.rebuilds, c.camera_keys.size());
    if (b.procedural || b.cull_key >= c.camera.regions.size()) return 0;  // a vegetation stage's draw has no instance here
    const std::uint32_t* frame = c.frame.data();
    const CullRegion& g = c.camera.regions[b.cull_key];
    const bool impostor = (c.camera_flags[b.cull_key] & cull::kKeyImpostor) != 0;
    if (b.gpu_arg == 0xFFFFFFFFu) {
        const std::uint32_t count = b.first_instance < visible_.size() ? std::min(b.instance_count, static_cast<std::uint32_t>(visible_.size()) - b.first_instance) : 0u;
        return sizes.of({b.cull_key, count, g.box.data(), true, impostor}, frame, c.records, [&](std::uint32_t i) { return visible_[b.first_instance + i][0] & kVisibleIndex; }, [](std::uint32_t, std::uint32_t) { return true; });
    }
    // the GPU picks the instances of this key: those in the frustum whose level is the key's
    const std::uint32_t at = g.start * 32, count = at < c.camera.owners.size() ? std::min(g.high, static_cast<std::uint32_t>(c.camera.owners.size()) - at) : 0u;
    return sizes.of({b.cull_key, count, g.box.data(), impostor, impostor}, frame, c.records, [&](std::uint32_t i) { return c.camera.owners[at + i] & kVisibleIndex; },
                    [&](std::uint32_t i, std::uint32_t slot) { return cull::drawn_at(frame, c.tables.data(), c.records.data(), slot, at + i); });
}

// The sorted CPU buckets and the GPU stage's sorted ones into one draw order.
void Renderer::cull_merge_buckets() {
    if (!cull_ || !cull_->gpu || cull_->frame_buckets.empty()) return;
    CullState& c = *cull_;
    std::vector<Bucket> merged;
    merged.reserve(buckets_.size() + c.frame_buckets.size());
    const BucketOrder order = bucket_order(device_.capabilities());
    std::size_t a = 0;
    for (const std::uint32_t k : c.frame_buckets) {
        const Bucket& g = c.gpu_buckets[k];
        while (a < buckets_.size() && !order(g, buckets_[a])) merged.push_back(std::move(buckets_[a++]));
        merged.push_back(g);
        merged.back().first_instance = c.camera.regions[g.cull_key].list;
    }
    while (a < buckets_.size()) merged.push_back(std::move(buckets_[a++]));
    buckets_.swap(merged);
}

// ---- the shadow views' lists

void Renderer::cull_shadows(std::span<const std::uint32_t> view_words, std::span<const std::uint32_t> drawn, std::size_t views, std::vector<std::uint32_t>& view_counts) {
    CullState& c = *cull_;
    const std::uint32_t slots = c.frame[cull::kFSlots];
    c.views = static_cast<std::uint32_t>(views);
    c.frame[cull::kFViews] = c.views;
    c.frame[cull::kFViewsAt] = static_cast<std::uint32_t>(c.frame.size());
    c.frame.insert(c.frame.end(), view_words.begin(), view_words.end());
    // moving tiles alone take the casters in motion, any other view may take every caster
    const bool movers_alone = std::all_of(drawn.begin(), drawn.end(), [&](std::uint32_t v) { return view_words[static_cast<std::size_t>(v) * cull::kViewWords + cull::kVLayer] == 2; });
    if (triangle_frame_.chosen && !drawn.empty()) {
        const auto price = [&](std::uint32_t slot) {
            if (slot >= slots) return;
            const cull::Record& r = c.records[slot];
            if ((r.flags & (cull::kLive | cull::kCaster)) != (cull::kLive | cull::kCaster) || (r.layers & c.frame[cull::kFLayers]) == 0) return;
            unsigned hits = 0;
            for (const std::uint32_t v : drawn) {
                bool receiver = false;
                const auto* view = view_words.data() + static_cast<std::size_t>(v) * cull::kViewWords;
                if (!cull::view_hits(view, r, (r.flags & cull::kImpostor) != 0, receiver)) continue;
                if (view[cull::kVLines2] != 0 && (r.levels > 1 || r.group < c.groups.size())) price_mesh(slot, true, 1, view);
                else ++hits;
            }
            if (hits != 0) price_mesh(slot, true, hits);
        };
        if (movers_alone) c.movers.each(price);
        else for (std::uint32_t slot = 0; slot < slots; ++slot) price(slot);
        const float error = level_error(triangle_frame_.step);
        c.frame[cull::kFError2] = fbits(error * error);
    }
    const auto reach = cull_binding_reach();
    const bool gpu = c.gpu && views <= cull::kMaxViews && c.work_fits(reach, views);
    stats_.gpu_shadow_cull = gpu && views > 0;
    const std::size_t keys = c.shadow_keys.size();
    view_counts.assign(views * keys, 0);
    if (gpu) {
        // per view a key the GPU draws: members whose box can meet the view and whose groups are in range, a clip variant only where a fade or the material reaches it
        c.frame[cull::kFFlags] |= cull::kGpuShadows;
        std::vector<std::uint8_t> out(keys, 0);
        for (std::size_t k = 0; k < keys && !c.range_ortho; ++k) out[k] = c.shadow.regions[k].ungrouped == 0 && k < c.shadow_ranges.size() && c.key_out(c.shadow_ranges[k]) ? 1 : 0;
        std::vector<std::uint8_t> moves(keys, 0);
        c.movers.each([&](std::uint32_t slot) {
            if (slot < slots && c.slot_kind[slot] != kNone) for (const auto& m : c.kinds[c.slot_kind[slot]].shadow_mult) moves[m.first] = 1;
        });
        for (std::size_t v = 0; v < views; ++v) {
            const std::uint32_t* vw = view_words.data() + v * cull::kViewWords;
            const bool moving_tile = vw[cull::kVLayer] == 2;
            const float ax = cull::fw(vw, cull::kVAnchor), ay = cull::fw(vw, cull::kVAnchor + 1), az = cull::fw(vw, cull::kVAnchor + 2);
            for (std::size_t k = 0; k < keys; ++k) {
                const CullRegion& g = c.shadow.regions[k];
                if (g.members == 0 || g.high == 0 || out[k] != 0 || (moving_tile && moves[k] == 0)) continue;
                if (c.shadow_keys[k].clip && !c.fades && c.shadow_clip_static[k] == 0) continue;
                const float lo[3] = {g.box[0] - ax, g.box[1] - ay, g.box[2] - az}, hi[3] = {g.box[3] - ax, g.box[4] - ay, g.box[5] - az};
                if (cull::box_outside(vw + cull::kVPlanes, lo, hi)) continue;
                view_counts[v * keys + k] = 1;
            }
        }
        return;
    }
    if (drawn.empty()) return;  // the atlas keeps every tile
    const std::size_t seg = c.shadow_words;
    c.bits.assign(seg * views, 0u);
    c.alone_bits.assign(c.shadow_threshold > 0 ? seg * views : 0, 0u);
    c.shadow_fades.resize(seg * 32);
    // the slots the camera decides: a caster past its group's range casts in no view
    if (movers_alone) {
        c.shadow_movers.clear();
        c.movers.each([&](std::uint32_t slot) { if (slot < slots && !cull_slot_out(slot)) c.shadow_movers.push_back(slot); });
    }
    const std::vector<std::uint32_t>& asked = movers_alone ? c.shadow_movers : c.decide;
    stats_.shadow_casters_decided = static_cast<std::uint32_t>(asked.size());
    const std::size_t count = asked.size(), chunk_count = (count + kCullChunk - 1) / kCullChunk;
    std::vector<std::uint32_t> culled(chunk_count, 0);
    const std::uint32_t* frame = c.frame.data();
    const std::uint32_t* tables = c.tables.data();
    const std::uint32_t* infos = c.group_info.data();
    const cull::Record* records = c.records.data();
    const std::uint32_t* vw = view_words.data();
    cull_jobs("shadow-cull-chunk", chunk_count, [&](std::size_t first, std::size_t last) {
        std::vector<std::uint32_t> hits;
        for (std::size_t ci = first; ci < last; ++ci) {
            for (std::size_t k = ci * kCullChunk, end = std::min(count, ci * kCullChunk + kCullChunk); k < end; ++k) {
                const std::uint32_t slot = asked[k];
                if (slot >= slots) continue;
                const cull::Record& r = records[slot];
                if ((r.flags & (cull::kLive | cull::kCaster)) != (cull::kLive | cull::kCaster)) continue;
                cull::ShadowOut out;
                cull::decide_shadow_entries(frame, tables, records, slot, out);
                if (out.count == 0 && !out.own) continue;
                hits.clear();
                for (const std::uint32_t v : drawn) {
                    const std::uint32_t* view = vw + static_cast<std::size_t>(v) * cull::kViewWords;
                    std::uint32_t level = cull::kViewCamera;
                    if (out.count == 0 && (level = cull::view_level(frame, tables, infos, view, r, out)) == cull::kViewNothing) continue;
                    bool receiver = false;
                    if (!cull::view_hits(view, r, out.impostor, receiver)) { if (receiver) ++culled[ci]; continue; }
                    if (out.count != 0) level = cull::view_level(frame, tables, infos, view, r, out);
                    if (level == cull::kViewCamera) { hits.push_back(v); continue; }
                    const std::uint32_t pos = level != cull::kViewNothing ? cull::view_position(frame, tables, r, level - 1) : kNone;
                    if (pos >= c.shadow_words * 32u) continue;
                    set_bit(c.bits, v * seg + (pos >> 5), pos & 31);
                    set_bit(c.alone_bits, v * seg + (pos >> 5), pos & 31);
                }
                if (hits.empty()) continue;
                for (std::uint32_t e = 0; e < out.count; ++e) {
                    const std::uint32_t pos = out.entries[e].pos;
                    if (pos >= c.shadow_words * 32u) continue;
                    c.shadow_fades[pos] = out.entries[e].fade;
                    for (const std::uint32_t v : hits) set_bit(c.bits, v * seg + (pos >> 5), pos & 31);
                }
            }
        }
    });
    for (const std::uint32_t n : culled) stats_.shadow_casters_culled += n;
    for (const std::size_t v : drawn)
        for (std::size_t k = 0; k < keys; ++k) {
            const CullRegion& g = c.shadow.regions[k];
            if (g.high == 0) continue;
            std::uint32_t n = 0;
            for (std::uint32_t w = g.start; w < g.start + g.words; ++w) n += static_cast<std::uint32_t>(std::popcount(c.bits[v * seg + w]));
            view_counts[v * keys + k] = n;
        }
}

// A shadow view's members of one key, appended to the lists in position order: the casters' store slots without motion or probe.
void Renderer::cull_shadow_list(std::size_t view, std::uint32_t key) {
    CullState& c = *cull_;
    const std::size_t seg = c.shadow_words;
    const CullRegion& g = c.shadow.regions[key];
    const std::uint32_t* owners = c.shadow.owners.data();
    for (std::uint32_t w = g.start; w < g.start + g.words; ++w) {
        std::uint32_t bits = c.bits[view * seg + w];
        while (bits != 0) {
            const std::uint32_t p = w * 32 + static_cast<std::uint32_t>(std::countr_zero(bits));
            bits &= bits - 1;
            const bool alone = !c.alone_bits.empty() && ((c.alone_bits[view * seg + w] >> (p & 31)) & 1u) != 0;
            visible_.push_back({owners[p] | kVisibleNoMotion | kVisibleNoProbe, alone ? 0u : fbits(c.shadow_fades[p])});
        }
    }
}

std::uint32_t Renderer::cull_shadow_first(std::size_t view, std::uint32_t key) const noexcept {
    const CullState& c = *cull_;
    return c.camera.entries + static_cast<std::uint32_t>(view) * c.shadow.entries + c.shadow.regions[key].list;
}
rhi::BufferHandle Renderer::cull_args() const noexcept { return cull_ ? cull_->args_buffer : rhi::BufferHandle{}; }
bool Renderer::cull_slot_out(std::uint32_t slot) const noexcept { return cull_ && slot < cull_->slot_out.size() && cull_->slot_out[slot] != 0; }
bool Renderer::cull_camera_draws(std::uint32_t slot) const noexcept {
    return !cull_ || slot >= cull_->sources.size() || (cull_->sources[slot].kind & (kSrcLive | kSrcCamera)) != kSrcLive;
}
// A freed store slot leaves the tables now; with a rebuild pending the rebuild drops it.
void Renderer::cull_forget(std::uint32_t slot) {
    if (!cull_ || slot >= cull_->sources.size()) return;
    CullState& c = *cull_;
    if (!c.rebuild) cull_unplace(slot);
    if (c.sources[slot].lod_group != 0) c.check_groups.push_back(c.sources[slot].lod_group);
    c.forget_users(slot);
    c.sources[slot] = CullSource{};
    if (slot < c.missing_key.size()) c.missing_key[slot] = 0;
    c.mark(slot);
}
std::span<const std::uint32_t> Renderer::cull_shadow_order() const noexcept { return cull_->shadow_order; }
void Renderer::cull_set_moving(std::uint32_t slot, bool moving) {
    if (!cull_ || slot >= cull_->records.size()) return;
    cull::Record& r = cull_->records[slot];
    const std::uint32_t flags = moving ? (r.flags | cull::kMoving) : (r.flags & ~cull::kMoving);
    cull_->movers.put(slot, (flags & (cull::kMoving | cull::kDrawn)) != 0);
    if (flags == r.flags) return;
    if (secondary_) cull_->flipped_movers.push_back(slot);
    r.flags = flags;
    cull_->touch(slot);
}
namespace {
bool pick_in_reach(const ShadowPick& p, const schema::Vec3& centre, float radius) noexcept {
    if (!p.valid) return false;
    const float dx = std::max({p.box.lo.x - centre.x, 0.0f, centre.x - p.box.hi.x}), dy = std::max({p.box.lo.y - centre.y, 0.0f, centre.y - p.box.hi.y}), dz = std::max({p.box.lo.z - centre.z, 0.0f, centre.z - p.box.hi.z});
    return dx * dx + dy * dy + dz * dz <= radius * radius;
}
}  // namespace

// The shadow picks of the casters marked since the last pass, and of those whose pick the camera, a group or a cell changed.
void Renderer::cull_update_picks() {
    const core::ScopedZone zone("shadow-picks", "renderer");
    if (!cull_) return;
    CullState& c = *cull_;
    const std::uint32_t slots = std::min<std::uint32_t>(c.frame.size() > cull::kFSlots ? c.frame[cull::kFSlots] : 0u, static_cast<std::uint32_t>(c.records.size()));
    // a pass that changed every pick leaves no list of that length behind
    if (c.pick_changes.capacity() > 1024 && c.pick_changes.size() * 4 < c.pick_changes.capacity()) std::vector<ShadowPickChange>().swap(c.pick_changes);
    c.pick_changes.clear();
    ++c.pick_pass;
    bool reach_moved = false;
    const auto put = [&](std::uint32_t slot, const ShadowPick& now) {
        ShadowPick& was = c.picks[slot];
        c.picks_resting += (now.valid && !now.out ? 1u : 0u) - (was.valid && !was.out ? 1u : 0u);
        const bool same_box = std::memcmp(&was.box, &now.box, sizeof was.box) == 0;
        const bool local = c.shadow_threshold > 0 && !c.light_digests.empty() && now.valid && !now.out &&
                           (c.pick_framed.has(slot) || (c.records[slot].part0 < slots && c.records[slot].part0 != slot));
        if (was.valid != now.valid || was.hash != now.hash || was.levels != now.levels || !same_box || local) c.pick_changes.push_back({was, now, slot});
        c.pick_reach = std::max(c.pick_reach, now.reach);
        reach_moved = reach_moved || (now.reach < was.reach && was.reach >= c.pick_reach);
        was = now;
    };
    for (std::uint32_t slot = slots; slot < c.picks.size(); ++slot) { put(slot, {}); c.pick_framed.clear(slot); c.pick_marks.clear(slot); }
    c.picks.resize(slots);
    // the frame words a pick reads: the layers for every caster, the rest for the casters with levels, a group or a cell
    const std::uint32_t* f = c.frame.data();
    if (f[cull::kFLayers] != c.pick_layers) { c.pick_layers = f[cull::kFLayers]; c.pick_marks.fill(slots); }
    std::array<std::uint32_t, local_shadows::kPickViews> spans{};
    std::array<std::uint32_t, local_shadows::kPickViews * cull::kViewWords> words;
    const std::size_t views = c.shadow_threshold > 0 ? std::min(shadow_views_.size(), spans.size()) : 0;
    for (std::size_t i = 0; i < views; ++i) {
        std::uint32_t* w = words.data() + i * cull::kViewWords;
        w[cull::kVLines2] = w[cull::kVPoint] = 0;
        shadow_level_words(shadow_views_[i], c.shadow_threshold, w);
        spans[i] = w[cull::kVLines2];
    }
    for (std::size_t i = spans.size(); i < shadow_views_.size(); ++i) shadow_views_[i].camera_levels = true;
    const bool fades = (f[cull::kFFlags] & cull::kCrossFade) != 0;  // only a fade over distance reads the camera's own eye
    const std::uint32_t head[] = {f[cull::kFFlags] & (cull::kOrtho | cull::kCrossFade | cull::kImpostorCrossFade | cull::kShadowLevels | cull::kShadowGroups),
                                  c.shadow_threshold > 0 ? c.rebuilds : 0u, f[cull::kFGroupBias2], f[cull::kFLevelEye], f[cull::kFLevelEye + 1], f[cull::kFLevelEye + 2], f[cull::kFTan2], f[cull::kFOrtho2],
                                  f[cull::kFImpostorScale], f[cull::kFError2], fades ? f[cull::kFEye] : 0u, fades ? f[cull::kFEye + 1] : 0u, fades ? f[cull::kFEye + 2] : 0u};
    const std::span<const std::uint32_t> blocks[] = {head, {f + f[cull::kFCellsAt], f[cull::kFCells] * std::size_t{cull::kCellWords}}, {f + f[cull::kFGroupsAt], f[cull::kFGroups] * std::size_t{cull::kGroupWords}},
                                                     {f + f[cull::kFAnimatesAt], f[cull::kFAnimates] * std::size_t{cull::kAnimateWords}}};
    bool moved = spans != c.pick_spans;
    c.pick_spans = spans;
    for (std::size_t b = 0; b < std::size(blocks); ++b) {
        std::vector<std::uint32_t>& kept = c.pick_words[b];
        if (std::equal(kept.begin(), kept.end(), blocks[b].begin(), blocks[b].end())) continue;
        // a group's words reach its own members alone
        if (b == 2 && !moved && kept.size() <= blocks[b].size()) {
            kept.resize(blocks[b].size(), 0u);
            for (std::size_t g = 0; g * cull::kGroupWords < kept.size(); ++g) {
                const auto now = blocks[b].subspan(g * cull::kGroupWords, cull::kGroupWords);
                if (std::equal(now.begin(), now.end(), kept.begin() + static_cast<std::ptrdiff_t>(g * cull::kGroupWords))) continue;
                for (const std::uint32_t slot : c.group_users.get(c.groups[g])) if (c.pick_framed.has(slot)) c.pick_marks.set(slot);
            }
        } else moved = true;
        kept.assign(blocks[b].begin(), blocks[b].end());
    }
    if (moved) c.pick_framed.each([&](std::uint32_t slot) { c.pick_marks.set(slot); });
    // the range cells that flipped since the last pass; made again, every slot that was out finds its cell anew
    if (c.pick_range_builds != c.range_builds) {
        c.pick_range_builds = c.range_builds;
        for (std::uint32_t slot = 0; slot < slots; ++slot) if (c.picks[slot].out) c.pick_marks.set(slot);
    }
    for (CullState::RangeCell& cell : c.range_cells) {
        if (!history()) break;
        if (cell.out == cell.picks_out) continue;
        cell.picks_out = cell.out;
        for (const std::uint32_t slot : cell.slots) c.pick_marks.set(slot);
    }
    // the parts of a primitive 0 pick by its record
    c.pick_marks.each([&](std::uint32_t slot) {
        for (std::uint32_t part = slot < c.parts.size() ? c.parts[slot].head : kNone; part != kNone; part = c.parts[part].next) c.pick_marks.set(part);
    });
    const auto levels = [&](const cull::Record& r) { return r.lod < c.tables.size() ? c.tables[r.lod] : 0u; };
    std::uint32_t decided = 0;
    c.pick_marks.each([&](std::uint32_t slot) {
        if (slot >= slots) return;
        ++decided;
        const cull::Record& r = c.records[slot];
        ShadowPick p;
        p.out = slot < c.slot_out.size() && c.slot_out[slot] != 0;
        p.valid = (r.flags & (cull::kLive | cull::kCaster)) == (cull::kLive | cull::kCaster) && (r.flags & (cull::kMoving | cull::kDrawn | cull::kCoverOnly)) == 0;
        const cull::Record& r0 = c.records[r.part0 < slots ? r.part0 : slot];
        c.pick_framed.put(slot, p.valid && !p.out && (r.group != kNone || r.cell != kNone || r0.cell != kNone || levels(r) > 1 || levels(r0) > 1 || (r0.flags & (cull::kImpostor | cull::kAnimate)) != 0));
        if (p.valid) {
            p.box = {{r.lo[0], r.lo[1], r.lo[2]}, {r.hi[0], r.hi[1], r.hi[2]}};
            cull::ShadowOut entries;
            if (!p.out) cull::decide_shadow_entries(c.frame.data(), c.tables.data(), c.records.data(), slot, entries);
            // each entry by the key it draws with and its fade: a place in the lists moves as other casters come and go
            std::uint64_t h = cull_mix(0x5u, slot);
            for (std::uint32_t e = 0; e < entries.count; ++e) {
                const std::uint32_t w = entries.entries[e].pos >> 5;
                const std::uint32_t key = w < c.shadow.word_key.size() ? c.shadow.word_key[w] : kNone;
                const std::uint64_t k = key < c.shadow_keys.size() ? CullShadowKeyHash{}(c.shadow_keys[key]) : 0u;
                h = cull_mix(cull_mix(h, k), std::bit_cast<std::uint32_t>(entries.entries[e].fade));
                if (key < c.shadow_keys.size() && c.shadow_keys[key].program == kImpostorProgram && slot < store_.size()) {
                    const GpuMaterial* m = materials_->record(c.shadow_keys[key].material);
                    if (m == nullptr) continue;
                    // the quad faces the light around the baked sphere's centre, half a side of its radius: its footprint across the light lies in the cube of half side radius times sqrt 2
                    Mat4 world;
                    std::memcpy(world.m, store_[slot].world, 64);
                    const schema::Vec3 o = world.transform_point({m->tiling_offset[0], m->tiling_offset[1], m->tiling_offset[2]});
                    const float half = m->tiling_offset[3] * max_scale(world) * 1.4142136f;
                    p.impostor = true;
                    p.quad = {{o.x - half, o.y - half, o.z - half}, {o.x + half, o.y + half, o.z + half}};
                    // past the record box on any axis by `out`: across the light within 3 out, the bound the cull's margin takes
                    const float centre[3] = {o.x, o.y, o.z};
                    float out = 0;
                    for (int a = 0; a < 3; ++a) out = std::max({out, r.lo[a] - (centre[a] - half), (centre[a] + half) - r.hi[a]});
                    p.reach = std::max(p.reach, 3 * out);
                }
            }
            // the cube's place too: a caster that takes a freed slot with the same pick in the same frame changes it
            if (p.impostor) for (const float v : {p.quad.lo.x, p.quad.lo.y, p.quad.lo.z, p.quad.hi.x, p.quad.hi.y, p.quad.hi.z}) h = cull_mix(h, std::bit_cast<std::uint32_t>(v));
            p.hash = h;
            if (entries.own && entries.count == 1 && entries.entries[0].fade == 0 && !entries.impostor && entries.lod < cull::kMaxLevels)
                p.alone = static_cast<std::uint8_t>(1 + entries.lod);
            if (entries.own && (entries.levels > 1 || r.group != kNone)) {
                for (std::size_t i = 0; i < views; ++i) {
                    const std::uint32_t level = cull::view_level(f, c.tables.data(), c.group_info.data(), words.data() + i * cull::kViewWords, r, entries);
                    p.levels[i / 6] |= level << (5 * (i % 6));
                }
            }
        }
        put(slot, p);
    });
    c.pick_marks.none();
    if (reach_moved) {
        c.pick_reach = 0;
        for (const ShadowPick& p : c.picks) if (p.impostor) c.pick_reach = std::max(c.pick_reach, p.reach);
    }
    stats_.shadow_picks_decided = decided;
    core::counter("shadow-picks-decided", "renderer", decided);
}

void Renderer::cull_local_digests(std::span<const LocalReach> lights, std::vector<local_shadows::PickDigest>& out) {
    out.assign(lights.size(), {});
    if (!cull_ || lights.empty()) return;
    CullState& c = *cull_;
    // per light the shadow picks of the casters at rest in its range, summed: a level switch, a cross-fade or a caster crossing its range changes it
    for (std::size_t i = 0; i < lights.size(); ++i) {
        const LocalReach& l = lights[i];
        CullState::LightDigest& d = c.light_digests[l.key];
        std::array<std::uint32_t, cull::kViewWords> view{};
        shadow_level_words(l.views.front(), c.shadow_threshold, view.data());
        const float cube = l.views.size() == 6 && !lower_.empty() && procedural_sources_.empty() ? l.views.front().texel_world : 0.0f;
        std::array<Frustum, 6> sides;
        bool ready = false;
        const auto count = [&](const ShadowPick& pick, std::uint64_t hash) {
            d.sum.all += hash;
            if (cube == 0) return;
            if (!ready) {
                for (std::size_t f = 0; f < sides.size(); ++f) sides[f] = Frustum::from(l.views[f].view_projection);
                ready = true;
            }
            const auto& b = pick.box;
            const schema::Vec3 lo{b.lo.x - l.centre.x, b.lo.y - l.centre.y, b.lo.z - l.centre.z};
            const schema::Vec3 hi{b.hi.x - l.centre.x, b.hi.y - l.centre.y, b.hi.z - l.centre.z};
            for (std::size_t f = 0; f < sides.size(); ++f)
                if (sides[f].intersects_box(lo, hi)) d.sum.faces[f] += hash;
        };
        const auto add = [&](std::uint32_t slot, const ShadowPick& pick) {
            if (!pick_in_reach(pick, l.centre, l.radius)) return;
            std::uint64_t hash = pick.hash;
            if (view[cull::kVLines2] != 0 && !pick.out) {
                cull::ShadowOut entries;
                cull::decide_shadow_entries(c.frame.data(), c.tables.data(), c.records.data(), slot, entries);
                const cull::Record& r = c.records[slot];
                const std::uint32_t level = cull::view_level(c.frame.data(), c.tables.data(), c.group_info.data(), view.data(), r, entries);
                if (level != cull::kViewCamera) {
                    hash = cull_mix(0x5u, slot);
                    const std::uint32_t w = level == cull::kViewNothing ? kNone : cull::view_position(c.frame.data(), c.tables.data(), r, level - 1) >> 5;
                    const std::uint32_t key = w < c.shadow.word_key.size() ? c.shadow.word_key[w] : kNone;
                    if (key < c.shadow_keys.size()) hash = cull_mix(cull_mix(hash, CullShadowKeyHash{}(c.shadow_keys[key])), 0u);
                    if (hash != pick.hash) d.own[slot] = hash;
                }
            }
            count(pick, hash);
        };
        if (d.pass + 1 != c.pick_pass || d.radius != l.radius || d.span != view[cull::kVLines2] || d.sum.cube_texel != cube || std::memcmp(&d.centre, &l.centre, sizeof d.centre) != 0) {
            d = {l.centre, l.radius, {}, c.pick_pass, view[cull::kVLines2], {}};
            d.sum.cube_texel = cube;
            for (std::uint32_t slot = 0; slot < c.picks.size(); ++slot) add(slot, c.picks[slot]);
        } else {
            d.pass = c.pick_pass;
            for (const auto& [was, now, slot] : c.pick_changes) {
                if (pick_in_reach(was, l.centre, l.radius)) {
                    const auto it = d.own.find(slot);
                    count(was, 0ull - (it != d.own.end() ? it->second : was.hash));
                    if (it != d.own.end()) d.own.erase(it);
                }
                add(slot, now);
            }
        }
        out[i] = d.sum;
    }
    if (c.light_digests.size() > lights.size())
        std::erase_if(c.light_digests, [&](const auto& kv) { return std::none_of(lights.begin(), lights.end(), [&](const LocalReach& l) { return l.key == kv.first; }); });
}

// The boxes the last pass's changed picks reach: the caster's box and an impostor's quad, before and after.
void Renderer::cull_pick_changes(std::vector<local_shadows::PickChange>& changed, float& impostor_reach, std::uint32_t& resting) const {
    impostor_reach = 0;
    resting = 0;
    if (!cull_) return;
    for (const auto& [was, now, slot] : cull_->pick_changes) {
        const bool other = was.hash != now.hash;
        std::uint32_t mask = other ? ~0u : 0u;
        if (cull_->shadow_threshold > 0) {
            for (std::uint32_t i = 0; i < local_shadows::kPickViews; ++i) {
                const auto a = was.level(i), b = now.level(i);
                const bool same = a == b ? a != cull::kViewCamera || !other : (a == cull::kViewCamera && b == was.alone) || (b == cull::kViewCamera && a == now.alone);
                if (same) mask &= ~(1u << i);
                else mask |= 1u << i;
            }
        }
        if (was.valid && now.valid && mask != 0) changed.push_back({now.box, mask});
        if (was.valid && was.impostor && (!now.valid || other)) changed.push_back({was.quad});
        if (now.valid && now.impostor && (!was.valid || other)) changed.push_back({now.quad});
    }
    impostor_reach = cull_->pick_reach;
    resting = cull_->picks_resting;
}
const CullShadowKey& Renderer::cull_shadow_key(std::uint32_t key) const noexcept { return cull_->shadow_keys[key]; }
std::uint32_t Renderer::cull_shadow_words() const noexcept { return cull_->shadow_words; }
std::uint32_t Renderer::cull_camera_words() const noexcept { return cull_->camera_words; }
std::uint32_t Renderer::cull_camera_keys() const noexcept { return static_cast<std::uint32_t>(cull_->camera_keys.size()); }
bool Renderer::cull_shadows_on_gpu() const noexcept { return (cull_->frame[cull::kFFlags] & cull::kGpuShadows) != 0; }

bool Renderer::cull_bucket_bounds(std::uint32_t cull_key, float lo[3], float hi[3]) const noexcept {
    if (!cull_ || cull_key >= cull_->camera.regions.size()) return false;
    const CullRegion& g = cull_->camera.regions[cull_key];
    if (g.members == 0 || g.box[0] > g.box[3] || g.box[1] > g.box[4] || g.box[2] > g.box[5]) return false;
    for (int k = 0; k < 3; ++k) { lo[k] = g.box[static_cast<std::size_t>(k)]; hi[k] = g.box[static_cast<std::size_t>(k + 3)]; }
    return true;
}

// The walk of wet.slang's bank_at with a box in place of the pixel.
bool Renderer::meets_bank(const float lo[3], const float hi[3]) const noexcept {
    const std::vector<WaterBank>& banks = water_frame_.banks;
    for (std::size_t i = 0; i < banks.size();) {
        const WaterBank& b = banks[i];
        const bool level = hi[1] >= b.lo[1] - 0.45f && lo[1] <= b.hi[1] + 0.6f + std::max(b.marks[0], b.marks[2]);
        const bool met = level && (b.hi[3] < 0 || (hi[0] >= b.lo[0] - 0.3f && lo[0] <= b.hi[0] + 0.3f && hi[2] >= b.lo[2] - 0.3f && lo[2] <= b.hi[2] + 0.3f));
        if (met && b.hi[3] <= 0) return true;
        i += met ? std::size_t{1} : static_cast<std::size_t>(std::max(b.hi[3], 1.0f));
    }
    return false;
}

// Whether a draw can show a wet bank: a member the camera sees or the box its source gave it meets one. A draw without a box can.
bool Renderer::meets_bank(const Bucket& b, std::uint64_t banks) {
    if (b.vegetation < vegetation_draws_.size()) {
        const VegetationDraw& d = vegetation_draws_[b.vegetation];
        return meets_bank(&d.lo.x, &d.hi.x);
    }
    if (b.sort_class == 1 && b.first_instance < visible_.size()) {
        const std::uint32_t slot = visible_[b.first_instance][0] & kVisibleIndex;
        return slot >= store_.size() || meets_bank(store_[slot].bounds_min, store_[slot].bounds_max);
    }
    if (b.sort_class != 0 || !cull_ || b.cull_key >= cull_->camera.regions.size()) return true;
    CullSegment& camera = cull_->camera;
    CullRegion& g = camera.regions[b.cull_key];
    const std::vector<cull::Record>& records = cull_->records;
    if (g.banks != banks) {
        g.banks = banks;
        g.at_bank.clear();
        const std::uint32_t high = meets_bank(g.box.data(), g.box.data() + 3) ? g.high : 0;
        for (std::uint32_t i = 0; i < high; ++i) {
            const std::uint32_t s = camera.owners[g.start * 32 + i] & kVisibleIndex;
            if (s < records.size() && meets_bank(records[s].lo, records[s].hi)) g.at_bank.push_back(s);
        }
    }
    return std::any_of(g.at_bank.begin(), g.at_bank.end(), [&](std::uint32_t s) { return s < records.size() && cull::camera_sees(cull_->frame.data(), records[s]); });
}

bool Renderer::cull_shadow_bounds(std::uint32_t cull_key, float lo[3], float hi[3]) const noexcept {
    if (!cull_ || cull_key >= cull_->shadow.regions.size()) return false;
    const CullRegion& g = cull_->shadow.regions[cull_key];
    if (g.members == 0 || g.box[0] > g.box[3] || g.box[1] > g.box[4] || g.box[2] > g.box[5]) return false;
    for (int k = 0; k < 3; ++k) { lo[k] = g.box[static_cast<std::size_t>(k)]; hi[k] = g.box[static_cast<std::size_t>(k + 3)]; }
    return true;
}

// The sun levels' far end: the farthest corner of the renderers' boxes from the eye, found by the 512-slot unions' bounds first.
float Renderer::cull_reach(const schema::Vec3& eye, bool& any) {
    CullState& c = *cull_;
    const std::uint32_t slots = static_cast<std::uint32_t>(c.records.size());
    any = false;
    std::vector<std::pair<float, std::uint32_t>> order;
    for (std::size_t u = 0; u < c.unions.size(); ++u) {
        if (c.union_dirty[u] != 0) {
            std::array<float, 6> box{3.4e38f, 3.4e38f, 3.4e38f, -3.4e38f, -3.4e38f, -3.4e38f};
            bool has = false;
            for (std::uint32_t s = static_cast<std::uint32_t>(u * kCullChunk), end = std::min<std::uint32_t>(slots, static_cast<std::uint32_t>(u * kCullChunk + kCullChunk)); s < end; ++s) {
                const cull::Record& r = c.records[s];
                if ((r.flags & (cull::kLive | cull::kBox)) != (cull::kLive | cull::kBox)) continue;
                has = true;
                for (int k = 0; k < 3; ++k) { box[static_cast<std::size_t>(k)] = std::min(box[static_cast<std::size_t>(k)], r.lo[k]); box[static_cast<std::size_t>(k) + 3] = std::max(box[static_cast<std::size_t>(k) + 3], r.hi[k]); }
            }
            c.unions[u] = box;
            c.union_any[u] = has ? 1 : 0;
            c.union_dirty[u] = 0;
        }
        if (c.union_any[u] == 0) continue;
        any = true;
        const std::array<float, 6>& b = c.unions[u];
        order.emplace_back(length3(farther(b[0] - eye.x, b[3] - eye.x), farther(b[1] - eye.y, b[4] - eye.y), farther(b[2] - eye.z, b[5] - eye.z)), static_cast<std::uint32_t>(u));
    }
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first > b.first || (a.first == b.first && a.second < b.second); });
    float reach = 0;
    for (const auto& [bound, u] : order) {
        if (bound <= reach) break;
        for (std::uint32_t s = u * static_cast<std::uint32_t>(kCullChunk), end = std::min<std::uint32_t>(slots, u * static_cast<std::uint32_t>(kCullChunk) + static_cast<std::uint32_t>(kCullChunk)); s < end; ++s) {
            const cull::Record& r = c.records[s];
            if ((r.flags & (cull::kLive | cull::kBox)) != (cull::kLive | cull::kBox)) continue;
            reach = std::max(reach, length3(farther(r.lo[0] - eye.x, r.hi[0] - eye.x), farther(r.lo[1] - eye.y, r.hi[1] - eye.y), farther(r.lo[2] - eye.z, r.hi[2] - eye.z)));
        }
    }
    return reach;
}


// ---- the GPU stage

bool gpu_cull_capable(const rhi::Capabilities& caps) noexcept {
    return caps.compute && caps.compute_buffers && caps.max_compute_invocations >= cull::kBlockWords && caps.max_compute_shared_bytes >= cull::kTallyWords * 65 * 4 && caps.max_storage_range >= (1ull << 27);
}

std::string feature_refusal(const rhi::Capabilities& caps, std::string_view key) {
    const bool buffers = caps.compute && caps.compute_buffers;
    std::string_view state, why, image;
    if (key == "culling.occlusion" && !occlusion_capable(caps)) {
        state = "off";
        why = !buffers ? "its compute writes no buffers that draws read" : caps.max_compute_invocations < 128 ? "its compute groups hold fewer than 128 threads" : "its compute stage binds fewer than 8 storage buffers";
        image = "hidden draws are rasterised and rejected by the depth test";
    } else if (key == "culling.stage" && !gpu_cull_capable(caps)) {
        state = "cpu";
        why = buffers ? "its compute limits are below the GPU stage's (groups of 128 threads, 7280 bytes of shared memory, 128 MiB storage bindings)" : "its compute writes no buffers that draws read";
        image = "the camera and the shadow views are culled on the job system";
    } else if (key == "gi.scene_clipmap" && !scene_clipmap_capable(caps)) {
        state = "off";
        why = caps.binding == rhi::BindingModel::TextureSlots ? "texture slots leave the clipmap's 3D textures no unit, so no draw reads it"
              : !caps.compute                                  ? "it has no compute shaders"
                                                               : "it writes no storage textures";
        image = "a visibility of 1, the sky lights closed rooms";
    } else if (key == "aa.method" && !temporal_capable(caps)) {
        state = "not temporal";
        why = caps.independent_blend ? "it has no RGBA16Float render target for the motion target and the histories"
              : caps.hdr_targets     ? "it blends and masks every colour target alike, so no draw can write the reactive channel beside its colour"
                                     : "it blends and masks every colour target alike and has no RGBA16Float render target";
        image = "FXAA or multisampling anti-alias instead";
    } else {
        return {};
    }
    return std::string(key) + " " + std::string(state) + " on this device (" + std::string(rhi::device_class_name(caps.device_class)) + "): " + std::string(why) + "; " + std::string(image);
}

void Renderer::log_refusal(std::string_view key) {
    const std::uint32_t bit = key == "culling.occlusion" ? 1u : key == "culling.stage" ? 2u : key == "gi.scene_clipmap" ? 4u : key == "aa.method" ? 8u : 0u;
    if (bit == 0 || (refusals_logged_ & bit) != 0) return;
    const std::string line = feature_refusal(device_.capabilities(), key);
    if (line.empty()) return;
    refusals_logged_ |= bit;
    core::emit(core::Severity::Info, "renderer", line);
}

void Renderer::cull_init() {
    if (!cull_) cull_.reset(new CullState);
}

// The kernels on the first frame that takes the GPU stage, so a renderer that culls on the CPU builds none.
void Renderer::cull_build() {
    CullState& c = *cull_;
    if (c.build.done()) return;
    (void)c.build.ready(device_, [this] {
        CullState& st = *cull_;
        if (!gpu_cull_capable(device_.capabilities())) return;
        std::string error;
        std::string failed_kernels;
        for (std::uint32_t k = 0; k < kKernelCount; ++k) {
            st.kernels[k] = std::make_unique<Shader>();
            std::string kernel_error;
            if (!build_shader(device_, "cull_stage.slang", kKernels[k], r::ShaderStage::Compute, *st.kernels[k], kernel_error)) {
                if (error.empty()) error = std::move(kernel_error);
                if (!failed_kernels.empty()) failed_kernels += ", ";
                failed_kernels += kKernels[k];
                continue;
            }
            if (!error.empty()) continue;
            r::ComputePipelineDesc cd;
            cd.compute = st.kernels[k]->object.get();
            cd.name = kKernels[k];
            st.pipelines[k] = device_.create_compute_pipeline(cd);
            if (!st.pipelines[k].valid()) {
                error = std::string(kKernels[k]) + " pipeline failed";
                if (!failed_kernels.empty()) failed_kernels += ", ";
                failed_kernels += kKernels[k];
            }
        }
        if (error.empty()) { st.ready = true; return; }
        // partial handles wait for cull_release() on the frame thread rather than destroying from the worker
        core::emit(core::Severity::Error, "renderer", "cull stage: " + failed_kernels + " (" + error + "); the CPU stage culls every frame");
    });
}

bool Renderer::takes_gpu_cull(const RenderSettings& settings) noexcept { return settings.cull_stage == CullStage::Gpu && settings.indirect; }

void Renderer::ensure_cull_pipelines() {
    if (cull_ && !cull_->build.done()) {
        cull_build();
        cull_->build.wait();
    }
}

void Renderer::ask_cull() {
    for (const char* kernel : kKernels) (void)ask_shader("cull_stage.slang", kernel, r::ShaderStage::Compute);
}

bool Renderer::gpu_cull_built() const noexcept { return cull_ && cull_->build.done() && cull_->ready; }

void Renderer::cull_release() {
    if (!cull_) return;
    cull_->build.reset();
    for (r::PipelineHandle& p : cull_->pipelines) if (p.valid()) { device_.destroy(p); p = {}; }
    for (std::unique_ptr<Shader>& k : cull_->kernels) k.reset();
    cull_->ready = false;
    for (r::BufferHandle* b : {&cull_->record_buffer, &cull_->table_buffer, &cull_->work_buffer, &cull_->args_buffer, &cull_->draws_buffer}) if (b->valid()) { device_.destroy(*b); *b = {}; }
    for (auto& [id, cam] : cull_->cameras) for (CullState::Late& lt : cam.late) if (lt.buffer.valid()) { device_.destroy(lt.buffer); lt.buffer = {}; lt.read.clear(); lt.pending = false; }
}

// The store moved its records together: every slot is new, the tables are made again.
void Renderer::cull_reset() {
    if (!cull_) return;
    CullState& c = *cull_;
    c.decisions.remap = true;
    c.sources.clear();
    c.records.clear();
    c.uncertain_rooms = 0;
    c.mesh_users = {}; c.material_users = {}; c.record_users = {};
    c.impostor_users = {}; c.group_users = {}; c.shader_materials = {};
    c.addresses.clear();
    c.compare_all_groups = true;
    c.material_seen.clear();
    c.slot_kind.clear();
    c.slot_member.clear();
    c.parts.clear();
    c.part_owner.clear();
    c.part_visits = 0;
    c.missing.clear();
    c.missing_key.clear();
    c.group_index.clear();
    c.groups.clear(); c.group_rows.clear(); c.free_groups.clear(); c.group_moves.clear();
    c.partial_groups.clear();
    c.check_groups.clear();
    c.waiting_levels.clear();
    c.waiting_programs.clear();
    c.warned_assets.clear();
    c.range_groups.clear();
    c.range_cells.clear(); c.range_cell_ids.clear(); c.free_cells.clear();
    c.range_free_groups.clear(); c.range_free_slots.clear(); c.slot_cell.clear();
    c.group_marks.none(); c.seat_marks.none(); c.seats_dirty = false;
    c.group_words.clear(); c.group_info.clear(); c.group_casters.clear(); c.group_cell_slots.none();
    c.slot_out.clear();
    c.movers.none();
    c.decide_dirty = c.casters_dirty = true;
    c.range_version = ~0ull;
    c.range_dirty = c.key_ranges_dirty = c.key_ranges_all = true;
    c.rebuild_reason = "cull-rebuild-store";
    c.rebuild = true;
}

std::uint64_t Renderer::cull_list_entries() const noexcept {
    if (!cull_ || !cull_->gpu) return 0;
    return static_cast<std::uint64_t>(cull_->camera.entries) + static_cast<std::uint64_t>(cull_shadows_on_gpu() ? cull_->views : 0u) * cull_->shadow.entries;
}

namespace {
bool ensure_buffer(r::Device& device, r::BufferHandle& buffer, std::uint64_t& capacity, std::uint64_t bytes, std::uint32_t usage, std::string_view name) {
    bytes = std::max<std::uint64_t>(bytes, 256);
    if (buffer.valid() && capacity >= bytes && capacity <= 4 * bytes) return false;
    if (buffer.valid()) device.destroy(buffer);
    capacity = std::bit_ceil(bytes);
    r::BufferDesc bd;
    bd.size = capacity;
    bd.usage = usage;
    bd.memory = r::MemoryKind::Device;
    bd.name = name;
    buffer = device.create_buffer(bd);
    return true;
}
}  // namespace

// The dispatches: the slots' decisions, the bits with their block sums, the counts, the scan, the lists, the arguments.
void Renderer::cull_dispatch(r::CommandList& list, const CullDispatch& d) {
    CullState& c = *cull_;
    const r::BufferBarrier uav[] = {{d.work, r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite}, {d.args, r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite}, {d.draws, r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite}};
    auto run = [&](Kernel k, std::uint32_t groups, const CullDispatch::Scatter* window = nullptr) {
        if (groups == 0) return;
        const Shader& s = *c.kernels[k];
        list.set_pipeline(c.pipelines[k]);
        for (const r::ShaderBinding& b : s.bindings) {
            if (b.name == "gCullFrame") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, window ? window->frame : d.frame_buffer, 0);
            else if (b.name == "gCullTables") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, d.tables, k == kDecide ? 0 : d.owners_offset);
            else if (b.name == "gCullPlaces") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, d.tables, 0);
            else if (b.name == "gCullRecords") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, d.records, 0);
            else if (b.name == "gCullWork") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, d.work, 0);
            else if (b.name == "gCullLists") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, d.lists, window ? window->offset : 0);
            else if (b.name == "gCullArgs") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, d.args, 0);
            else if (b.name == "gCullDrawKeys") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, d.draw_keys, 0);
            else if (b.name == "gCullDraws") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, d.draws, 0);
        }
        list.dispatch(groups, 1, 1);
        list.barrier({}, uav);
    };
    run(kDecide, (d.slots + 63) / 64);
    run(kGather, d.blocks);
    run(kTally, (d.slots + 1023) / 1024);
    run(kBlocks, d.total != 0 ? 1u : 0u);
    run(kApply, d.blocks);
    if (!d.windowed) run(kScatter, (d.total + 63) / 64);
    else for (const auto& window : d.scatter) run(kScatter, (d.total + 63) / 64, &window);
    run(kArgs, (d.keys + 63) / 64);
    // the runs' draws compacted in key order
    if (d.runs == 0) return;
    run(kDraws, d.runs);
}

// Fills the frame words the GPU stage reads beyond the CPU stage's: the list and record places, the work buffer's parts.
void Renderer::cull_layout(std::vector<std::uint32_t>& frame, std::uint64_t list_base, std::uint64_t record_offset) const {
    const std::uint32_t views = (frame[cull::kFFlags] & cull::kGpuShadows) != 0 ? frame[cull::kFViews] : 0u;
    const std::uint32_t total = frame[cull::kFCamWords] + views * frame[cull::kFShWords];
    const std::uint32_t blocks = (total + cull::kBlockWords - 1) / cull::kBlockWords;
    frame[cull::kFTotalWords] = total;
    frame[cull::kFBlocks] = blocks;
    frame[cull::kFPrefixAt] = total;
    frame[cull::kFBlockAt] = 2 * total + 1;
    frame[cull::kFCamFadeAt] = frame[cull::kFBlockAt] + blocks + 1;
    frame[cull::kFShFadeAt] = frame[cull::kFCamFadeAt] + frame[cull::kFCamWords] * 32;
    frame[cull::kFCountedAt] = frame[cull::kFShFadeAt] + frame[cull::kFShWords] * 32;
    frame[cull::kFDecideAt] = frame[cull::kFCountedAt] + frame[cull::kFSlots];
    frame[cull::kFTallyAt] = frame[cull::kFDecideAt] + frame[cull::kFSlots] * cull::kDecideWords;
    frame[cull::kFCamListBase] = static_cast<std::uint32_t>(list_base);
    frame[cull::kFShListBase] = static_cast<std::uint32_t>(list_base + frame[cull::kFCamEntries]);
    frame[cull::kFListEnd] = static_cast<std::uint32_t>(list_base + frame[cull::kFCamEntries] + static_cast<std::uint64_t>(views) * frame[cull::kFShEntries]);
    frame[cull::kFRecordStep] = static_cast<std::uint32_t>(record_offset / 16);
    frame[cull::kFFirstSlot] = 0;
}

// A completed frame's GPU counts from a camera's ring slot: the groups' rows summed, then the arguments' sums and draws.
std::array<std::uint64_t, cull::kLateCounts> Renderer::cull_counts(std::uint64_t camera, std::size_t slot) {
    std::array<std::uint64_t, cull::kLateCounts> n{};
    CullState::Late& lt = cull_->cameras[camera].late[slot];
    const auto* w = static_cast<const std::uint32_t*>(device_.map(lt.buffer));
    if (w == nullptr) return n;
    for (std::uint32_t g = 0; g < lt.groups; ++g) {
        const std::uint32_t* row = w + static_cast<std::size_t>(g) * cull::kTallyWords;
        for (std::uint32_t k = 0; k < 7; ++k) n[k] += row[k];
        n[cull::kLatePortals] += row[cull::kStatPortals];
        for (std::uint32_t l = 0; l <= cull::kMaxLevels; ++l) n[7 + l] += row[cull::kStatHistogram + l];
    }
    const std::uint32_t* args = w + static_cast<std::size_t>(lt.groups) * cull::kTallyWords;
    for (std::size_t k = 0; k < lt.keys.size(); ++k) {
        const std::uint64_t c = args[k * 5 + 1];
        if (c == 0 || lt.keys[k][0] == 0) continue;
        const std::uint32_t flags = lt.keys[k][2];
        if (k < lt.camera_keys) {
            n[cull::kLateTriangles] += static_cast<std::uint64_t>(lt.keys[k][0] / 3) * c;
            n[cull::kLateVertices] += static_cast<std::uint64_t>(lt.keys[k][1]) * c;
            if ((flags & cull::kKeyImpostor) != 0) ++n[cull::kLateImpostorDraws];
            if ((flags & cull::kKeyHlod) != 0) { ++n[cull::kLateHlodDraws]; n[cull::kLateHlodTriangles] += lt.keys[k][0] / 3; }
        } else {
            n[cull::kLateCasters] += c;
            n[cull::kLateShadowTriangles] += static_cast<std::uint64_t>(lt.keys[k][0] / 3) * c;
            if ((flags & cull::kKeyImpostor) != 0) ++n[cull::kLateImpostorShadowDraws];
            if ((flags & cull::kKeyHlod) != 0) ++n[cull::kLateHlodShadowDraws];
            if ((flags & cull::kKeyDepth) != 0) ++n[cull::kLateDepthDraws];
        }
    }
    const std::uint32_t* ranges = args + lt.keys.size() * 5;
    for (std::uint32_t k = 0; k < lt.runs; ++k) n[cull::kLateRunDraws] += ranges[k * 2 + 1];
    device_.unmap(lt.buffer);
    return n;
}

// GPU counts into this frame's statistics (the GPU stage's are the frames in flight late), or out again.
void Renderer::cull_apply(const std::array<std::uint64_t, cull::kLateCounts>& n, bool add) {
    const auto put = [add](auto& field, std::uint64_t v) { using T = std::remove_reference_t<decltype(field)>; field = add ? static_cast<T>(field + v) : static_cast<T>(field - v); };
    put(stats_.hlod_culled_sources, n[cull::kStatHlod]); put(stats_.box_culled, n[cull::kStatBox]); put(stats_.impostors, n[cull::kStatImpostors]);
    put(stats_.visible, n[cull::kStatVisible]); put(stats_.lod_fading, n[cull::kStatFading]); put(stats_.drawn_instances, n[cull::kStatDrawn]);
    put(stats_.shadow_casters_culled, n[cull::kStatReceivers]);
    for (std::uint32_t l = 0; l <= cull::kMaxLevels; ++l) {
        if (n[7 + l] == 0) continue;
        if (stats_.lod_histogram.size() <= l) stats_.lod_histogram.resize(l + 1, 0);
        put(stats_.lod_histogram[l], n[7 + l]);
    }
    put(stats_.triangles, n[cull::kLateTriangles]); put(stats_.vertices, n[cull::kLateVertices]); put(stats_.shadow_casters, n[cull::kLateCasters]); put(stats_.shadow_triangles, n[cull::kLateShadowTriangles]);
    put(stats_.impostor_draws, n[cull::kLateImpostorDraws]); put(stats_.hlod_proxy_draws, n[cull::kLateHlodDraws]); put(stats_.hlod_proxy_triangles, n[cull::kLateHlodTriangles]);
    put(stats_.impostor_shadow_draws, n[cull::kLateImpostorShadowDraws]); put(stats_.hlod_shadow_draws, n[cull::kLateHlodShadowDraws]); put(stats_.shadow_depth_draws, n[cull::kLateDepthDraws]);
    put(stats_.run_draws, n[cull::kLateRunDraws]);
    put(stats_.portal_instances_culled, n[cull::kLatePortals]);
}

// After a frame the device finished (an offscreen render): its own GPU counts replace the late ones it took.
void Renderer::cull_settle() {
    if (!cull_) return;
    CullState& c = *cull_;
    const auto it = c.cameras.find(c.camera_id);
    if (it == c.cameras.end() || it->second.submitted >= it->second.late.size()) return;
    CullState::Camera& cam = it->second;
    CullState::Late& lt = cam.late[cam.submitted];
    lt.read.ask(device_, lt.buffer);
    // a device that answers later: the frame keeps the late counts it took, its own come on the slot's turn
    if (!lt.read.ready(device_)) { cam.submitted = kNone; return; }
    cull_apply(cam.applied, false);
    cam.applied = {};
    cull_apply(cull_counts(c.camera_id, cam.submitted), true);
    lt.pending = false;
    lt.read.clear();
    cam.submitted = kNone;
}

void Renderer::cull_submit(rg::Graph& graph) {
    camera_runs_.clear();
    shadow_runs_.clear();
    draw_runs_.clear();
    stats_.draw_runs = stats_.run_keys = 0;
    if (!cull_ || !cull_->gpu) return;
    CullState& c = *cull_;
    // an earlier frame's uploads whose pass never ran (its graph was dropped): what they carried is written again
    for (const CullState::Pending& p : c.pending) {
        if (p.frame == frame_ || p.done->load(std::memory_order_acquire)) continue;
        if (p.all_records) c.all_records = true;
        if (p.tables) c.relayout = true;
        for (const auto& run : p.runs) for (std::uint32_t s = run[0]; s < std::min<std::uint32_t>(run[1], static_cast<std::uint32_t>(c.records.size())); ++s) c.touch(s);
    }
    std::erase_if(c.pending, [&](const CullState::Pending& p) { return p.frame != frame_; });
    const StoreLayout layout = store_layout();
    // The regions have their offsets from plan_tables.
    const std::uint32_t camera_keys = static_cast<std::uint32_t>(c.camera_keys.size()), shadow_keys = static_cast<std::uint32_t>(c.shadow_keys.size());
    const std::uint64_t table_words = static_cast<std::uint64_t>(c.region_at.back()) + c.region_cap.back();
    if (ensure_buffer(device_, c.table_buffer, c.table_bytes, table_words * 4, r::BufferUsage::Storage | r::BufferUsage::CopyDest, "cull-tables")) c.relayout = true;
    if (c.relayout) for (CullDirty& d : c.dirty) d.all = true;
    const auto owners = c.region_at[CullState::kRCamOwners];
    c.frame[cull::kFCamOwnerAt] = 0; c.frame[cull::kFShOwnerAt] = c.region_at[CullState::kRShOwners] - owners;
    c.frame[cull::kFCamStartAt] = c.region_at[CullState::kRCamWords] - owners; c.frame[cull::kFShStartAt] = c.region_at[CullState::kRShWords] - owners;
    c.frame[cull::kFCamKeyAt] = c.region_at[CullState::kRCamKeys] - owners; c.frame[cull::kFShKeyAt] = c.region_at[CullState::kRShKeys] - owners;
    c.frame[cull::kFBufferWords] = static_cast<std::uint32_t>(table_words - owners);
    c.frame[cull::kFGroupInfoAt] = c.region_at[CullState::kRGroups];
    cull_layout(c.frame, gpu_list_base_, layout.record_offset);
    const std::uint32_t total = c.frame[cull::kFTotalWords], blocks = c.frame[cull::kFBlocks], slots = c.frame[cull::kFSlots];
    const std::uint32_t views = (c.frame[cull::kFFlags] & cull::kGpuShadows) != 0 ? c.views : 0u, groups = (slots + 1023) / 1024;
    stats_.cull_words = total;
    const std::uint32_t keys = camera_keys + views * shadow_keys;
    const std::uint64_t work_words = static_cast<std::uint64_t>(c.frame[cull::kFTallyAt]) + static_cast<std::uint64_t>(groups) * cull::kTallyWords;
    const std::uint64_t record_bytes = std::max<std::uint64_t>(c.records.size(), 1) * sizeof(cull::Record);
    if (ensure_buffer(device_, c.record_buffer, c.record_bytes, record_bytes, r::BufferUsage::Storage | r::BufferUsage::CopyDest, "cull-records")) c.all_records = true;
    if (ensure_buffer(device_, c.work_buffer, c.work_bytes, work_words * 4, r::BufferUsage::Storage | r::BufferUsage::CopyDest | r::BufferUsage::CopySource, "cull-work")) c.counted_at = kNone;
    (void)ensure_buffer(device_, c.args_buffer, c.args_bytes, static_cast<std::uint64_t>(std::max(keys, 1u)) * 20, r::BufferUsage::Storage | r::BufferUsage::Indirect | r::BufferUsage::CopySource, "cull-args");
    cull_runs();
    const std::uint32_t run_count = c.draw_keys[0], run_entries = c.draw_keys[2];
    draw_ranges_at_ = static_cast<std::uint64_t>(run_entries) * sizeof(r::DrawCountRecord);
    (void)ensure_buffer(device_, c.draws_buffer, c.draws_bytes, draw_ranges_at_ + static_cast<std::uint64_t>(std::max(run_count, 1u)) * sizeof(r::DrawCountRange), r::BufferUsage::Storage | r::BufferUsage::Indirect | r::BufferUsage::CopySource, "cull-draws");
    const r::BufferHandle draw_keys = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(c.draw_keys.data()), c.draw_keys.size() * 4), r::BufferUsage::Storage, "cull-draw-keys");
    // the records written since the last upload, the tables' changed pages and the cleared marks, through one staging buffer
    CullState::Pending pending;
    pending.frame = frame_;
    pending.all_records = c.all_records;
    std::vector<std::array<std::uint32_t, 2>>& runs = pending.runs;
    if (c.all_records) runs.push_back({0u, static_cast<std::uint32_t>(c.records.size())});
    else {
        for (std::size_t w = 0; w < c.upload.size(); ++w) {
            std::uint64_t bits = c.upload[w];
            while (bits != 0) {
                const int low = std::countr_zero(bits), len = std::countr_one(bits >> low);
                bits &= len + low >= 64 ? 0ull : ~(((1ull << len) - 1) << low);
                const std::uint32_t first = static_cast<std::uint32_t>(w * 64) + static_cast<std::uint32_t>(low), last = std::min<std::uint32_t>(first + static_cast<std::uint32_t>(len), static_cast<std::uint32_t>(c.records.size()));
                if (first >= last) continue;
                if (!runs.empty() && runs.back()[1] == first) runs.back()[1] = last;
                else runs.push_back({first, last});
            }
        }
    }
    std::fill(c.upload.begin(), c.upload.end(), 0ull);
    c.all_records = false;
    std::vector<std::uint32_t> camera_info, shadow_info;
    auto key_info = [&](std::vector<std::uint32_t>& out, const CullSegment& sg, std::uint32_t count, auto&& key_of) {
        out.resize(static_cast<std::size_t>(count) * cull::kKeyWords);
        for (std::uint32_t k = 0; k < count; ++k) {
            const auto [mesh, lod] = key_of(k);
            const GpuMesh* m = meshes_->mesh(mesh);
            const CullRegion& g = sg.regions[k];
            out[k * 4] = g.start; out[k * 4 + 1] = g.words; out[k * 4 + 2] = m != nullptr && lod < m->lods.size() ? m->lods[lod].index_count : 0u; out[k * 4 + 3] = g.list;
        }
    };
    if (c.dirty[CullState::kRCamKeys].all) key_info(camera_info, c.camera, camera_keys, [&](std::uint32_t k) { return std::pair{c.camera_keys[k].mesh, c.camera_keys[k].lod}; });
    if (c.dirty[CullState::kRShKeys].all) key_info(shadow_info, c.shadow, shadow_keys, [&](std::uint32_t k) { return std::pair{c.shadow_keys[k].mesh, c.shadow_keys[k].lod}; });
    const std::array<const std::vector<std::uint32_t>*, CullState::kRegions> sources{&c.tables, &c.group_info, &c.camera.owners, &c.shadow.owners, &c.camera.word_key, &c.shadow.word_key, &camera_info, &shadow_info};
    std::vector<std::array<std::uint64_t, 3>> table_runs;  // region, first word, words
    for (std::uint32_t g = 0; g < CullState::kRegions; ++g) {
        CullDirty& d = c.dirty[g];
        const std::uint64_t size = sources[g]->size();
        if (d.all) { if (size != 0) table_runs.push_back({g, 0, size}); }
        else {
            for (std::size_t page = 0; page < d.pages.size(); ++page) {
                if (d.pages[page] == 0) continue;
                const std::uint64_t first = page * 256, last = std::min<std::uint64_t>(size, first + 256);
                if (first >= last) continue;
                if (!table_runs.empty() && table_runs.back()[0] == g && table_runs.back()[1] + table_runs.back()[2] == first) table_runs.back()[2] += last - first;
                else table_runs.push_back({g, first, last - first});
            }
        }
        d.all = false;
        std::fill(d.pages.begin(), d.pages.end(), std::uint8_t{0});
    }
    c.relayout = false;
    pending.tables = !table_runs.empty();
    const bool clear_marks = c.counted_at != c.frame[cull::kFCountedAt] || c.counted_slots != slots;
    c.counted_at = c.frame[cull::kFCountedAt];
    c.counted_slots = slots;
    std::size_t bytes = clear_marks ? static_cast<std::size_t>(slots) * 4 : 0;
    for (const auto& run : runs) bytes += static_cast<std::size_t>(run[1] - run[0]) * sizeof(cull::Record);
    for (const auto& run : table_runs) bytes += static_cast<std::size_t>(run[2]) * 4;
    std::vector<std::array<std::uint64_t, 3>> record_copies, table_copies;
    std::array<std::uint64_t, 3> mark_copy{};
    r::BufferHandle staging;
    if (bytes != 0) {
        std::vector<std::uint8_t> data(bytes, 0);
        std::size_t at = clear_marks ? static_cast<std::size_t>(slots) * 4 : 0;
        if (clear_marks && slots != 0) mark_copy = {0, static_cast<std::uint64_t>(c.counted_at) * 4, static_cast<std::uint64_t>(slots) * 4};
        for (const auto& run : runs) {
            const std::size_t n = static_cast<std::size_t>(run[1] - run[0]) * sizeof(cull::Record);
            if (n == 0) continue;
            std::memcpy(data.data() + at, &c.records[run[0]], n);
            record_copies.push_back({at, static_cast<std::uint64_t>(run[0]) * sizeof(cull::Record), n});
            at += n;
        }
        for (const auto& run : table_runs) {
            const std::size_t n = static_cast<std::size_t>(run[2]) * 4;
            const std::size_t region = static_cast<std::size_t>(run[0]);
            std::memcpy(data.data() + at, sources[region]->data() + run[1], n);
            table_copies.push_back({at, (static_cast<std::uint64_t>(c.region_at[region]) + run[1]) * 4, n});
            at += n;
        }
        staging = frame_buffer(data, r::BufferUsage::CopySource, "cull-upload");
    }
    const r::BufferHandle frame_words = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(c.frame.data()), c.frame.size() * 4), r::BufferUsage::Storage, "cull-frame");
    CullDispatch d{total, blocks, slots, keys, views, frame_words, c.table_buffer, c.record_buffer, c.work_buffer, store_buffer_, c.args_buffer, draw_keys, c.draws_buffer, run_count, run_entries};
    d.owners_offset = owners * 4ull;
    d.windowed = !store_windows_.empty();
    for (const StoreWindow& w : store_windows_) {
        if (w.entries == 0) continue;
        std::vector<std::uint32_t> words(c.frame.begin(), c.frame.begin() + cull::kFHeader);
        words.resize(cull::kFHeader + keys, kNone);
        words[cull::kFFirstSlot] = w.first;
        words[cull::kFSlots] = std::min(w.count, slots - std::min(slots, w.first));
        words[cull::kFListEnd] = static_cast<std::uint32_t>(w.count * sizeof(GpuInstance) / 8) + w.entries;
        for (const auto* draws : {&buckets_, &shadow_buckets_}) for (const Bucket& b : *draws)
            if (b.gpu_arg != kNone && b.store_offset == w.offset) words[cull::kFHeader + b.gpu_arg] = b.store_list;
        const std::span<const std::uint8_t> data(reinterpret_cast<const std::uint8_t*>(words.data()), words.size() * 4);
        d.scatter.push_back({w.offset, frame_buffer(data, r::BufferUsage::Storage, "jage-cull-window")});
    }
    // this camera's ring slot: its counts and arguments become a later frame's statistics
    CullState::Camera& cam = c.cameras[c.camera_id];
    if (cam.late.size() < static_cast<std::size_t>(device_.frames_in_flight()) + 1) cam.late.resize(static_cast<std::size_t>(device_.frames_in_flight()) + 1);
    CullState::Late& lt = cam.late[frame_ % cam.late.size()];
    // a slot whose read-back is still open is not written: this frame's counts are not read
    pending.done = std::make_shared<std::atomic<bool>>(false);
    r::BufferHandle late_buffer;
    if (!lt.read.open(device_)) {
        lt.read.clear();
        const std::uint64_t late_bytes = (static_cast<std::uint64_t>(groups) * cull::kTallyWords + static_cast<std::uint64_t>(keys) * 5 + static_cast<std::uint64_t>(run_count) * 2) * 4;
        if (!lt.buffer.valid() || lt.bytes < late_bytes) {
            if (lt.buffer.valid()) device_.destroy(lt.buffer);
            lt.bytes = std::bit_ceil(std::max<std::uint64_t>(late_bytes, 256));
            r::BufferDesc rb;
            rb.size = lt.bytes;
            rb.memory = r::MemoryKind::Readback;
            rb.usage = r::BufferUsage::CopyDest;
            rb.name = "cull-counts";
            lt.buffer = device_.create_buffer(rb);
        }
        lt.camera_keys = camera_keys;
        lt.groups = groups;
        lt.runs = run_count;
        lt.keys.assign(keys, {});
        auto lod_of = [&](std::uint32_t mesh, std::uint32_t lod, std::uint32_t flags) { const GpuMesh* m = meshes_->mesh(mesh); return m != nullptr && lod < m->lods.size() ? std::array<std::uint32_t, 3>{m->lods[lod].index_count, m->lods[lod].vertex_count, flags} : std::array<std::uint32_t, 3>{0u, 0u, 0u}; };
        for (std::uint32_t k = 0; k < camera_keys; ++k) lt.keys[k] = c.camera_cpu[k] != 0 ? std::array<std::uint32_t, 3>{0u, 0u, 0u} : lod_of(c.camera_keys[k].mesh, c.camera_keys[k].lod, c.camera_flags[k]);
        // a kept view has arguments and no bucket, and a bucket that left the stage draws its own list
        for (const Bucket& b : shadow_buckets_) if (b.gpu_arg != kNone)
            lt.keys[b.gpu_arg] = lod_of(b.mesh, b.lod, c.shadow_flags[b.cull_key]);
        lt.pending = true;
        lt.done = pending.done;
        cam.submitted = static_cast<std::uint32_t>(frame_ % cam.late.size());
        late_buffer = lt.buffer;
    }
    const std::uint64_t tally_at = static_cast<std::uint64_t>(c.frame[cull::kFTallyAt]) * 4, tally_bytes = static_cast<std::uint64_t>(groups) * cull::kTallyWords * 4;
    rg::PassDesc p;
    p.name = "cull-stage";
    p.queue = r::QueueType::Graphics;
    p.side_effects = true;
    p.prologue = [staging, d, mark_copy, record_copies = std::move(record_copies), table_copies = std::move(table_copies), done = pending.done](rg::PassContext& ctx) {
        done->store(true, std::memory_order_release);
        if (!staging.valid()) return;
        const r::BufferBarrier to_copy[] = {{d.records, r::ResourceState::Common, r::ResourceState::CopyDest}, {d.tables, r::ResourceState::Common, r::ResourceState::CopyDest}, {d.work, r::ResourceState::Common, r::ResourceState::CopyDest}};
        ctx.list.barrier({}, to_copy);
        for (const auto& cp : record_copies) ctx.list.copy_buffer(staging, cp[0], d.records, cp[1], cp[2]);
        for (const auto& cp : table_copies) ctx.list.copy_buffer(staging, cp[0], d.tables, cp[1], cp[2]);
        if (mark_copy[2] != 0) ctx.list.copy_buffer(staging, mark_copy[0], d.work, mark_copy[1], mark_copy[2]);
        const r::BufferBarrier to_read[] = {{d.records, r::ResourceState::CopyDest, r::ResourceState::Common}, {d.tables, r::ResourceState::CopyDest, r::ResourceState::Common}, {d.work, r::ResourceState::CopyDest, r::ResourceState::Common}};
        ctx.list.barrier({}, to_read);
    };
    p.execute = [this, d](rg::PassContext& ctx) {
        const r::BufferBarrier begin[] = {{d.work, r::ResourceState::Common, r::ResourceState::ShaderWrite}, {d.lists, r::ResourceState::Common, r::ResourceState::ShaderWrite}, {d.args, r::ResourceState::Common, r::ResourceState::ShaderWrite}, {d.draws, r::ResourceState::Common, r::ResourceState::ShaderWrite}};
        ctx.list.barrier({}, begin);
        cull_dispatch(ctx.list, d);
        const r::BufferBarrier end[] = {{d.work, r::ResourceState::ShaderWrite, r::ResourceState::Common}, {d.lists, r::ResourceState::ShaderWrite, r::ResourceState::Common}};
        ctx.list.barrier({}, end);
    };
    // the counts and arguments into this ring slot's readback buffer after the compute encoder closed; the arguments end in Common
    const std::uint64_t ranges_at = draw_ranges_at_;
    p.epilogue = [d, late_buffer, tally_at, tally_bytes, ranges_at](rg::PassContext& ctx) {
        const r::BufferBarrier to_copy[] = {{d.work, r::ResourceState::Common, r::ResourceState::CopySource}, {d.args, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}, {d.draws, r::ResourceState::ShaderWrite, r::ResourceState::CopySource}};
        ctx.list.barrier({}, to_copy);
        if (tally_bytes != 0 && late_buffer.valid()) ctx.list.copy_buffer(d.work, tally_at, late_buffer, 0, tally_bytes);
        if (d.keys != 0 && late_buffer.valid()) ctx.list.copy_buffer(d.args, 0, late_buffer, tally_bytes, static_cast<std::uint64_t>(d.keys) * 20);
        if (d.runs != 0 && late_buffer.valid()) ctx.list.copy_buffer(d.draws, ranges_at, late_buffer, tally_bytes + static_cast<std::uint64_t>(d.keys) * 20, static_cast<std::uint64_t>(d.runs) * sizeof(r::DrawCountRange));
        const r::BufferBarrier back[] = {{d.work, r::ResourceState::CopySource, r::ResourceState::Common}, {d.args, r::ResourceState::CopySource, r::ResourceState::Common}, {d.draws, r::ResourceState::CopySource, r::ResourceState::Common}};
        ctx.list.barrier({}, back);
    };
    c.pending.push_back(std::move(pending));
    (void)graph.add_pass(std::move(p));
}

// ---- draw runs

namespace {
// What a run's draws share: every state a pass binds or pushes per bucket but the mesh level, the list and the cull key.
bool same_run_state(const Bucket& a, const Bucket& b) noexcept {
    return a.program == b.program && a.variant == b.variant && a.debug_group == b.debug_group && a.render_state == b.render_state && a.stencil_state == b.stencil_state && a.stencil_ref == b.stencil_ref && a.queue == b.queue && a.material == b.material && a.record == b.record &&
           a.transparent == b.transparent && a.double_sided == b.double_sided && a.outline == b.outline && a.flipped == b.flipped && a.depth_normals == b.depth_normals && a.shadow_cull == b.shadow_cull &&
           a.shared_graph_shadow == b.shared_graph_shadow && a.undrawn == b.undrawn && a.depth_equal == b.depth_equal && a.solid_depth == b.solid_depth &&
           a.store_offset == b.store_offset && a.window == b.window && a.layout == b.layout && a.shader == b.shader;
}
}  // namespace

// This frame's runs: consecutive GPU buckets of the camera and of each shadow view that share their state and a geometry page; one table for csDraws.
void Renderer::cull_runs() {
    const core::ScopedZone zone("draw-runs", "renderer");
    CullState& c = *cull_;
    camera_runs_.assign(buckets_.size(), kRunNone);
    shadow_runs_.assign(shadow_buckets_.size(), kRunNone);
    draw_runs_.clear();
    stats_.run_commands = run_commands_.exchange(0);
    std::vector<std::uint32_t>& t = c.draw_keys;
    t.assign(cull::kRunHeaderWords, 0u);
    stats_.draw_runs = 0;
    stats_.run_keys = 0;
    if (!c.runs) return;
    std::vector<std::uint32_t> entries;
    auto page_of = [&](const Bucket& b) -> std::uint32_t {
        if (b.gpu_arg == kNone || b.procedural || b.draw_buffer.valid() || b.index_count != 0 || forward_skipped(b)) return kNone;  // a skipped caster draws in no run
        if (program_extra_stride_of(b.program) != 0 || (program_requirements(b.program) & shadergraph::kNeedsInstanceId) != 0) return kNone;
        const GpuMesh* m = meshes_->mesh(b.mesh);
        return m != nullptr && b.lod < m->lods.size() ? m->lods[b.lod].page : kNone;
    };
    std::uint32_t camera_members = 0, shadow_members = 0, camera_count = 0, shadow_count = 0;
    auto scan = [&](const std::vector<Bucket>& list, std::vector<std::uint32_t>& runs, std::size_t from, std::size_t to, std::uint32_t& members, std::uint32_t& count) {
        for (std::size_t i = from; i < to;) {
            const std::uint32_t page = page_of(list[i]);
            if (page == kNone) { ++i; continue; }
            std::size_t j = i + 1;
            while (j < to && j - i < cull::kMaxRunKeys && page_of(list[j]) == page && same_run_state(list[i], list[j])) ++j;
            if (j - i < cull::kMinRunKeys) { i = j; continue; }
            const DrawRun run{static_cast<std::uint32_t>(entries.size() / cull::kRunEntryWords), static_cast<std::uint32_t>(j - i), static_cast<std::uint32_t>(draw_runs_.size())};
            for (std::size_t k = i; k < j; ++k) {
                const Bucket& b = list[k];
                const GpuLod& lod = meshes_->mesh(b.mesh)->lods[b.lod];
                entries.insert(entries.end(), {b.gpu_arg, static_cast<std::uint32_t>(lod.index_offset / lod.index_stride()), static_cast<std::uint32_t>(lod.vertex_offset / sizeof(GpuVertex)), instance_base(b), page});
                runs[k] = k == i ? run.range : kRunMember;
            }
            draw_runs_.push_back(run);
            members += run.count;
            ++count;
            i = j;
        }
    };
    scan(buckets_, camera_runs_, 0, buckets_.size(), camera_members, camera_count);
    for (const ShadowView& v : shadow_views_) scan(shadow_buckets_, shadow_runs_, v.first_bucket, std::min<std::size_t>(shadow_buckets_.size(), static_cast<std::size_t>(v.first_bucket) + v.bucket_count), shadow_members, shadow_count);
    const std::uint32_t n = static_cast<std::uint32_t>(draw_runs_.size());
    t[0] = n;
    t[1] = cull::kRunHeaderWords + n * cull::kRunWords;
    t[2] = static_cast<std::uint32_t>(entries.size() / cull::kRunEntryWords);
    t[3] = t[2] * static_cast<std::uint32_t>(sizeof(r::DrawCountRecord));
    for (const DrawRun& run : draw_runs_) t.insert(t.end(), {run.first, run.count});
    t.insert(t.end(), entries.begin(), entries.end());
    // the commands recorded: one per run where its keys drew one each
    stats_.draws -= camera_members - camera_count;
    stats_.shadow_draws -= shadow_members - shadow_count;
    stats_.draw_runs = n;
    stats_.run_keys = camera_members + shadow_members;
}

void Renderer::bind_run_streams(r::CommandList& list, const Bucket& b) const {
    const GpuLod& lod = meshes_->mesh(b.mesh)->lods[b.lod];
    list.set_vertex_buffer(0, meshes_->page(lod.page), 0);
    if (b.layout != 0) list.set_vertex_buffer(1, default_vertex_, 0);
    list.set_index_buffer(meshes_->page(lod.page), lod.index_type, 0);
}

void Renderer::draw_run(r::CommandList& list, std::uint32_t run) const {
    const DrawRun& d = draw_runs_[run];
    run_commands_.fetch_add(1, std::memory_order_relaxed);
    list.draw_indexed_indirect_count(cull_->draws_buffer, d.first, cull_->draws_buffer, draw_ranges_at_ + static_cast<std::uint64_t>(d.range) * sizeof(r::DrawCountRange), d.count);
}

// ---- the canonical lists and the equivalence

namespace {
// Device entries back to slots: the empty record before the records stands for an unreachable one.
std::uint32_t slot_of_entry(std::uint32_t word, std::uint32_t record_step) noexcept {
    const std::uint32_t step = word & kVisibleIndex;
    const std::uint32_t slot = step >= record_step ? (step - record_step) / 15 : kVisibleIndex;
    return (word & ~kVisibleIndex) | slot;
}
}  // namespace

bool Renderer::cull_lists(std::vector<std::uint32_t>& out, std::string& error) {
    out.clear();
    if (!cull_) { error = "no frame rendered"; return false; }
    CullState& c = *cull_;
    std::vector<std::uint32_t> gpu_lists, gpu_args;
    const bool gpu_camera = c.gpu, gpu_shadows = c.gpu && cull_shadows_on_gpu();
    if (c.gpu) {
        device_.wait_idle();
        const std::uint64_t entries = cull_list_entries();
        const std::uint32_t keys = static_cast<std::uint32_t>(c.camera_keys.size() + (gpu_shadows ? c.views : 0u) * c.shadow_keys.size());
        r::BufferDesc rb;
        rb.size = std::max<std::uint64_t>(entries * 8 + static_cast<std::uint64_t>(keys) * 20, 256);
        rb.memory = r::MemoryKind::Readback;
        rb.usage = r::BufferUsage::CopyDest;
        rb.name = "cull-readback";
        const r::BufferHandle readback = device_.create_buffer(rb);
        r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "cull-readback");
        cl->begin();
        const r::BufferBarrier to_copy[] = {{store_buffer_, r::ResourceState::Common, r::ResourceState::CopySource}, {c.args_buffer, r::ResourceState::Common, r::ResourceState::CopySource}};
        cl->barrier({}, to_copy);
        if (store_windows_.empty()) {
            if (entries != 0) cl->copy_buffer(store_buffer_, gpu_list_base_ * 8, readback, 0, entries * 8);
        } else {
            for (const auto* draws : {&buckets_, &shadow_buckets_}) for (const Bucket& b : *draws)
                if (b.gpu_arg != kNone && b.store_count != 0) cl->copy_buffer(store_buffer_, b.store_offset + b.store_list * 8ull, readback, b.first_instance * 8ull, b.store_count * 8ull);
        }
        if (keys != 0) cl->copy_buffer(c.args_buffer, 0, readback, entries * 8, static_cast<std::uint64_t>(keys) * 20);
        const r::BufferBarrier back[] = {{store_buffer_, r::ResourceState::CopySource, r::ResourceState::Common}, {c.args_buffer, r::ResourceState::CopySource, r::ResourceState::Common}};
        cl->barrier({}, back);
        cl->end();
        r::CommandList* lists[] = {cl};
        device_.wait(r::QueueType::Graphics, device_.submit(r::QueueType::Graphics, lists));
        const void* mapped = device_.map(readback);
        if (mapped == nullptr) { error = "the cull readback does not map"; device_.destroy_command_list(cl); device_.destroy(readback); return false; }
        gpu_lists.resize(static_cast<std::size_t>(entries) * 2);
        gpu_args.resize(static_cast<std::size_t>(keys) * 5);
        std::memcpy(gpu_lists.data(), mapped, gpu_lists.size() * 4);
        std::memcpy(gpu_args.data(), static_cast<const std::uint8_t*>(mapped) + entries * 8, gpu_args.size() * 4);
        device_.unmap(readback);
        device_.destroy_command_list(cl);
        device_.destroy(readback);
    }
    const std::uint32_t record_step = c.frame.size() > cull::kFRecordStep ? c.frame[cull::kFRecordStep] : 0u;
    // per view, per bucket that draws instances: its key, its count and index count, then its entries
    auto emit_cpu = [&](const Bucket& b, std::uint32_t view, std::uint32_t key) {
        out.insert(out.end(), {view, key, b.instance_count, meshes_->mesh(b.mesh)->lods[b.lod].index_count});
        for (std::uint32_t k = 0; k < b.instance_count; ++k) out.insert(out.end(), {visible_[b.first_instance + k][0], visible_[b.first_instance + k][1]});
    };
    auto emit_gpu = [&](const Bucket& b, std::uint32_t view) {
        const std::uint32_t* a = gpu_args.data() + static_cast<std::size_t>(b.gpu_arg) * 5;
        if (a[1] == 0) return;
        out.insert(out.end(), {view, b.cull_key, a[1], a[0]});
        for (std::uint32_t k = 0; k < a[1]; ++k) {
            const std::size_t at = static_cast<std::size_t>(b.first_instance + k) * 2;
            out.insert(out.end(), {slot_of_entry(gpu_lists[at], record_step) + b.store_first, gpu_lists[at + 1]});
        }
    };
    // the camera's instance buckets in key order (the D2 order sorts them for the draws)
    // sprite runs carry their first sprite's key: each sprite is listed under its own key instead, one block per key as before runs
    struct Listed { std::uint32_t key; const Bucket* bucket; std::size_t first, count; };
    std::vector<Listed> camera;
    for (const Bucket& b : buckets_) if (b.cull_key != kNone && b.sort_class != 3) camera.push_back({b.cull_key, &b, 0, 0});
    std::vector<std::uint32_t> units(sprite_units_.size());
    for (std::uint32_t i = 0; i < units.size(); ++i) units[i] = i;
    std::stable_sort(units.begin(), units.end(), [&](std::uint32_t a, std::uint32_t b) { return sprite_units_[a].camera_key < sprite_units_[b].camera_key; });
    for (std::size_t i = 0; i < units.size();) {
        std::size_t j = i + 1;
        while (j < units.size() && sprite_units_[units[j]].camera_key == sprite_units_[units[i]].camera_key) ++j;
        camera.push_back({sprite_units_[units[i]].camera_key, nullptr, i, j - i});
        i = j;
    }
    std::stable_sort(camera.begin(), camera.end(), [](const Listed& a, const Listed& b) { return a.key < b.key; });
    for (const Listed& l : camera) {
        if (l.bucket != nullptr) { if (l.bucket->gpu_arg != kNone && gpu_camera) emit_gpu(*l.bucket, 0); else emit_cpu(*l.bucket, 0, l.key); continue; }
        const CullCameraKey& k = c.camera_keys[l.key];
        out.insert(out.end(), {0u, l.key, static_cast<std::uint32_t>(l.count), meshes_->mesh(k.mesh)->lods[k.lod].index_count});
        for (std::size_t m = l.first; m < l.first + l.count; ++m) out.insert(out.end(), {sprite_units_[units[m]].entry[0], sprite_units_[units[m]].entry[1]});
    }
    for (std::size_t v = 0; v < shadow_views_.size(); ++v) {
        const ShadowView& sv = shadow_views_[v];
        std::vector<std::pair<std::uint32_t, const Bucket*>> view;
        for (std::uint32_t bi = sv.first_bucket; bi < sv.first_bucket + sv.bucket_count; ++bi) if (shadow_buckets_[bi].cull_key != kNone) view.emplace_back(shadow_buckets_[bi].cull_key, &shadow_buckets_[bi]);
        std::sort(view.begin(), view.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& [key, b] : view) { if (b->gpu_arg != kNone && gpu_shadows) emit_gpu(*b, static_cast<std::uint32_t>(v) + 1); else emit_cpu(*b, static_cast<std::uint32_t>(v) + 1, key); }
    }
    return true;
}

Renderer::CullMargins Renderer::cull_margins(std::uint32_t view, std::uint32_t slot) const {
    CullMargins m;
    if (!cull_) return m;
    const CullState& c = *cull_;
    if (slot >= c.records.size() || c.frame.size() < cull::kFHeader) return m;
    const std::uint32_t* frame = c.frame.data();
    const cull::Record& r = c.records[slot];
    if ((r.flags & cull::kLive) == 0) return m;
    const auto d = [](const std::uint32_t* w, std::uint32_t i) { return static_cast<double>(cull::fw(w, i)); };
    const auto keep = [](double& into, double apart, double scale) { into = std::min(into, std::fabs(apart) / std::max(scale, 1e-30)); };
    // a sphere (or a box as its centre and support radius) against six planes: how far its surface is from the plane
    const auto planes = [&](const std::uint32_t* p, const double centre[3], double radius, const double half[3]) {
        for (std::uint32_t k = 0; k < 6; ++k) {
            const double dist = d(p, k * 4) * centre[0] + d(p, k * 4 + 1) * centre[1] + d(p, k * 4 + 2) * centre[2] + d(p, k * 4 + 3);
            const double reach = half == nullptr ? radius : std::fabs(d(p, k * 4)) * half[0] + std::fabs(d(p, k * 4 + 1)) * half[1] + std::fabs(d(p, k * 4 + 2)) * half[2];
            keep(m.plane, dist + reach, std::fabs(dist) + reach);
        }
    };
    double anchor[3] = {0, 0, 0};
    const std::uint32_t* p = frame + cull::kFPlanes;
    const std::uint32_t* vw = nullptr;
    if (view != 0) {
        if (view - 1 >= c.views || frame[cull::kFViewsAt] + static_cast<std::size_t>(view) * cull::kViewWords > c.frame.size()) return m;
        vw = frame + frame[cull::kFViewsAt] + static_cast<std::size_t>(view - 1) * cull::kViewWords;
        for (std::uint32_t k = 0; k < 3; ++k) anchor[k] = d(vw, cull::kVAnchor + k);
        p = vw + cull::kVPlanes;
    }
    double lo[3], hi[3];
    for (std::uint32_t k = 0; k < 3; ++k) { lo[k] = static_cast<double>(r.lo[k]) - anchor[k]; hi[k] = static_cast<double>(r.hi[k]) - anchor[k]; }
    if (view != 0 || (frame[cull::kFFlags] & cull::kFrustum) != 0) {
        if ((r.flags & cull::kSphere) != 0) {
            const double centre[3] = {static_cast<double>(r.centre[0]) - anchor[0], static_cast<double>(r.centre[1]) - anchor[1], static_cast<double>(r.centre[2]) - anchor[2]};
            planes(p, centre, static_cast<double>(r.radius), nullptr);
        }
        const double centre[3] = {(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, (lo[2] + hi[2]) / 2}, half[3] = {(hi[0] - lo[0]) / 2, (hi[1] - lo[1]) / 2, (hi[2] - lo[2]) / 2};
        planes(p, centre, 0, half);
    }
    if (vw != nullptr && vw[cull::kVReceivers] != 0) {
        // the receivers' outline and far depth across and along the light
        cull::ShadowOut entries;
        cull::decide_shadow_entries(frame, c.tables.data(), c.records.data(), slot, entries);
        const double margin = d(vw, cull::kVMargin) + (entries.impostor ? d(vw, cull::kVImpostor) : 0.0);
        double x0 = 1e300, x1 = -1e300, y0 = 1e300, y1 = -1e300, nearest = 1e300;
        for (std::uint32_t k = 0; k < 8; ++k) {
            const double cx = (k & 1) != 0 ? hi[0] : lo[0], cy = (k & 2) != 0 ? hi[1] : lo[1], cz = (k & 4) != 0 ? hi[2] : lo[2];
            const double px = cx * d(vw, cull::kVRight) + cy * d(vw, cull::kVRight + 1) + cz * d(vw, cull::kVRight + 2);
            const double py = cx * d(vw, cull::kVUp) + cy * d(vw, cull::kVUp + 1) + cz * d(vw, cull::kVUp + 2);
            const double pz = cx * d(vw, cull::kVDir) + cy * d(vw, cull::kVDir + 1) + cz * d(vw, cull::kVDir + 2);
            x0 = std::min(x0, px); x1 = std::max(x1, px); y0 = std::min(y0, py); y1 = std::max(y1, py); nearest = std::min(nearest, pz);
        }
        const double far = d(vw, cull::kVFar);
        keep(m.plane, nearest - margin - far, std::fabs(nearest) + std::fabs(far) + margin);
        if (std::min(vw[cull::kVEdges], cull::kMaxEdges) >= 3) {
            const double h0 = d(vw, cull::kVHull), h1 = d(vw, cull::kVHull + 1), h2 = d(vw, cull::kVHull + 2), h3 = d(vw, cull::kVHull + 3);
            keep(m.plane, x0 - margin - h1, std::fabs(x0) + std::fabs(h1) + margin);
            keep(m.plane, x1 + margin - h0, std::fabs(x1) + std::fabs(h0) + margin);
            keep(m.plane, y0 - margin - h3, std::fabs(y0) + std::fabs(h3) + margin);
            keep(m.plane, y1 + margin - h2, std::fabs(y1) + std::fabs(h2) + margin);
            for (std::uint32_t e = 0; e < std::min(vw[cull::kVEdges], cull::kMaxEdges); ++e) {
                const double ux = d(vw, cull::kVEdge + e * 4), uy = d(vw, cull::kVEdge + e * 4 + 1), base = d(vw, cull::kVEdge + e * 4 + 2);
                const double lowest = std::min(std::min(ux * x0 + uy * y0, ux * x1 + uy * y0), std::min(ux * x0 + uy * y1, ux * x1 + uy * y1));
                keep(m.plane, lowest - margin - base, std::fabs(lowest) + std::fabs(base) + margin);
            }
        }
    }
    // the projected size against every level's fraction, the impostor's, each cross-fade zone and its 511 fade steps
    const auto lods = [&](const cull::Record& q) {
        if ((q.flags & cull::kAnimate) != 0 || q.lod >= frame[cull::kFTableWords]) return;
        const std::uint32_t* t = c.tables.data() + q.lod;
        const std::uint32_t levels = std::min(t[0], cull::kMaxLevels);
        const bool ortho = (frame[cull::kFFlags] & cull::kOrtho) != 0;
        double a = 0, b = 0;
        if (ortho) { a = static_cast<double>(q.reach2); b = d(frame, cull::kFOrtho2); }
        else {
            const std::uint32_t eye = cull::fades_over_distance(frame, q) ? cull::kFEye : cull::kFLevelEye;
            const double dx = static_cast<double>(q.centre[0]) - d(frame, eye), dy = static_cast<double>(q.centre[1]) - d(frame, eye + 1);
            const double dz = static_cast<double>(q.centre[2]) - d(frame, eye + 2);
            a = static_cast<double>(q.reach2);
            b = std::max(dx * dx + dy * dy + dz * dz, 0.000001) * d(frame, cull::kFTan2);
        }
        if (a <= 0 || b <= 0 || levels == 0) return;
        const double size = std::sqrt(a / b);
        const auto near = [&](double x) { if (x > 0) keep(m.lod, size - x, std::max(size, x)); };
        for (std::uint32_t i = 0; i < levels; ++i) near(d(t, 1 + i));
        const bool impostor = (q.flags & cull::kImpostor) != 0;
        const double last = impostor ? static_cast<double>(q.impostor_fraction) * d(frame, cull::kFImpostorScale) : 0.0;
        near(last);
        if ((frame[cull::kFFlags] & cull::kCrossFade) == 0 || q.fade_width <= 0) return;
        const std::uint32_t total = levels + (impostor ? 1u : 0u);
        for (std::uint32_t pick = 0; pick + 1 < total; ++pick) {
            const double low = std::max(pick + 1 < levels ? d(t, 1 + pick + 1) : 0.0, last);
            const double high = pick == 0 ? std::max(d(t, 1), low * 2) : d(t, 1 + pick);
            const double zone = low + std::clamp(static_cast<double>(q.fade_width), 0.0, 1.0) * (high - low);
            near(zone);
            const double step = (zone - low) / cull::kFadeSteps;
            if (step <= 0) continue;
            const double k = std::round((size - low) / step);
            for (int o = -1; o <= 1; ++o) if (const double n = k + o; n >= 1 && n < cull::kFadeSteps) near(low + n * step);
        }
    };
    lods(r);
    if (r.part0 < c.records.size()) lods(c.records[r.part0]);
    // a shadow view's own sizes: the caster's against its levels, its group's against their heights
    if (cull::ShadowOut own; vw != nullptr && (cull::decide_shadow_entries(frame, c.tables.data(), c.records.data(), slot, own), own.own) && cull::fw(vw, cull::kVLines2) > 0) {
        const auto against = [&](double a, double b, const std::uint32_t* fractions, std::uint32_t count) {
            if (a <= 0 || b <= 0) return;
            const double size = std::sqrt(a / b);
            for (std::uint32_t i = 0; i < count; ++i) if (const double x = d(fractions, i); x > 0) keep(m.lod, size - x, std::max(size, x));
        };
        const cull::Record& q = *own.picked;
        if (q.lod < frame[cull::kFTableWords]) against(static_cast<double>(q.reach2), static_cast<double>(cull::view_lines2(vw, q.lo, q.hi)), c.tables.data() + q.lod + 1, own.levels);
        if (r.group < frame[cull::kFGroups] && static_cast<std::size_t>(r.group + 1) * cull::kGroupInfoWords <= c.group_info.size()) {
            const std::uint32_t* info = c.group_info.data() + static_cast<std::size_t>(r.group) * cull::kGroupInfoWords;
            const float half = cull::fw(info, cull::kGHalf);
            float glo[3], ghi[3];
            for (std::uint32_t k = 0; k < 3; ++k) { glo[k] = cull::fw(info, cull::kGPoint + k) - half; ghi[k] = cull::fw(info, cull::kGPoint + k) + half; }
            against(static_cast<double>(half * half) * d(frame, cull::kFGroupBias2), static_cast<double>(cull::view_lines2(vw, glo, ghi)), info + cull::kGHeights, std::min(info[cull::kGLevels], cull::kGroupLevels) - (info[cull::kGLevels] != 0 ? 1u : 0u));
        }
    }
    m.known = true;
    return m;
}

std::size_t Renderer::cull_foreign_local_entries() const noexcept {
    if (!cull_) return 0;
    std::size_t total = 0;
    for (const CullState::SyncChunk& ch : cull_->sync) total += ch.foreign_local.size();
    return total;
}

}  // namespace jage::renderer
