// source: giesen2009, lagarde2012, unity2026-probes, own, manual 15 "Reflection probes"
#include "jage/renderer/reflection_probes.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <string>
#include <utility>

#include "jage/core/diagnostics.hpp"

namespace jage::renderer {

namespace {
// `count` set bits starting at bit `first` of a word
std::uint64_t bit_run(std::uint32_t first, std::uint32_t count) noexcept {
    const std::uint64_t ones = count >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << count) - 1;
    return ones << first;
}

// Giesen 2009: each step doubles the gap between bit groups, 8, 4, 2, 1 places
constexpr std::uint32_t kSpreadMasks[4] = {0x00FF00FFu, 0x0F0F0F0Fu, 0x33333333u, 0x55555555u};

std::uint32_t spread_to_even_bits(std::uint32_t v) noexcept {
    v &= 0xFFFFu;
    std::uint32_t gap = 8;
    for (const std::uint32_t mask : kSpreadMasks) {
        v = (v | (v << gap)) & mask;
        gap /= 2;
    }
    return v;
}

std::uint32_t gather_even_bits(std::uint32_t v) noexcept {
    v &= kSpreadMasks[3];
    std::uint32_t gap = 1;
    for (int step = 2; step >= 0; --step) {
        v = (v | (v >> gap)) & kSpreadMasks[step];
        gap *= 2;
    }
    return (v | (v >> 8)) & 0xFFFFu;
}
}

std::uint32_t ceil_log2(std::uint32_t v) noexcept { return v <= 1 ? 0u : static_cast<std::uint32_t>(std::bit_width(v - 1)); }

BuddyAllocator::BuddyAllocator(int level_count, int branching_order)
    : shift_(static_cast<std::uint32_t>(std::clamp(branching_order, 1, 6))) {
    // level 0 is one full sibling group: a 2 x 2 tiling of the largest block for order 2
    const int levels = std::clamp(level_count, 0, static_cast<int>(30 / shift_));
    tiers_.resize(static_cast<std::size_t>(levels));
    for (int level = 0; level < levels; ++level) {
        const std::uint64_t blocks = std::uint64_t{1} << (shift_ * static_cast<std::uint32_t>(level + 1));
        const std::size_t words = static_cast<std::size_t>((blocks + 63) / 64);
        tiers_[static_cast<std::size_t>(level)].words.assign(words, 0);
        tiers_[static_cast<std::size_t>(level)].place.assign(words, -1);
    }
    if (levels > 0) mark_free(tiers_[0], 0, 1u << shift_);
}

void BuddyAllocator::mark_free(Tier& tier, std::uint32_t first, std::uint32_t count) {
    const std::uint32_t word = first / 64;
    std::uint64_t& bits = tier.words[word];
    const bool was_full = bits == 0;
    bits |= bit_run(first % 64, count);
    if (was_full && bits != 0) {
        tier.place[word] = static_cast<std::int32_t>(tier.stocked.size());
        tier.stocked.push_back(static_cast<std::int32_t>(word));
    }
}

void BuddyAllocator::mark_used(Tier& tier, std::uint32_t first, std::uint32_t count) {
    const std::uint32_t word = first / 64;
    std::uint64_t& bits = tier.words[word];
    bits &= ~bit_run(first % 64, count);
    const std::int32_t at = tier.place[word];
    if (bits != 0 || at < 0) return;
    // swap the last stocked word into the vacated slot
    const std::int32_t moved = tier.stocked.back();
    tier.stocked[static_cast<std::size_t>(at)] = moved;
    tier.place[static_cast<std::size_t>(moved)] = at;
    tier.stocked.pop_back();
    tier.place[word] = -1;
}

bool BuddyAllocator::try_allocate(int requested_level, BuddyAllocation& out) {
    if (requested_level < 0 || requested_level >= level_count()) return false;
    int level = requested_level;
    while (level >= 0 && tiers_[static_cast<std::size_t>(level)].stocked.empty()) --level;
    if (level < 0) return false;
    Tier& source = tiers_[static_cast<std::size_t>(level)];
    const auto word = static_cast<std::uint32_t>(source.stocked.back());
    std::uint32_t block = word * 64 + static_cast<std::uint32_t>(std::countr_zero(source.words[word]));
    mark_used(source, block, 1);
    const std::uint32_t fanout = 1u << shift_;
    for (; level < requested_level; ++level) {
        block <<= shift_;
        mark_free(tiers_[static_cast<std::size_t>(level + 1)], block + 1, fanout - 1);
    }
    out = BuddyAllocation{requested_level, static_cast<int>(block)};
    return true;
}

// Reclaim an exact square after a trial placement, splitting any merged ancestor on its path.
bool BuddyAllocator::try_reserve(BuddyAllocation allocation) {
    if (allocation.level < 0 || allocation.level >= level_count() || allocation.index < 0) return false;
    const auto index = static_cast<std::uint32_t>(allocation.index);
    const auto at = [&](int level) { return index >> (shift_ * static_cast<std::uint32_t>(allocation.level - level)); };
    const std::uint32_t fanout = 1u << shift_;
    for (int level = allocation.level; level >= 0; --level) {
        Tier& tier = tiers_[static_cast<std::size_t>(level)];
        const std::uint32_t block = at(level);
        if (block / 64 >= tier.words.size()) return false;
        if ((tier.words[block / 64] & bit_run(block % 64, 1)) == 0) continue;
        mark_used(tier, block, 1);
        while (level < allocation.level) {
            ++level;
            Tier& child = tiers_[static_cast<std::size_t>(level)];
            mark_free(child, at(level) & ~(fanout - 1), fanout);
            mark_used(child, at(level), 1);
        }
        return true;
    }
    return false;
}

void BuddyAllocator::free(BuddyAllocation allocation) {
    if (allocation.level < 0 || allocation.level >= level_count() || allocation.index < 0) return;
    const std::uint32_t fanout = 1u << shift_;
    auto block = static_cast<std::uint32_t>(allocation.index);
    if (block / 64 >= tiers_[static_cast<std::size_t>(allocation.level)].words.size()) return;
    for (int level = allocation.level;; --level) {
        Tier& tier = tiers_[static_cast<std::size_t>(level)];
        mark_free(tier, block, 1);
        if (level == 0) return;
        const std::uint32_t first_sibling = block & ~(fanout - 1);
        const std::uint64_t family = bit_run(first_sibling % 64, fanout);
        if ((tier.words[first_sibling / 64] & family) != family) return;
        mark_used(tier, first_sibling, fanout);
        block >>= shift_;
    }
}

std::uint32_t encode_morton2d(std::uint32_t x, std::uint32_t y) noexcept { return spread_to_even_bits(x) | (spread_to_even_bits(y) << 1); }
std::array<std::uint32_t, 2> decode_morton2d(std::uint32_t code) noexcept { return {gather_even_bits(code), gather_even_bits(code >> 1)}; }

std::vector<float> downsample_probe_strip(std::uint32_t source_face, std::uint32_t face, const std::function<float(std::uint32_t, std::uint32_t, int)>& texel) {
    std::vector<float> out(static_cast<std::size_t>(face) * 6 * face * 4, 0.0f);
    if (source_face == 0 || face == 0) return out;
    // the source texels [lo, hi) an output texel covers along one axis of a face (at least one)
    auto span = [&](std::uint32_t i) {
        const std::uint32_t lo = static_cast<std::uint32_t>(static_cast<std::uint64_t>(i) * source_face / face);
        const std::uint32_t hi = static_cast<std::uint32_t>((static_cast<std::uint64_t>(i) + 1) * source_face / face);
        return std::pair<std::uint32_t, std::uint32_t>{lo, std::max(hi, lo + 1)};
    };
    for (std::uint32_t y = 0; y < face; ++y) {
        const auto [y0, y1] = span(y);
        for (std::uint32_t x = 0; x < face * 6; ++x) {
            const std::uint32_t origin = (x / face) * source_face;
            const auto [x0, x1] = span(x % face);
            const float count = static_cast<float>((x1 - x0) * (y1 - y0));
            for (int c = 0; c < 4; ++c) {
                float sum = 0;
                for (std::uint32_t sy = y0; sy < y1; ++sy) for (std::uint32_t sx = x0; sx < x1; ++sx) sum += texel(origin + sx, sy, c);
                out[(static_cast<std::size_t>(y) * face * 6 + x) * 4 + static_cast<std::size_t>(c)] = sum / count;
            }
        }
    }
    return out;
}

ProbeChainLayout probe_chain_layout(std::uint32_t face_size) noexcept {
    ProbeChainLayout chain;
    if (face_size == 0 || face_size > std::numeric_limits<std::uint32_t>::max() / 6) return chain;
    chain.face_size = face_size;
    chain.mips = kReflectionProbeMips;
    // The interior must hold at least as many texels as all six faces together.
    const std::uint64_t texels = std::uint64_t{6} * face_size * face_size;
    std::uint32_t side = std::max(4u, 1u << ceil_log2(face_size));
    while (std::uint64_t{side - 2} * (side - 2) < texels) side *= 2;
    chain.height = side;
    for (std::uint32_t mip = 0; mip < chain.mips; ++mip) {
        chain.size[mip] = side;
        chain.offset[mip] = chain.width;
        chain.width += side;
        side = std::max(side / 2, 4u);
    }
    return chain;
}

ProbeAtlas::ProbeAtlas(std::uint32_t max_texture_size)
    : allocator_(static_cast<int>(std::bit_width(std::max(max_texture_size, 1u)) - 1) - 2, 2) {}

std::uint32_t ProbeAtlas::block_side(int level) const noexcept {
    return 1u << static_cast<std::uint32_t>(std::max(allocator_.level_count() + 1 - level, 0));
}

std::array<float, 4> ProbeAtlas::scale_offset(int level, int index, bool include_padding, bool yflip) const noexcept {
    const std::uint32_t side = block_side(level);
    const std::array<std::uint32_t, 2> cell = decode_morton2d(static_cast<std::uint32_t>(index));
    const std::uint32_t border = include_padding ? 0u : 1u;
    const float w = static_cast<float>(width_), h = static_cast<float>(height_);
    const float inner = static_cast<float>(side - 2 * border);
    const float u = static_cast<float>(cell[0] * side + border) / w;
    const float v = static_cast<float>(cell[1] * side + border) / h;
    return {inner / w, inner / h, u, yflip ? 1.0f - v - inner / h : v};
}

bool ProbeAtlas::place(const ProbeAtlasInput& in, Resident& out, std::int64_t frame_index, ProbeAtlasFrame& frame) {
    const ProbeChainLayout chain = probe_chain_layout(in.size);
    if (!chain.mips || chain.height > block_side(0)) return false;
    out.face = in.size;
    out.mips = chain.mips;
    const auto allocate = [&] {
        for (std::uint32_t mip = 0; mip < chain.mips; ++mip) {
            const int level = allocator_.level_count() + 1 - std::countr_zero(chain.size[mip]);
            if (allocator_.try_allocate(level, out.block[mip])) continue;
            for (std::uint32_t undo = 0; undo < mip; ++undo) allocator_.free(out.block[undo]);
            return false;
        }
        return true;
    };
    if (allocate()) return true;

    std::vector<std::pair<std::int64_t, std::uint64_t>> idle;
    for (const auto& [id, r] : cache_) if (r.seen != frame_index) idle.emplace_back(r.seen, id);
    std::sort(idle.begin(), idle.end());
    std::size_t tried = 0;
    bool fits = false;
    while (!fits && tried < idle.size()) {
        release(cache_.find(idle[tried++].second)->second);
        fits = allocate();
    }
    // Keep every chain the new squares missed, including all of them on failure.
    while (tried != 0) {
        const auto it = cache_.find(idle[--tried].second);
        const Resident& r = it->second;
        std::uint32_t mip = 0;
        while (mip < r.mips && allocator_.try_reserve(r.block[mip])) ++mip;
        if (mip == r.mips) continue;
        while (mip != 0) allocator_.free(r.block[--mip]);
        frame.evicted.push_back(it->first);
        cache_.erase(it);
    }
    return fits;
}

void ProbeAtlas::release(const Resident& r) {
    for (std::uint32_t mip = 0; mip < r.mips; ++mip) allocator_.free(r.block[mip]);
}

void ProbeAtlas::retry_blits(std::span<const ProbeAtlasBlit> missed) {
    for (const ProbeAtlasBlit& b : missed) {
        if (b.mip != 0) continue;
        if (auto it = cache_.find(b.id); it != cache_.end()) it->second.dirty = true;
    }
}

ProbeAtlasFrame ProbeAtlas::update(std::span<const ProbeAtlasInput> visible, std::uint32_t max_probes, const std::map<std::uint64_t, ProbeAtlasInput>& current, std::int64_t frame_index) {
    ProbeAtlasFrame frame;
    frame.old_width = width_;
    frame.old_height = height_;

    for (auto it = cache_.begin(); it != cache_.end();) {
        const Resident& r = it->second;
        const auto now = current.find(it->first);
        const bool gone = now == current.end() || !now->second.has_texture;
        if (!gone && now->second.size == r.face) { ++it; continue; }
        release(r);
        frame.evicted.push_back(it->first);
        it = cache_.erase(it);
    }

    // Protect the whole visible selection before placing the first newcomer.
    std::uint32_t ready = 0;
    for (const ProbeAtlasInput& in : visible) {
        if (ready == max_probes) break;
        if (!in.has_texture) continue;
        ++ready;
        if (auto it = cache_.find(in.id); it != cache_.end()) it->second.seen = frame_index;
    }
    std::vector<std::pair<std::uint32_t, const Resident*>> shown;
    shown.reserve(ready);
    // the cap counts probes with a capture: one still capturing never takes a ready one's place
    for (std::size_t i = 0; i < visible.size() && shown.size() < max_probes; ++i) {
        const ProbeAtlasInput& in = visible[i];
        if (!in.has_texture) continue;
        auto it = cache_.find(in.id);
        bool refill = true;
        if (it == cache_.end()) {
            Resident fresh;
            if (!place(in, fresh, frame_index, frame)) {
                frame.full_warning = true;
                if (warned_.insert(in.id).second) {
                    core::emit(core::Severity::Warning, "renderer", "reflection probes: no room in the atlas for probe " + std::to_string(in.id) + " (" + std::to_string(in.size) + " per face); it is left out until blocks free up");
                }
                continue;
            }
            warned_.erase(in.id);
            it = cache_.emplace(in.id, fresh).first;
        } else {
            refill = it->second.dirty || it->second.texture != in.texture || it->second.revision != in.update_count || it->second.intensity != in.intensity;
        }
        Resident& r = it->second;
        r.seen = frame_index;
        if (refill) {
            r.dirty = false;
            r.texture = in.texture;
            r.revision = in.update_count;
            r.intensity = in.intensity;
            for (std::uint32_t mip = 0; mip < r.mips; ++mip) {
                const std::uint32_t side = block_side(r.block[mip].level);
                const std::array<std::uint32_t, 2> cell = decode_morton2d(static_cast<std::uint32_t>(r.block[mip].index));
                frame.blits.push_back(ProbeAtlasBlit{in.id, mip, cell[0] * side, cell[1] * side, side, in.intensity});
            }
        }
        shown.emplace_back(static_cast<std::uint32_t>(i), &r);
    }

    // Only a new placement can extend the atlas. Its first upload covers every square.
    for (const ProbeAtlasBlit& b : frame.blits) {
        width_ = std::max(width_, std::bit_ceil(b.x + b.size));
        height_ = std::max(height_, std::bit_ceil(b.y + b.size));
    }
    frame.width = width_;
    frame.height = height_;
    frame.grew = width_ != frame.old_width || height_ != frame.old_height;

    for (const auto& [input, r] : shown) {
        ProbeAtlasRecord record;
        record.id = visible[input].id;
        record.input = input;
        record.mip_count = r->mips;
        for (std::uint32_t mip = 0; mip < r->mips; ++mip) {
            const std::array<float, 4> rect = scale_offset(r->block[mip].level, r->block[mip].index, false, false);
            std::copy(rect.begin(), rect.end(), record.mip_scale_offset[mip]);
        }
        frame.records.push_back(record);
    }
    return frame;
}

void probe_world_bounds(const ExtractedReflectionProbe& p, bool rotation, schema::Vec3& lo, schema::Vec3& hi) noexcept {
    const schema::Quat q = rotation ? p.rotation : schema::Quat{};
    lo = {1e30f, 1e30f, 1e30f}; hi = {-1e30f, -1e30f, -1e30f};
    for (int i = 0; i < 8; ++i) {
        const float x = static_cast<float>(((i << 1) & 2) - 1), y = static_cast<float>((i & 2) - 1), z = static_cast<float>(((i >> 1) & 2) - 1);
        const schema::Vec3 c = rotate(q, {p.extents.x * x, p.extents.y * y, p.extents.z * z});
        const schema::Vec3 w{c.x + p.center.x, c.y + p.center.y, c.z + p.center.z};
        lo = {std::min(lo.x, w.x), std::min(lo.y, w.y), std::min(lo.z, w.z)};
        hi = {std::max(hi.x, w.x), std::max(hi.y, w.y), std::max(hi.z, w.z)};
    }
}

std::vector<std::uint32_t> visible_reflection_probes(std::span<const ExtractedReflectionProbe> probes, const Frustum& frustum, bool rotation, std::uint32_t max) {
    std::vector<std::uint32_t> out;
    for (std::size_t i = 0; i < probes.size(); ++i) {
        schema::Vec3 lo, hi;
        probe_world_bounds(probes[i], rotation, lo, hi);
        if (frustum.intersects_box(lo, hi)) out.push_back(static_cast<std::uint32_t>(i));
    }
    auto volume = [&](std::uint32_t i) { const schema::Vec3& e = probes[i].extents; return 8.0 * static_cast<double>(e.x) * static_cast<double>(e.y) * static_cast<double>(e.z); };
    std::stable_sort(out.begin(), out.end(), [&](std::uint32_t a, std::uint32_t b) {
        if (probes[a].probe.importance != probes[b].probe.importance) return probes[a].probe.importance > probes[b].probe.importance;
        if (volume(a) != volume(b)) return volume(a) < volume(b);
        return probes[a].entity < probes[b].entity;
    });
    if (out.size() > max) out.resize(max);
    return out;
}

GpuReflectionProbe gpu_reflection_probe(const ExtractedReflectionProbe& p, const ProbeAtlasRecord& r) noexcept {
    GpuReflectionProbe g{};
    g.box_max[0] = p.center.x + p.extents.x; g.box_max[1] = p.center.y + p.extents.y; g.box_max[2] = p.center.z + p.extents.z; g.box_max[3] = p.probe.blend_distance;
    g.box_min[0] = p.center.x - p.extents.x; g.box_min[1] = p.center.y - p.extents.y; g.box_min[2] = p.center.z - p.extents.z; g.box_min[3] = static_cast<float>(p.probe.importance);
    g.position[0] = p.position.x; g.position[1] = p.position.y; g.position[2] = p.position.z;
    g.position[3] = (p.probe.box_projection ? 1.0f : -1.0f) * static_cast<float>(r.mip_count);
    const schema::Quat inv = inverse(p.rotation);
    g.rotation[0] = inv.x; g.rotation[1] = inv.y; g.rotation[2] = inv.z; g.rotation[3] = inv.w;
    for (std::uint32_t m = 0; m < kReflectionProbeMips; ++m) for (int k = 0; k < 4; ++k) g.mip_scale_offset[m][k] = r.mip_scale_offset[m][k];
    return g;
}

namespace {
schema::Vec3 box_center(const GpuReflectionProbe& p) { return {p.box_min[0] + (p.box_max[0] - p.box_min[0]) / 2, p.box_min[1] + (p.box_max[1] - p.box_min[1]) / 2, p.box_min[2] + (p.box_max[2] - p.box_min[2]) / 2}; }
schema::Quat rotation_of(const GpuReflectionProbe& p) { return {p.rotation[0], p.rotation[1], p.rotation[2], p.rotation[3]}; }
}  // namespace

schema::Vec3 probe_local_position(const schema::Vec3& position, const GpuReflectionProbe& p) noexcept {
    const schema::Vec3 c = box_center(p);
    const schema::Vec3 r = rotate(rotation_of(p), {position.x - c.x, position.y - c.y, position.z - c.z});
    return {r.x + c.x, r.y + c.y, r.z + c.z};
}

float probe_weight(const schema::Vec3& position, const GpuReflectionProbe& p) noexcept {
    const float blend = p.box_max[3];
    const float wx = std::min(position.x - p.box_min[0], p.box_max[0] - position.x) / blend;
    const float wy = std::min(position.y - p.box_min[1], p.box_max[1] - position.y) / blend;
    const float wz = std::min(position.z - p.box_min[2], p.box_max[2] - position.z) / blend;
    const float w = std::min(wx, std::min(wy, wz));
    return std::isnan(w) ? 0.0f : std::clamp(w, 0.0f, 1.0f);
}

schema::Vec3 box_projected_direction(const schema::Vec3& r, const schema::Vec3& position, const GpuReflectionProbe& p) noexcept {
    if (p.position[3] <= 0.0f) return r;
    const float bx = r.x > 0.0f ? p.box_max[0] : p.box_min[0], by = r.y > 0.0f ? p.box_max[1] : p.box_min[1], bz = r.z > 0.0f ? p.box_max[2] : p.box_min[2];
    const float fa = std::min(std::min((bx - position.x) / r.x, (by - position.y) / r.y), (bz - position.z) / r.z);
    return {position.x - p.position[0] + r.x * fa, position.y - p.position[1] + r.y * fa, position.z - p.position[2] + r.z * fa};
}

schema::Vec3 box_projected_direction_rotated(const schema::Vec3& r, const schema::Vec3& position, const GpuReflectionProbe& p) noexcept {
    const schema::Quat q = rotation_of(p);
    const schema::Vec3 turned = rotate(q, r);
    const schema::Quat back{-q.x, -q.y, -q.z, q.w};
    return rotate(back, box_projected_direction(turned, position, p));
}

ProbeBlend blend_reflection_probes(const schema::Vec3& position, std::span<const GpuReflectionProbe> probes, bool rotation) noexcept {
    ProbeBlend out;
    out.weights.assign(probes.size(), 0.0f);
    float total = 0.0f;
    for (std::size_t i = 0; i < probes.size() && total < kProbeCovered; ++i) {
        const schema::Vec3 pos = rotation ? probe_local_position(position, probes[i]) : position;
        const float levels = std::abs(probes[i].position[3]);
        const float share = 1.0f - 2.0f * (levels - std::floor(levels));
        const float w = std::min(probe_weight(pos, probes[i]) * share, 1.0f - total);
        out.weights[i] = w;
        total += w;
    }
    out.environment = total < kProbeCovered ? 1.0f - total : 0.0f;
    return out;
}

int renderer_reflection_probe(const schema::Vec3& lo, const schema::Vec3& hi, std::span<const GpuReflectionProbe> probes, bool rotation) noexcept {
    int best = -1;
    double best_volume = 0, best_overlap = 0;
    float best_importance = 0;
    for (std::size_t i = 0; i < probes.size(); ++i) {
        const GpuReflectionProbe& p = probes[i];
        // the renderer's bounds in the probe's frame (turned about the box centre when rotation is on)
        schema::Vec3 rlo{1e30f, 1e30f, 1e30f}, rhi{-1e30f, -1e30f, -1e30f};
        for (int c = 0; c < 8; ++c) {
            const schema::Vec3 corner{(c & 1) ? hi.x : lo.x, (c & 2) ? hi.y : lo.y, (c & 4) ? hi.z : lo.z};
            const schema::Vec3 q = rotation ? probe_local_position(corner, p) : corner;
            rlo = {std::min(rlo.x, q.x), std::min(rlo.y, q.y), std::min(rlo.z, q.z)};
            rhi = {std::max(rhi.x, q.x), std::max(rhi.y, q.y), std::max(rhi.z, q.z)};
        }
        const double ox = static_cast<double>(std::min(rhi.x, p.box_max[0])) - static_cast<double>(std::max(rlo.x, p.box_min[0]));
        const double oy = static_cast<double>(std::min(rhi.y, p.box_max[1])) - static_cast<double>(std::max(rlo.y, p.box_min[1]));
        const double oz = static_cast<double>(std::min(rhi.z, p.box_max[2])) - static_cast<double>(std::max(rlo.z, p.box_min[2]));
        if (ox < 0 || oy < 0 || oz < 0) continue;
        const double overlap = ox * oy * oz;
        const double volume = static_cast<double>(p.box_max[0] - p.box_min[0]) * static_cast<double>(p.box_max[1] - p.box_min[1]) * static_cast<double>(p.box_max[2] - p.box_min[2]);
        const float importance = p.box_min[3];
        bool better = best < 0;
        if (!better && importance != best_importance) better = importance > best_importance;
        else if (!better && volume != best_volume) better = volume < best_volume;
        else if (!better) better = overlap > best_overlap;
        if (better) { best = static_cast<int>(i); best_volume = volume; best_overlap = overlap; best_importance = importance; }
    }
    return best;
}

}  // namespace jage::renderer
