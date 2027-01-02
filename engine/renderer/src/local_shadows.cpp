// source: own, manual 15 "Local light shadows"

// Spot and point lights' shadows in an atlas of their own: stable tiles, drawn again only when something in range changes.
#include "local_shadows.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <span>
#include <string>
#include <utility>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/renderer.hpp"
#include "cull_stage.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace local_shadows {
namespace {
std::uint64_t code(std::uint32_t x, std::uint32_t y) noexcept { return (static_cast<std::uint64_t>(y) << 32) | x; }
void insert_sorted(std::vector<std::uint64_t>& v, std::uint64_t c) { v.insert(std::lower_bound(v.begin(), v.end(), c), c); }
bool erase_sorted(std::vector<std::uint64_t>& v, std::uint64_t c) {
    const auto it = std::lower_bound(v.begin(), v.end(), c);
    if (it == v.end() || *it != c) return false;
    v.erase(it);
    return true;
}
std::uint32_t floor_pow2(std::uint32_t v) noexcept { return v == 0 ? 0u : std::bit_floor(v); }
// the squared distance from a point to a box
float box_distance2(const schema::Vec3& p, const Box& b) noexcept {
    const float dx = std::max({b.lo.x - p.x, 0.0f, p.x - b.hi.x}), dy = std::max({b.lo.y - p.y, 0.0f, p.y - b.hi.y}), dz = std::max({b.lo.z - p.z, 0.0f, p.z - b.hi.z});
    return dx * dx + dy * dy + dz * dz;
}
}  // namespace

bool touches(const Request& r, const Box& b) noexcept {
    if (box_distance2(r.position, b) > r.range * r.range) return false;
    if (r.faces != 1) return true;
    const schema::Vec3 lo{b.lo.x - r.position.x, b.lo.y - r.position.y, b.lo.z - r.position.z}, hi{b.hi.x - r.position.x, b.hi.y - r.position.y, b.hi.z - r.position.z};
    return r.frustum.intersects_box(lo, hi);
}

std::uint32_t guard_texels(std::uint32_t filter, std::uint32_t face, std::uint32_t extra_guard) noexcept { return std::min(std::max(std::min(filter, 3u) + 2u, extra_guard), face / 8); }

std::uint64_t procedural_digest(const ProceduralDraw& d, std::uint64_t seed) noexcept {
    const auto f = [](float v) { return static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(v)); };
    std::uint64_t h = core::hash_combine(seed, (static_cast<std::uint64_t>(d.mesh) << 32) | d.material);
    h = core::hash_combine(h, (static_cast<std::uint64_t>(d.index_count) << 32) | d.instance_count);
    h = core::hash_combine(h, (f(d.bounds_min.x) << 32) | f(d.bounds_min.y));
    h = core::hash_combine(h, (f(d.bounds_min.z) << 32) | f(d.bounds_max.x));
    h = core::hash_combine(h, d.content);
    return core::hash_combine(h, (f(d.bounds_max.y) << 32) | f(d.bounds_max.z));
}

void TileAllocator::reset(std::uint32_t side) {
    side_ = side;
    used_ = 0;
    free_.clear();
    if (side == 0) return;
    std::uint32_t levels = 1;
    for (std::uint32_t s = side; s > kFloorFace; s /= 2) ++levels;
    free_.resize(levels);
    free_[0].push_back(code(0, 0));
}

std::uint32_t TileAllocator::level_of(std::uint32_t size) const noexcept {
    std::uint32_t l = 0;
    for (std::uint32_t s = side_; s > size && l + 1 < free_.size(); s /= 2) ++l;
    return l;
}

bool TileAllocator::allocate(std::uint32_t size, std::uint32_t& x, std::uint32_t& y) {
    if (side_ == 0 || size == 0 || size > side_ || !std::has_single_bit(size) || (side_ >> level_of(size)) != size) return false;
    const std::uint32_t want = level_of(size);
    std::uint32_t l = want + 1;
    while (l-- > 0 && free_[l].empty()) {}
    if (l > want || free_[l].empty()) return false;
    std::uint64_t c = free_[l].front();
    free_[l].erase(free_[l].begin());
    std::uint32_t bx = static_cast<std::uint32_t>(c & 0xFFFFFFFFu), by = static_cast<std::uint32_t>(c >> 32);
    for (; l < want; ++l) {
        const std::uint32_t half = (side_ >> l) / 2;
        insert_sorted(free_[l + 1], code(bx + half, by));
        insert_sorted(free_[l + 1], code(bx, by + half));
        insert_sorted(free_[l + 1], code(bx + half, by + half));
    }
    x = bx;
    y = by;
    used_ += static_cast<std::uint64_t>(size) * size;
    return true;
}

void TileAllocator::release(std::uint32_t x, std::uint32_t y, std::uint32_t size) {
    if (side_ == 0 || size == 0) return;
    std::uint32_t l = level_of(size);
    used_ -= std::min<std::uint64_t>(used_, static_cast<std::uint64_t>(size) * size);
    insert_sorted(free_[l], code(x, y));
    // merge with the three buddies while they are free
    while (l > 0) {
        const std::uint32_t s = side_ >> l, p = s * 2, px = x & ~(p - 1), py = y & ~(p - 1);
        const std::uint64_t q[4] = {code(px, py), code(px + s, py), code(px, py + s), code(px + s, py + s)};
        bool all = true;
        for (const std::uint64_t c : q) all = all && std::binary_search(free_[l].begin(), free_[l].end(), c);
        if (!all) break;
        for (const std::uint64_t c : q) (void)erase_sorted(free_[l], c);
        --l;
        insert_sorted(free_[l], code(px, py));
        x = px;
        y = py;
    }
}

float projected_diameter(float radius, float distance, float tan_half, bool orthographic, float ortho_half, float height) noexcept {
    if (orthographic) return ortho_half > 0 ? height * radius / ortho_half : std::numeric_limits<float>::infinity();
    const float d2 = distance * distance - radius * radius;
    if (!(d2 > 0) || !(tan_half > 0)) return std::numeric_limits<float>::infinity();
    return height * radius / (std::sqrt(d2) * tan_half);
}

std::uint32_t face_for_screen(float diameter, std::uint32_t current, std::uint32_t cap) noexcept {
    cap = std::max(floor_pow2(cap), kFloorFace);
    const std::uint32_t lowest = std::min(kMinFace, cap);
    if (!(diameter < static_cast<float>(cap))) return cap;
    // fixed float thresholds, no libm: the same face on every machine
    constexpr float kHold = 1.68179283f;      // 2^0.75
    constexpr float kHalfStep = 1.41421356f;  // 2^0.5, between two powers of two
    if (current >= lowest && current <= cap && diameter < static_cast<float>(current) * kHold && diameter > static_cast<float>(current) / kHold) return current;
    std::uint32_t face = lowest;
    while (face < cap && diameter >= static_cast<float>(face) * kHalfStep) face *= 2;
    return face;
}

void Cache::clear() {
    tiles_.reset(0);
    entries_.clear();
    changed_.clear();
    switched_.clear();
    asks_.clear();
    shrink_ = 0;
}

void Cache::share_faces(Entry& e) {
    if (e.picks.cube_texel == 0) return;
    auto [first, last] = entries_.equal_range(e.request.key);
    for (auto it = first; it != last; ++it) {
        Entry& a = it->second;
        if (!a.content || a.dirty || a.captured || a.peer || a.listed || a.casters) continue;
        if (a.size != e.size || a.request.params != e.request.params || a.picks.cube_texel != e.picks.cube_texel) continue;
        for (std::uint32_t f = 0; f < e.request.faces; ++f) {
            if (a.picks.faces[f] != e.picks.faces[f]) continue;
            e.shared |= 1u << f;
            e.x[f] = a.x[f];
            e.y[f] = a.y[f];
        }
        if (!e.shared) continue;
        a.shared = e.shared;
        a.peer = &e;
        e.peer = &a;
        return;
    }
}

void Cache::release(Entry& e) {
    if (e.allocated) for (std::uint32_t f = 0; f < e.request.faces; ++f)
        if ((e.shared & (1u << f)) == 0) tiles_.release(e.x[f], e.y[f], e.size);
    if (e.peer) {
        e.peer->peer = nullptr;
        e.peer->shared = 0;
        e.peer = nullptr;
        e.shared = 0;
    }
    e.allocated = e.content = false;
}

void Cache::plan(std::span<const Request> requests, const Settings& settings, std::vector<Grant>& grants, const Picks& resolve) {
    counts_ = {};
    resized_ = false;
    last_ = settings;
    if (settings.signature != signature_) { clear(); signature_ = settings.signature; }
    const std::uint32_t cap = std::max(floor_pow2(settings.face_cap), kFloorFace);
    const std::uint32_t side_cap = std::clamp(floor_pow2(settings.atlas_cap), kMinSide, 16384u);
    const std::size_t n = requests.size();
    grants.assign(n, Grant{});
    std::vector<std::uint32_t> size(n), wanted(n);
    std::uint64_t area = 0;
    const std::uint64_t camera = settings.track ? 0 : std::max<std::uint64_t>(1, settings.camera);
    std::erase_if(asks_, [&](const auto& row) { return !entries_.contains(row.first); });
    for (std::size_t i = 0; i < n; ++i) {
        std::uint32_t w = cap;
        if (settings.by_screen) {
            // the camera that sees a lamp largest sets its face, one of the screen before any other
            Ask& ask = asks_[requests[i].key];
            const float diameter = settings.capture ? 0.0f : requests[i].diameter;
            const bool screen = settings.screen && !settings.capture, stale = frame - ask.frame > kUnseenFrames;
            const bool leads = screen != ask.screen ? screen : ask.camera == camera || diameter > ask.diameter;
            if (ask.face == 0 || (!settings.capture && (stale || leads))) ask = {face_for_screen(requests[i].diameter, ask.face, cap), diameter, camera, frame, screen};
            w = std::min(ask.face, cap);
        }
        wanted[i] = size[i] = w;
        area += static_cast<std::uint64_t>(requests[i].faces) * (requests[i].moving ? 2u : 1u) * w * w;
    }
    // the budget: the smallest on screen halve first, a step at a time down to the floor, and only then a light goes without a tile
    const std::uint64_t budget = static_cast<std::uint64_t>(side_cap) * side_cap;
    for (bool shrunk = true; area > budget && shrunk;) {
        shrunk = false;
        for (std::size_t i = n; i-- > 0 && area > budget;) {
            if (size[i] <= kFloorFace) continue;
            const std::uint64_t s = size[i], h = s / 2;
            area -= static_cast<std::uint64_t>(requests[i].faces) * (requests[i].moving ? 2u : 1u) * (s * s - h * h);
            size[i] /= 2;
            shrunk = true;
        }
    }
    std::size_t kept = n;
    while (kept > 0 && area > budget) { --kept; area -= static_cast<std::uint64_t>(requests[kept].faces) * (requests[kept].moving ? 2u : 1u) * size[kept] * size[kept]; }
    counts_.lights_dropped = static_cast<std::uint32_t>(n - kept);
    // Every resident tile sees the changes, even when this camera asks for another set of lights.
    for (auto it = entries_.begin(); it != entries_.end();) {
        Entry& e = it->second;
        if (frame - e.seen > kUnseenFrames) { release(e); it = entries_.erase(it); continue; }
        ++it;
        e.listed = false;
        if (e.moving || !e.content) continue;
        for (const Box& b : switched_) if (touches(e.request, b)) { e.content = false; break; }
        if (!e.dirty) for (const Box& b : changed_) if (touches(e.request, b)) { e.dirty = true; break; }
    }
    changed_.clear();
    switched_.clear();
    std::vector<PickDigest> picks(kept);
    if (resolve && kept != 0) resolve({size.data(), kept}, picks);
    std::vector<Entry*> listed(kept), moving(kept), order;
    const auto select = [&](std::size_t i, bool moves) {
        const Request& r = requests[i];
        const std::uint32_t layers = settings.layers & (moves ? r.moving_layers : r.layers);
        const PickDigest pick = moves ? PickDigest{} : picks[i];
        Entry* match = nullptr;
        Entry* own = nullptr;
        auto [begin, end] = entries_.equal_range(r.key);
        for (auto it = begin; it != end; ++it) {
            Entry& e = it->second;
            if (e.moving != moves || e.listed) continue;
            if (e.camera == camera || (!own && e.captured)) own = &e;
            if (e.size != size[i] || e.request.faces != r.faces) continue;
            // Moving picks have no digest. Only their own camera can keep them across an interval.
            if (moves && !settings.capture && settings.moving_interval > 1 && e.camera != camera) continue;
            if (settings.capture) {
                if (e.mask != settings.layers) continue;
                if (match && match->seen >= e.seen && match->content) continue;
            } else if (e.layers != layers || e.picks.all != pick.all || (e.casters && e.camera != camera && e.eye != settings.eye)) continue;
            match = &e;
            if (e.content && !e.dirty && (!settings.capture || e.seen == frame)) break;
        }
        Entry& e = match ? *match : own ? *own : entries_.emplace(r.key, Entry{})->second;
        if (e.size != size[i] || e.request.faces != r.faces) release(e);
        if (!match && (e.layers != layers || e.mask != settings.layers || e.camera != camera || e.seen + 1 < frame)) e.content = false;
        // Kept moving depths stand from one frame to the next alone.
        if (moves && !settings.capture && e.seen + 1 != frame) e.content = false;
        if (settings.capture && e.casters && e.seen != frame && !moves) e.content = false;
        if (e.captured && !settings.capture) e.content = false;
        if (!moves && !settings.capture && e.picks.all != pick.all) e.dirty = true;
        if (e.request.params != r.params) e.dirty = true;
        // A shared face stays read-only until one of its two entries gives it up.
        if (e.peer && (!e.content || e.dirty || !settings.cache || (!settings.capture && pick.cube_texel == 0))) release(e);
        e.listed = true;
        e.seen = frame;
        e.moving = moves;
        e.request = r;
        e.size = size[i];
        e.wanted = wanted[i];
        // A camera that reads another's depths leaves them to it: the next change draws them in place.
        if (!match || !e.content) e.camera = camera;
        if (!settings.capture || !e.content) {
            e.layers = layers;
            e.mask = settings.layers;
            e.picks = pick;
            e.eye = settings.eye;
        }
        if (settings.track && !moves) {
            auto [first, last] = entries_.equal_range(r.key);
            for (auto it = first; it != last; ++it) {
                it->second.wanted = wanted[i];
                it->second.shrunk = size[i] < wanted[i];
            }
        }
        order.push_back(&e);
        return &e;
    };
    for (std::size_t i = 0; i < kept; ++i) {
        listed[i] = select(i, false);
        if (requests[i].moving) moving[i] = select(i, true);
    }
    // Size for the union that fits, without taking texels from the camera being drawn.
    std::uint64_t resident = area;
    for (auto& [k, e] : entries_) {
        if (e.listed) continue;
        if (e.moving && e.camera == camera) release(e);
        if (e.allocated && frame - e.seen <= 1) resident += e.area();
    }
    std::uint32_t need = kMinSide;
    while (need < side_cap && static_cast<std::uint64_t>(need) * need < resident) need *= 2;
    std::uint32_t side = tiles_.side();
    if (side == 0 || need > side || side > side_cap) { side = need; shrink_ = 0; }
    else if (need < side) { if (settings.track && ++shrink_ >= kShadowAtlasShrinkFrames) { side = need; shrink_ = 0; } }
    else shrink_ = 0;
    const auto reset = [&] {
        tiles_.reset(side);
        for (auto& [k, e] : entries_) {
            e.allocated = e.content = false;
            e.peer = nullptr;
            e.shared = 0;
        }
    };
    if (side != tiles_.side()) { reset(); resized_ = true; }
    std::erase_if(order, [](const Entry* e) { return e->allocated; });
    const auto pack = [&] {
        std::stable_sort(order.begin(), order.end(), [](const Entry* a, const Entry* b) { return a->size > b->size; });
        for (Entry* e : order) {
            if (resident > budget && !settings.capture) share_faces(*e);
            for (std::uint32_t f = 0; f < e->request.faces; ++f) {
                if (e->shared & (1u << f)) continue;
                if (tiles_.allocate(e->size, e->x[f], e->y[f])) continue;
                for (std::uint32_t g = 0; g < f; ++g)
                    if ((e->shared & (1u << g)) == 0) tiles_.release(e->x[g], e->y[g], e->size);
                release(*e);
                return false;
            }
            e->allocated = true;
        }
        return true;
    };
    const auto reclaim = [&](bool moving_only) {
        bool freed = false;
        for (auto& [k, e] : entries_) if (!e.listed && e.allocated && (!moving_only || e.moving)) {
            release(e);
            freed = true;
        }
        if (!freed) return false;
        std::erase_if(order, [](const Entry* e) { return e->allocated; });
        return pack();
    };
    // Let the other cameras replace their moving layers before evicting any static faces.
    if (!pack() && !reclaim(true) && !reclaim(false)) {
        reset();
        order.clear();
        for (std::size_t i = 0; i < kept; ++i) { order.push_back(listed[i]); if (moving[i]) order.push_back(moving[i]); }
        if (!pack()) core::emit(core::Severity::Error, "renderer", "local shadow atlas: the tiles fit by area but did not pack");
        ++counts_.repacks;
    }
    std::uint64_t texels = 0;
    const auto draw = [&](std::size_t i) {
        Entry& e = *listed[i];
        e.captured = settings.capture;
        grants[i].render = true;
        grants[i].shared = e.shared;
        e.content = true;
        e.dirty = false;
        e.waited = 0;
        texels += static_cast<std::uint64_t>(e.request.faces - static_cast<std::uint32_t>(std::popcount(e.shared))) * e.size * e.size;
    };
    std::vector<std::size_t> waiting;
    for (std::size_t i = 0; i < kept; ++i) {
        const Entry& e = *listed[i];
        if (!e.allocated) continue;
        if (!e.content || !settings.cache) draw(i);
        else if (e.dirty && !settings.capture) waiting.push_back(i);
    }
    std::stable_sort(waiting.begin(), waiting.end(), [&](std::size_t a, std::size_t b) { return listed[a]->waited > listed[b]->waited; });
    bool turn = false;
    for (const std::size_t i : waiting) {
        Entry& e = *listed[i];
        if (!turn || texels + e.area() <= settings.update_texels) { draw(i); turn = true; }
        else { ++e.waited; counts_.views_deferred += e.request.faces; }
    }
    budget_left_ = settings.update_texels > texels ? settings.update_texels - texels : 0;
    drew_ = texels != 0;
    for (std::size_t i = 0; i < kept; ++i) {
        const Entry& e = *listed[i];
        Grant& g = grants[i];
        if (!e.allocated) continue;
        const auto faces = e.request.faces;
        g.size = e.size;
        for (std::uint32_t f = 0; f < faces; ++f) { g.x[f] = e.x[f]; g.y[f] = e.y[f]; }
        g.shrunk = e.size < wanted[i];
        if (Entry* m = moving[i]; m && m->allocated) {
            g.layered = true;
            for (std::uint32_t f = 0; f < faces; ++f) { g.mx[f] = m->x[f]; g.my[f] = m->y[f]; }
            g.moving_render = g.render || !m->content || m->captured || m->dirty || settings.moving_interval <= 1 || frame % settings.moving_interval == 0;
            if (g.moving_render) { counts_.views_moving += faces; m->content = true; m->dirty = false; m->captured = settings.capture; }
        }
        ++counts_.lights;
        if (g.shrunk) ++counts_.lights_shrunk;
        const std::uint32_t drawn = g.render ? faces - static_cast<std::uint32_t>(std::popcount(g.shared)) : 0u;
        counts_.views_rendered += drawn;
        counts_.views_cached += faces - drawn;
        counts_.texels_rendered += static_cast<std::uint64_t>(drawn) * e.size * e.size;
        drawn_total_ += drawn;
    }
}

Cache::Entry* Cache::active(std::uint64_t key) noexcept {
    auto [begin, end] = entries_.equal_range(key);
    for (auto it = begin; it != end; ++it) if (it->second.listed && !it->second.moving) return &it->second;
    return nullptr;
}

bool Cache::was_shrunk(std::uint64_t key) const noexcept {
    const auto it = entries_.find(key);
    return it != entries_.end() && it->second.shrunk;
}

std::uint32_t Cache::wanted(std::uint64_t key) const noexcept {
    const auto it = entries_.find(key);
    return it != entries_.end() ? it->second.wanted : 0u;
}

bool Cache::casters_changed(std::uint64_t key, std::uint64_t digest) {
    Entry* e = active(key);
    return e && std::exchange(e->casters, digest) != digest;
}

bool Cache::force(std::uint64_t key) noexcept {
    Entry* tile = active(key);
    if (!tile) return false;
    Entry& e = *tile;
    const std::uint64_t area = e.area();
    if (drew_ && area > budget_left_) {
        // a light plan already left waiting this frame is counted once
        if (!e.dirty) { ++e.waited; counts_.views_deferred += e.request.faces; }
        e.dirty = true;
        return false;
    }
    budget_left_ -= std::min(budget_left_, area);
    drew_ = true;
    e.dirty = false;
    e.waited = 0;
    counts_.views_cached -= std::min(counts_.views_cached, e.request.faces);
    counts_.views_rendered += e.request.faces;
    counts_.texels_rendered += area;
    drawn_total_ += e.request.faces;
    return true;
}

Box world_box(const Mat4& m, const schema::Vec3& lo, const schema::Vec3& hi) noexcept {
    Box b;
    const float c[3] = {(lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, (lo.z + hi.z) * 0.5f}, e[3] = {(hi.x - lo.x) * 0.5f, (hi.y - lo.y) * 0.5f, (hi.z - lo.z) * 0.5f};
    float wc[3], we[3];
    for (int r = 0; r < 3; ++r) {
        wc[r] = m.at(r, 0) * c[0] + m.at(r, 1) * c[1] + m.at(r, 2) * c[2] + m.at(r, 3);
        we[r] = std::fabs(m.at(r, 0)) * e[0] + std::fabs(m.at(r, 1)) * e[1] + std::fabs(m.at(r, 2)) * e[2];
    }
    b.lo = {wc[0] - we[0], wc[1] - we[1], wc[2] - we[2]};
    b.hi = {wc[0] + we[0], wc[1] + we[1], wc[2] + we[2]};
    return b;
}

}  // namespace local_shadows

namespace {
namespace ls = local_shadows;
std::uint64_t bits_hash(const void* p, std::size_t n, std::uint64_t h) noexcept {
    const auto* b = static_cast<const std::uint8_t*>(p);
    for (std::size_t i = 0; i < n; i += 8) {
        std::uint64_t w = 0;
        std::memcpy(&w, b + i, std::min<std::size_t>(8, n - i));
        h = core::hash_combine(h, w);
    }
    return h;
}
// render, storage and runtime textures: the renderer writes their texels, no asset holds them
bool written_texture(const TextureStore& textures, std::uint32_t index) {
    return index != 0 && textures.key_of(index).starts_with("runtime:");
}
bool graph_binds_written_texture(const MaterialStore& materials, const TextureStore& textures, std::uint32_t material) {
    const std::span<const std::uint32_t> words = materials.graph_block_words(material);
    for (const std::uint32_t w : materials.graph_texture_words(material))
        if (w < words.size() && written_texture(textures, words[w])) return true;
    return false;
}
// Amber clips the base map. Leaf cards and baked impostors face the light in their shadow stages.
bool shadow_reads_frame(const MaterialStore& materials, const TextureStore& textures, std::uint32_t material, const GpuMaterial* record) {
    const std::string_view shader = materials.shader_of(material);
    const bool clips = record != nullptr && (record->flags & kAlphaClip) != 0;
    if (!is_graph_shader(shader)) {
        if (shader == kTerrainShader || shader == kTerrainHolesShader) return true;
        return clips && (written_texture(textures, record->base_map) || written_texture(textures, record->detail_albedo_map));
    }
    const auto* graph = materials.graph_shader(shader);
    // the engine's stage places a plant: of its graph only the cut-out reaches the shadow
    const bool plants = graph != nullptr && graph->domain == shadergraph::ShaderDomain::Vegetation;
    if (graph == nullptr || (graph->domain != shadergraph::ShaderDomain::Mesh && !plants)) return true;
    const std::uint32_t frame = (plants ? 0u : shadergraph::kNeedsShadowPositionUpdate) | (clips ? shadergraph::kNeedsShadowAlphaUpdate : 0u);
    const std::uint32_t sampled = (plants ? 0u : shadergraph::kNeedsShadowPositionTexture) | (clips ? shadergraph::kNeedsShadowAlphaTexture : 0u);
    return (graph->requirements & frame) != 0 ||
           ((graph->requirements & sampled) != 0 && graph_binds_written_texture(materials, textures, material));
}

std::uint64_t fbits(float v) noexcept { return std::bit_cast<std::uint32_t>(v); }
}  // namespace

bool Renderer::caster_reads_frame(std::uint32_t material) const { return shadow_reads_frame(*materials_, *textures_, material, materials_->record(material)); }

namespace {
void merge_marks(SlotMarks& to, const SlotMarks& from) {
    if (to.words.size() < from.words.size()) to.words.resize(from.words.size());
    for (std::size_t i = 0; i < from.words.size(); ++i) to.words[i] |= from.words[i];
}
void merge_marks(ShadowObserver& to, const ShadowObserver& from) {
    merge_marks(to.caster_marks, from.caster_marks);
    merge_marks(to.pick_marks, from.pick_marks);
    to.compare_all_groups |= from.compare_all_groups;
}
}  // namespace

// This camera's casters: the slots marked since its last look, and the casters in motion from the record it keeps of them.
void Renderer::observe_local_casters(ls::Cache& cache) {
    const core::ScopedZone zone("caster-observe", "renderer");
    CullState& c = *cull_;
    // the frame camera takes the frame's marks: every other camera keeps them for its next look
    if (history()) for (auto& [id, lamps] : c.camera_lamps) merge_marks(lamps.observer, c);
    std::vector<ls::Box> rest, switched;  // boxes where the casters at rest changed, and of casters that left or joined them
    cache.moving_boxes.clear();
    cache.moving_keys.clear();
    cache.moving_masks.clear();
    overhead_boxes_.clear();
    overhead_sets_ = 0;
    const std::uint32_t slots = static_cast<std::uint32_t>(c.records.size()), mask = camera_.camera.layers;
    const bool above = history() && overhead_request_.active;
    // another world's parts share entity ids with this one's: its caster records start afresh
    const std::uint64_t world = frame_world_ != nullptr ? frame_world_->id() : 0u;
    if (world != cache.world) { cache.casters.clear(); cache.in_motion.none(); cache.parked.none(); cache.resting.none(); }
    if (world != cache.world || mask != cache.mask || above != cache.above) c.caster_marks.fill(slots);
    cache.world = world; cache.mask = mask; cache.above = above;
    // a step of the render origin moves no caster: the places are other numbers and every tile draws again by its signature
    const schema::Vec3 before = std::exchange(cache.caster_origin, render_origin_);
    const bool origin_moved = before.x != render_origin_.x || before.y != render_origin_.y || before.z != render_origin_.z;
    // what changed while its range cell was out waits for the cell
    if (cache.range_builds != c.range_builds) {
        cache.range_builds = c.range_builds;
        cache.parked.each([&](std::uint32_t slot) { c.caster_marks.set(slot); });
        cache.parked.none();
    }
    for (CullState::RangeCell& cell : c.range_cells) {
        if (!history()) break;
        if (cell.out == cell.casters_out) continue;
        cell.casters_out = cell.out;
        if (!cell.out) for (const std::uint32_t slot : cell.slots) if (cache.parked.has(slot)) { cache.parked.clear(slot); c.caster_marks.set(slot); }
    }
    const auto stands = [&](std::uint32_t slot) { return c.sources[slot].lod_group != 0 && extractor_.impostor_stands(c.sources[slot].lod_group); };
    const auto shown = [&](std::uint32_t slot) {
        const cull::Record& r = c.records[slot];
        float fade = 0;
        if (cull::group_member(c.frame.data(), r.group, r.group_level, fade)) return true;
        if ((c.frame[cull::kFFlags] & cull::kShadowGroups) == 0 || r.group >= c.frame[cull::kFGroups] || r.group_level >= cull::kGroupLevels) return false;
        const auto* w = c.group_words.data() + static_cast<std::size_t>(r.group) * cull::kGroupWords;
        return r.group_level > w[0] && (w[3] & (1u << (cull::kGroupCasters + r.group_level))) != 0;
    };
    // the groups that got or lost their impostor, and the parts whose group shows them again
    c.group_compares = 0;
    if (c.compare_all_groups || cache.impostor_groups != extractor_.impostor_groups_version()) {
        cache.impostor_groups = extractor_.impostor_groups_version();
        const auto compare = [&](std::uint32_t slot) {
            if (slot >= cache.casters.size()) return;
            ++c.group_compares;
            if (cache.casters[slot].grouped != stands(slot)) c.caster_marks.set(slot);
        };
        std::unordered_set<std::uint64_t> next;
        for (const auto& entry : extractor_.impostor_heights_) next.insert(entry.first);
        if (c.compare_all_groups) {
            for (std::uint32_t slot = 0; slot < slots; ++slot) compare(slot);
            c.compare_all_groups = false;
        } else {
            const auto changed = [&](std::uint64_t group) {
                for (const auto slot : c.group_users.get(group)) compare(slot);
            };
            for (const auto group : c.observed_impostors) if (!next.contains(group)) changed(group);
            for (const auto group : next) if (!c.observed_impostors.contains(group)) changed(group);
        }
        c.observed_impostors = std::move(next);
    }
    core::counter("impostor-casters-compared", "renderer", c.group_compares);
    if (cache.group_words != c.group_words) {
        cache.group_words = c.group_words;
        cache.resting.each([&](std::uint32_t slot) { if (slot < slots && shown(slot)) c.caster_marks.set(slot); });
    }
    const auto only_impostor = [&](std::uint32_t slot) {
        if ((c.records[slot].flags & cull::kCaster) == 0) return false;
        cull::ShadowOut pick;
        cull::decide_shadow_entries(c.frame.data(), c.tables.data(), c.records.data(), slot, pick);
        if (pick.count != 1) return false;  // a cross-fade still draws the mesh
        const std::uint32_t word = pick.entries[0].pos >> 5;
        if (word >= c.shadow.word_key.size()) return false;
        const std::uint32_t key = c.shadow.word_key[word];
        return key < c.shadow_keys.size() && c.shadow_keys[key].program == kImpostorProgram;
    };
    std::vector<std::int8_t> reads_frame(materials_->count(), -1);  // per material this frame: 1 its shadow reads the frame
    const auto material_reads_frame = [&](std::uint32_t material, const GpuMaterial* rec) {
        const std::uint32_t slot = MaterialStore::gpu_index(material);
        if (slot >= reads_frame.size()) return shadow_reads_frame(*materials_, *textures_, material, rec);
        if (reads_frame[slot] < 0) reads_frame[slot] = shadow_reads_frame(*materials_, *textures_, material, rec) ? 1 : 0;
        return reads_frame[slot] == 1;
    };
    // a weather proxy no light sees counts while the map from above is asked for
    const auto casts = [&](const CullSource& s) { return (s.kind & kSrcCasts) != 0 && ((s.kind & kSrcCoverOnly) == 0 || above); };
    const auto key_of = [](const CullSource& s) { return ls::Cache::CasterKey{s.entity, s.part, s.primitive}; };
    // the casters that gave up their slot first: one that took another slot is known there again
    std::vector<ls::Cache::Caster> left;
    const auto drop = [&](std::uint32_t slot) {
        ls::Cache::Caster& k = cache.casters[slot];
        if (k.placed && !k.drawn) left.push_back(k);
        k = {};
        cache.in_motion.clear(slot);
        cache.parked.clear(slot);
        cache.resting.clear(slot);
    };
    for (std::uint32_t slot = slots; slot < cache.casters.size(); ++slot) drop(slot);
    cache.casters.resize(slots);
    c.caster_marks.each([&](std::uint32_t slot) {
        if (slot >= slots || !cache.casters[slot].known) return;
        const CullSource& s = c.sources[slot];
        if (!casts(s) || !(cache.casters[slot].key == key_of(s)) || cache.casters[slot].drawn != ((s.kind & kSrcDrawn) != 0)) drop(slot);
    });
    std::unordered_map<ls::Cache::CasterKey, std::size_t, ls::Cache::CasterHash> left_at;
    for (std::size_t i = 0; i < left.size(); ++i) left_at.emplace(left[i].key, i);
    std::uint32_t visited = 0;
    const auto visit = [&](std::uint32_t slot, bool marked) {
        if (slot >= slots) return;
        ++visited;
        const CullSource& s = c.sources[slot];
        if (!casts(s)) return;
        ls::Cache::Caster& k = cache.casters[slot];
        if (marked) {
            k.known = true;
            k.key = key_of(s);
            k.drawn = (s.kind & kSrcDrawn) != 0;
            k.layers = s.layers;
        }
        // past its group's range it casts in no view (manual 15, "Range cells")
        if (cull_slot_out(slot)) { if (marked) cache.parked.set(slot); return; }
        if (marked) cache.parked.clear(slot);
        const bool shades = (s.kind & kSrcCoverOnly) == 0, hidden = (s.layers & mask) == 0;  // the frame camera's mask leaves a hidden one out: it casts nothing, so it keeps no moving tile drawing
        const bool covers = above && (s.kind & kSrcNoCover) == 0 && !hidden;
        bool fresh = false, posed = false, edited = false, stated = false, skinned = false;
        ls::Cache::Caster was = k;
        if (marked) {
            if (!k.placed && !k.drawn) if (const auto it = left_at.find(k.key); it != left_at.end()) { was = left[it->second]; left[it->second].placed = false; left_at.erase(it); }
            const GpuInstance& gi = store_[slot];
            const GpuMesh* mesh = meshes_->mesh(s.mesh);
            const GpuMaterial* rec = materials_->record(s.material);
            Mat4 at;
            std::memcpy(at.m, gi.world, sizeof at.m);
            // a whole group's impostor has a box of its own, and its shadow stands still in the wind
            const bool whole = (s.kind & (kSrcBounds | kSrcDrawn)) == kSrcBounds;
            const float sway = whole ? 0.0f : s.sway;
            if (whole) k.box = {{gi.bounds_min[0], gi.bounds_min[1], gi.bounds_min[2]}, {gi.bounds_max[0], gi.bounds_max[1], gi.bounds_max[2]}};
            else if (mesh != nullptr) k.box = ls::world_box(at, mesh->bounds_min, mesh->bounds_max);
            k.box.lo = {k.box.lo.x - sway, k.box.lo.y - sway, k.box.lo.z - sway};
            k.box.hi = {k.box.hi.x + sway, k.box.hi.y + sway, k.box.hi.z + sway};
            const bool reads = !whole && material_reads_frame(s.material, rec);
            k.grouped = stands(slot);
            k.always = k.drawn || (!k.grouped && (sway > 0.0f || (reads && s.impostor == cull::kNone)));
            // it stands still while it draws its impostor alone, or its group another level
            k.by_pick = (k.grouped && sway > 0.0f) || (reads && (k.grouped || s.impostor != cull::kNone));
            const std::uint64_t pose = bits_hash(at.m, sizeof at.m, mesh != nullptr ? mesh->pose : 0u);
            // A packed stream can change under a fixed handle without a CPU geometry copy.
            std::uint64_t content = core::hash_combine((static_cast<std::uint64_t>(s.mesh) << 32) | s.material, materials_->shadow_hash(s.material));
            content = core::hash_combine(content, mesh != nullptr ? mesh->draw_revision : 0u);
            content = core::hash_combine(content, fbits(gi.bounds_max[3]));
            if (s.override_block != 0) {
                const PropertyBlock* block = property_block(s.override_block);
                content = core::hash_combine(content, core::hash_combine(s.override_block, block != nullptr ? block->version() : 0));
            }
            std::uint64_t state = core::hash_combine(static_cast<std::uint64_t>(s.kind & (kSrcCasts | kSrcNoCover | kSrcCoverOnly | kSrcProxy)) | (hidden ? 1u : 0u), s.group_level);
            state = core::hash_combine(core::hash_combine(state, s.lod_group), s.impostor);
            fresh = !was.placed;
            skinned = mesh != nullptr && mesh->pose != 0;
            posed = !fresh && was.pose != pose;
            edited = was.content != content;
            stated = was.state != state;
            k.pose = pose;
            k.content = content;
            k.state = state;
            k.moving = was.moving;
            k.still = was.still;
            k.placed = true;
        }
        if (k.drawn) {
            if (covers) overhead_sets_ += bits_hash(store_[slot].world, sizeof store_[slot].world, core::hash_combine(k.key.digest(), (static_cast<std::uint64_t>(s.mesh) << 32) | s.material));
            if (shades && !hidden) { cache.moving_boxes.push_back(k.box); cache.moving_masks.push_back(k.layers); cache.moving_keys.push_back(core::hash_combine(k.key.digest(), slot)); }
            cache.in_motion.set(slot);
            return;
        }
        const bool waits = k.by_pick && k.grouped && !shown(slot);
        const bool always = k.always || (k.by_pick && !waits && (s.sway > 0.0f || !only_impostor(slot)));
        if ((covers || was.covers) && (fresh || posed || edited || stated)) { overhead_boxes_.push_back(k.box); if (!fresh) overhead_boxes_.push_back(was.box); }
        const bool shaded = shades || (!fresh && was.shades);  // an unseen weather proxy changes no light's tile
        if (fresh) {
            // a posed mesh starts out moving and rests in the next frame if its pose stands: one that plays never enters the static tiles
            k.moving = always || skinned;
            k.still = skinned ? ls::kRestFrames - 1 : 0;
            if (!k.moving && shaded) rest.push_back(k.box);
        } else if ((posed && (!origin_moved || k.moving)) || always) {
            if (!k.moving && shaded) switched.push_back(was.box);  // it leaves the casters at rest
            k.moving = true;
            k.still = 0;
        } else if (k.moving && ++k.still >= ls::kRestFrames) {
            k.moving = false;  // at rest again: it joins the static tiles
            if (shaded) switched.push_back(k.box);
        } else if (!k.moving && edited && shaded) {
            // Redraw both footprints immediately without changing the shadow grid.
            switched.push_back(was.box);
            switched.push_back(k.box);
        } else if (!k.moving && stated && shaded) {
            rest.push_back(k.box);
        }
        if (k.moving && !hidden && shades) { cache.moving_boxes.push_back(k.box); cache.moving_masks.push_back(k.layers); cache.moving_keys.push_back(k.key.digest()); }
        cull_set_moving(slot, k.moving);
        cache.in_motion.put(slot, k.moving || (k.by_pick && !waits));
        cache.resting.put(slot, waits);
        k.shades = shades;
        k.covers = covers;
    };
    const std::size_t words = std::max(c.caster_marks.words.size(), cache.in_motion.words.size());
    for (std::size_t w = 0; w < words; ++w) {
        const std::uint64_t marked = w < c.caster_marks.words.size() ? c.caster_marks.words[w] : 0u;
        for (std::uint64_t bits = marked | (w < cache.in_motion.words.size() ? cache.in_motion.words[w] : 0u); bits != 0; bits &= bits - 1) {
            const int b = std::countr_zero(bits);
            visit(static_cast<std::uint32_t>(w * 64 + static_cast<std::size_t>(b)), ((marked >> b) & 1ull) != 0);
        }
    }
    c.caster_marks.none();
    for (const ls::Cache::Caster& k : left) {
        if (!k.placed) continue;  // known again in another slot
        if (!k.moving && k.shades) rest.push_back(k.box);
        if (k.covers) overhead_boxes_.push_back(k.box);
    }
    stats_.casters_visited = visited;
    core::counter("casters-visited", "renderer", visited);
    // indirect draws: their buffers change unseen, so they always move; each is known by what it draws, not by its place in the list
    constexpr float kFar = std::numeric_limits<float>::max();
    for (const QueuedIndirect& d : frame_indirect_draws_) {
        if (d.params.shadow_casting_mode == ShadowCastingMode::Off) continue;
        cache.moving_masks.push_back(d.params.layers);
        cache.moving_boxes.push_back(d.params.has_bounds ? ls::Box{d.params.bounds_min, d.params.bounds_max} : ls::Box{{-kFar, -kFar, -kFar}, {kFar, kFar, kFar}});
        const DrawParams& p = d.params;
        std::uint64_t key = core::hash_combine(core::hash_combine(0x4000000000000000ull, p.mesh), (static_cast<std::uint64_t>(p.submesh) << 32) | p.layers);
        key = core::hash_combine(core::hash_combine(key, p.material), core::hash_combine(p.property_block, d.buffer));
        key = core::hash_combine(key, (static_cast<std::uint64_t>(p.shadow_casting_mode) << 1) | (p.has_bounds ? 1u : 0u));
        if (p.has_bounds) {
            key = core::hash_combine(key, (fbits(p.bounds_min.x) << 32) | fbits(p.bounds_min.y));
            key = core::hash_combine(key, (fbits(p.bounds_min.z) << 32) | fbits(p.bounds_max.x));
            key = core::hash_combine(key, (fbits(p.bounds_max.y) << 32) | fbits(p.bounds_max.z));
        }
        key = bits_hash(d.world.m, sizeof d.world.m, key);
        if (d.first + d.count <= indirect_commands_.size()) key = bits_hash(indirect_commands_.data() + d.first, sizeof(IndirectCommand) * d.count, key);
        if (d.bounds && d.first + d.count <= frame_indirect_bounds_.size()) key = bits_hash(frame_indirect_bounds_.data() + d.first, sizeof(DrawBounds) * d.count, key);
        cache.moving_keys.push_back(key);
    }
    local_shadow_cache_->invalidate(rest);
    local_shadow_cache_->switch_layers(switched);
    caster_rest_boxes_ = std::move(rest);
    caster_switched_boxes_ = std::move(switched);
}

// A capture or a second camera keeps the frame camera's key: its own height never empties the tiles they share.
std::uint64_t Renderer::caster_level_key(const RenderSettings& settings) const noexcept {
    ls::Cache& cache = *local_shadow_cache_;
    if (history() || cache.caster_level_key == 0) cache.caster_level_key = core::hash_combine(core::hash_combine(1u, fbits(mesh_lod_scale(settings))), fbits(impostor_lod_scale(settings)));
    return cache.caster_level_key;
}

void Renderer::restore_lamp_movers() {
    if (!cull_) return;
    for (const auto slot : cull_->flipped_movers) {
        auto& flags = cull_->records[slot].flags;
        flags ^= cull::kMoving;
        cull_->movers.put(slot, (flags & (cull::kMoving | cull::kDrawn)) != 0);
        cull_->touch(slot);
    }
    cull_->flipped_movers.clear();
}

void Renderer::grant_local_shadows(const RenderSettings& settings, std::vector<LocalShadowLight>& lights) {
    const core::ScopedZone zone("local-shadows", "renderer");
    ls::Cache& cache = *local_shadow_cache_;
    const bool track = history();
    // Screen cameras run before the frame camera consumes the marks. Each keeps its own picks and rest ages.
    CameraLamps* other = nullptr;
    const std::uint64_t camera = planar_clip_ ? planar_camera_ : secondary_camera_.entity;
    if (secondary_ && !capturing_ && settings.local_shadow_cache && !lights.empty() && cull_) {
        auto& c = *cull_;
        other = &c.camera_lamps[camera];
        auto& o = other->observer;
        merge_marks(o, c);
        if (!other->casters.world || other->casters.range_builds != c.range_builds) {
            o.caster_marks.fill(static_cast<std::uint32_t>(c.records.size()));
            o.pick_marks.fill(static_cast<std::uint32_t>(c.records.size()));
            other->outside.none();
        }
        other->seen = frame_;
        for (std::uint32_t i = 0; i < c.range_cells.size(); ++i) {
            const auto& cell = c.range_cells[i];
            if (other->outside.has(i) == cell.out) continue;
            other->outside.put(i, cell.out);
            for (const auto slot : cell.slots) { o.caster_marks.set(slot); o.pick_marks.set(slot); }
        }
        std::swap(static_cast<ShadowObserver&>(c), o);
        cache.in_motion.each([&](std::uint32_t slot) {
            if (!other->casters.in_motion.has(slot)) cull_set_moving(slot, false);
        });
        observe_local_casters(other->casters);
        if (owed_whole_) cache.mark_all_dirty();
        else cache.invalidate(owed_boxes_);
        cull_update_picks();
    }
    const auto& casters = other ? other->casters : cache;
    // the screen size of each light's range sphere, from the frame's camera
    const float height = static_cast<float>(std::max(1u, unscaled_height(settings)));
    const float tan_half = static_cast<float>(core::detmath::tan(static_cast<double>(camera_.camera.fov * 3.14159265f / 360)));
    const schema::Vec3 eye = camera_.world.transform_point({0, 0, 0});
    std::vector<ls::Request> requests;
    requests.reserve(lights.size());
    for (std::size_t i = 0; i < lights.size(); ++i) {
        const ExtractedLight& l = lights_[lights[i].light];
        ls::Request r;
        r.key = l.entity != 0 ? l.entity : (0x8000000000000000ull | lights[i].light);
        r.light = lights[i].light;
        r.faces = static_cast<std::uint32_t>(lights[i].views.size());
        r.range = std::max(l.light.range, 0.1f);
        r.position = l.position;
        const schema::Vec3 d{l.position.x - eye.x, l.position.y - eye.y, l.position.z - eye.z};
        r.diameter = ls::projected_diameter(r.range, length(d), tan_half, camera_.camera.orthographic, camera_.camera.ortho_size, height);
        std::uint64_t p = core::hash_combine(static_cast<std::uint64_t>(l.light.kind), fbits(r.range));
        p = core::hash_combine(p, (fbits(l.position.x) << 32) | fbits(l.position.y));
        p = core::hash_combine(p, (fbits(l.position.z) << 32) | fbits(l.light.spot_angle));
        p = core::hash_combine(p, (fbits(l.direction.x) << 32) | fbits(l.direction.y));
        p = core::hash_combine(p, fbits(l.direction.z));
        const std::uint64_t guard_bits = lights[i].views.empty() ? 0u : (static_cast<std::uint64_t>(lights[i].views.front().filter) | (static_cast<std::uint64_t>(lights[i].views.front().penumbra_guard) << 8));
        r.params = core::hash_combine(p, guard_bits);  // the filter and penumbra guard set a cube face's guard band
        if (r.faces == 1) r.frustum = Frustum::from(lights[i].views.front().view_projection);
        r.layers = 0;
        r.moving_layers = 0;
        if (settings.local_shadow_cache) {
            for (const auto& source : procedural_casters_)
                if (ls::touches(r, source.box)) r.layers |= source.layers;
            for (std::size_t j = 0; j < casters.moving_boxes.size(); ++j)
                if (ls::touches(r, casters.moving_boxes[j])) r.moving_layers |= casters.moving_masks[j];
            r.moving = (camera_.camera.layers & r.moving_layers) != 0;
        }
        requests.push_back(r);
    }
    // most on screen first: the budget shrinks from the other end
    std::vector<std::size_t> order(requests.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    // a light the budget shrank last frame ranks as a sixth of an octave smaller, so two lights of nearly equal size do not trade the halved tile
    std::vector<float> rank(requests.size());
    for (std::size_t i = 0; i < requests.size(); ++i) rank[i] = requests[i].diameter * (cache.was_shrunk(requests[i].key) ? 0.89f : 1.0f);
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return rank[a] > rank[b]; });
    std::vector<ls::Request> sorted;
    sorted.reserve(order.size());
    for (const std::size_t i : order) sorted.push_back(requests[i]);
    ls::Settings ps;
    ps.face_cap = settings.local_shadow_resolution;
    ps.atlas_cap = settings.local_shadow_atlas;
    ps.update_texels = settings.local_shadow_update_texels;
    ps.track = track;
    ps.screen = track || (!planar_clip_ && camera_.camera.target_texture.id == 0);
    ps.layers = camera_.camera.layers;
    ps.camera = secondary_ ? camera : 0;
    ps.eye = bits_hash(&eye, sizeof eye, 0);
    ps.capture = capturing_;
    ps.cache = settings.local_shadow_cache;
    ps.moving_interval = std::max(1u, settings.local_shadow_moving_interval);
    std::uint64_t sig = core::hash_combine(frame_world_ != nullptr ? frame_world_->id() : 0u, fbits(settings.lod_bias));
    sig = core::hash_combine(sig, caster_level_key(settings));
    sig = core::hash_combine(core::hash_combine(sig, fbits(settings.shadow_lod_threshold)), settings.shadow_lod_groups ? 1u : 0u);
    sig = core::hash_combine(sig, (settings.lod_cross_fade ? 1u : 0u) | (low_forms(settings) ? 2u : 0u) | (settings.local_shadow_cache ? 4u : 0u));
    ps.signature = core::hash_combine(sig, (static_cast<std::uint64_t>(fbits(render_origin_.x)) << 32) ^ (static_cast<std::uint64_t>(fbits(render_origin_.y)) << 16) ^ fbits(render_origin_.z));
    ps.signature = core::hash_combine(ps.signature, census_flipped_serial_);
    std::vector<ls::Grant> grants;
    // A pick already includes the camera mask. Compare the levels drawn at the granted texel size.
    cache.plan(sorted, ps, grants, [&](std::span<const std::uint32_t> sizes, std::vector<ls::PickDigest>& picks) {
        std::vector<LocalReach> reach;
        reach.reserve(sizes.size());
        for (std::size_t i = 0; i < sizes.size(); ++i) {
            auto& light = lights[order[i]];
            const auto& r = sorted[i];
            const auto& l = lights_[r.light];
            for (ShadowView& v : light.views) {
                v.size = sizes[i];
                if (v.kind == 1) {
                    const float widen = static_cast<float>(v.size) / static_cast<float>(v.size - ls::guard_texels(v.filter, v.size, v.penumbra_guard) * 2);
                    v.view_projection = Mat4::scale(1 / widen, 1 / widen, 1) * v.view_projection;
                    v.texel_world = 2.0f * widen / static_cast<float>(v.size);
                } else {
                    v.texel_world = 2 * static_cast<float>(core::detmath::tan(static_cast<double>(std::clamp(l.light.spot_angle, 1.0f, 170.0f) * 3.14159265f / 360))) / static_cast<float>(v.size);
                }
                v.depth_bias = kShadowReceiverBiasTexels * v.texel_world;
            }
            reach.push_back({r.key, r.position, r.range, light.views});
        }
        if (ps.cache && !ps.capture) cull_local_digests(reach, picks);
    });
    if (other) std::swap(static_cast<ShadowObserver&>(*cull_), other->observer);
    local_shadow_keys_.assign(lights_.size(), 0);
    for (std::size_t k = 0; k < order.size(); ++k) {
        LocalShadowLight& light = lights[order[k]];
        const ls::Grant& g = grants[k];
        light.key = sorted[k].key;
        light.size = g.size;
        light.render = g.render;
        if (light.light < local_shadow_keys_.size()) local_shadow_keys_[light.light] = light.key;
        light.moving_views.clear();
        for (std::size_t f = 0; f < light.views.size() && f < 6; ++f) {
            ShadowView& v = light.views[f];
            v.size = g.size;
            v.x = g.x[f];
            v.y = g.y[f];
            v.render = g.render && (g.shared & (1u << f)) == 0;
            v.layer = settings.local_shadow_cache ? 1u : 0u;  // uncached, a light draws every caster in one layer
            v.layered = g.layered;
            v.moving_x = g.mx[f];
            v.moving_y = g.my[f];
            if (!g.layered) continue;
            // the moving layer: the same view over the casters that move, in tiles of its own the lookup takes the nearer of
            ShadowView m = v;
            m.x = g.mx[f];
            m.y = g.my[f];
            m.layer = 2;
            m.layered = false;
            m.render = g.moving_render;
            light.moving_views.push_back(m);
        }
    }
    const ls::Counts& c = cache.counts();
    if (c.lights_dropped != local_shadow_lights_dropped_ && c.lights_dropped > 0)
        core::emit(core::Severity::Warning, "renderer", std::to_string(c.lights_dropped) + " of " + std::to_string(lights.size()) + " shadowed spot and point lights find no room in the local shadow atlas of " + std::to_string(settings.local_shadow_atlas) + " at faces of " + std::to_string(ls::kFloorFace) + (settings.light_fold ? std::string(": they fold into the ambient term of their clusters") : std::string(": they cast no shadow")) + " (raise local_shadow_atlas)");
    local_shadow_lights_dropped_ = c.lights_dropped;
}

void Renderer::finish_local_shadows(std::span<const std::vector<ProceduralDraw>> procedural) {
    ls::Cache* cache = local_shadow_cache_.get();
    if (cache == nullptr) return;
    const core::ScopedZone zone("local-shadow-digests", "renderer");
    // Procedural sources deliver the contents of the granted views after placement.
    const schema::Vec3 eye = camera_.world.transform_point({0, 0, 0});
    for (std::size_t vi = 0; vi < shadow_views_.size() && !capturing_; ++vi) {
        const auto& v = shadow_views_[vi];
        if (!v.local() || v.layer != 1) continue;
        const std::uint32_t light = v.light;
        std::size_t end = vi;
        std::uint64_t digest = 0;
        bool procedural_casters = false;
        while (end < shadow_views_.size() && shadow_views_[end].kind != 0 && shadow_views_[end].layer == 1 && shadow_views_[end].light == light) {
            // terrain nodes come from a new frame buffer each frame and morph with the camera: their content and its position count
            if (end < procedural.size())
                for (const ProceduralDraw& d : procedural[end]) { digest = ls::procedural_digest(d, core::hash_combine(digest, end - vi)); procedural_casters = true; }
            ++end;
        }
        if (procedural_casters) digest = bits_hash(&eye, sizeof eye, digest);
        const std::uint64_t key = local_shadow_keys_[light];
        const bool render = shadow_views_[vi].render;
        if (cache->casters_changed(key, digest) && !render && cache->force(key))
            for (std::size_t f = vi; f < end; ++f) shadow_views_[f].render = true;
        vi = end - 1;
    }
    const ls::Counts& c = cache->counts();
    stats_.local_shadow_lights = c.lights;
    stats_.local_shadow_views_rendered = c.views_rendered;
    stats_.local_shadow_views_cached = c.views_cached;
    stats_.local_shadow_views_deferred = c.views_deferred;
    stats_.local_shadow_views_moving = c.views_moving;
    core::counter("local-shadow-views-moving", "renderer", c.views_moving);
    stats_.local_shadow_lights_shrunk = c.lights_shrunk;
    stats_.local_shadow_texels_rendered = c.texels_rendered;
    stats_.local_shadow_atlas = cache->side();
    core::counter("local-shadow-views-rendered", "renderer", c.views_rendered);
    core::counter("local-shadow-views-cached", "renderer", c.views_cached);
    core::counter("local-shadow-views-deferred", "renderer", c.views_deferred);
}

// A copied shadow or overhead texture's rows as floats.
void Renderer::texture_rows_r32f(const std::uint8_t* rows, rhi::Format fmt, std::uint32_t size, std::vector<float>& out) {
    namespace r = rhi;
    const std::uint32_t row = size * (fmt == r::Format::R16Float ? 2u : 4u), pitch = r::texture_copy_pitch(row);
    out.resize(static_cast<std::size_t>(size) * size);
    for (std::uint32_t y = 0; y < size; ++y) {
        const std::uint8_t* src = rows + static_cast<std::size_t>(y) * pitch;
        float* dst = out.data() + static_cast<std::size_t>(y) * size;
        if (fmt == r::Format::R16Float) {
            for (std::uint32_t x = 0; x < size; ++x) {
                std::uint16_t h;
                std::memcpy(&h, src + static_cast<std::size_t>(x) * 2, 2);
                const std::uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 31u, mant = h & 1023u;
                float v = exp == 0 ? std::ldexp(static_cast<float>(mant), -24) : exp == 31 ? (mant != 0 ? 0.0f : 1e30f) : std::ldexp(static_cast<float>(mant | 1024u), static_cast<int>(exp) - 25);
                dst[x] = sign != 0 ? -v : v;
            }
        } else if (fmt == r::Format::RGBA8Unorm) {
            for (std::uint32_t x = 0; x < size; ++x) {
                const std::uint8_t* px = src + static_cast<std::size_t>(x) * 4;
                dst[x] = (static_cast<float>(px[0]) * 65536.0f + static_cast<float>(px[1]) * 256.0f + static_cast<float>(px[2])) / 16777215.0f;
            }
        } else {
            std::memcpy(dst, src, row);
        }
    }
}

bool Renderer::read_texture_r32f(rhi::TextureHandle texture, rhi::ResourceState state, std::uint32_t side, std::vector<float>& out, std::uint32_t& size) {
    namespace r = rhi;
    size = side;
    const r::Format fmt = device_.texture_desc(texture).format;
    const std::uint32_t bpp = fmt == r::Format::R16Float ? 2u : 4u;
    r::BufferDesc rb;
    const std::uint32_t row = size * bpp, pitch = r::texture_copy_pitch(row);
    rb.size = static_cast<std::uint64_t>(pitch) * size;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "atlas-readback";
    const r::BufferHandle readback = device_.create_buffer(rb);
    r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "atlas-readback");
    cl->begin();
    const r::TextureBarrier tb[] = {{texture, state, r::ResourceState::CopySource}};
    cl->barrier(tb, {});
    r::TextureRegion all;
    cl->copy_texture_to_buffer(texture, all, readback, 0, pitch);
    const r::TextureBarrier back[] = {{texture, r::ResourceState::CopySource, state}};
    cl->barrier(back, {});
    cl->end();
    r::CommandList* lists[] = {cl};
    const std::uint64_t fence = device_.submit(r::QueueType::Graphics, lists);
    device_.wait(r::QueueType::Graphics, fence);
    out.resize(static_cast<std::size_t>(size) * size);
    const auto* p = static_cast<const std::uint8_t*>(device_.map(readback));
    if (p != nullptr) texture_rows_r32f(p, fmt, size, out);
    device_.unmap(readback);
    device_.destroy_command_list(cl);
    device_.destroy(readback);
    return p != nullptr;
}

std::uint64_t Renderer::local_shadow_views_drawn() const noexcept { return local_shadow_cache_ ? local_shadow_cache_->drawn_total() : 0u; }

void local_shadow_face_colour(std::uint32_t face, float rgb[3]) noexcept {
    static constexpr float kColours[9][3] = {{0.55f, 0.10f, 0.10f}, {0.90f, 0.20f, 0.15f}, {0.95f, 0.55f, 0.15f}, {0.95f, 0.90f, 0.20f}, {0.35f, 0.85f, 0.25f},
                                             {0.20f, 0.75f, 0.90f}, {0.45f, 0.40f, 1.00f}, {0.85f, 0.45f, 1.00f}, {1.00f, 1.00f, 1.00f}};
    std::uint32_t i = 0;
    for (std::uint32_t f = ls::kFloorFace * 2; f <= face && i < 8; f *= 2) ++i;
    rgb[0] = kColours[i][0]; rgb[1] = kColours[i][1]; rgb[2] = kColours[i][2];
}

void local_shadow_atlas_map(const LocalShadowState& state, std::span<const float> depths, std::uint32_t side, std::uint32_t max_side, std::vector<std::uint8_t>& rgba, std::uint32_t& out_side) {
    std::uint32_t step = 1;
    while (side / step > std::max(max_side, 16u)) step *= 2;
    out_side = side / step;
    rgba.assign(static_cast<std::size_t>(out_side) * out_side * 4, 0);
    const auto put = [&](std::uint32_t x, std::uint32_t y, float r, float g, float b) {
        if (x >= out_side || y >= out_side) return;
        std::uint8_t* p = rgba.data() + (static_cast<std::size_t>(y) * out_side + x) * 4;
        p[0] = static_cast<std::uint8_t>(std::clamp(r, 0.0f, 1.0f) * 255.0f + 0.5f);
        p[1] = static_cast<std::uint8_t>(std::clamp(g, 0.0f, 1.0f) * 255.0f + 0.5f);
        p[2] = static_cast<std::uint8_t>(std::clamp(b, 0.0f, 1.0f) * 255.0f + 0.5f);
        p[3] = 255;
    };
    for (std::uint32_t y = 0; y < out_side; ++y)
        for (std::uint32_t x = 0; x < out_side; ++x) put(x, y, 0.02f, 0.02f, 0.05f);
    const auto tile = [&](std::uint32_t tx, std::uint32_t ty, std::uint32_t size, const float frame[3], float tint) {
        const std::uint32_t x0 = tx / step, y0 = ty / step, n = std::max(1u, size / step), border = n >= 8 ? 2u : 1u;
        for (std::uint32_t y = 0; y < n; ++y)
            for (std::uint32_t x = 0; x < n; ++x) {
                const bool edge = x < border || y < border || x + border >= n || y + border >= n;
                if (edge) { put(x0 + x, y0 + y, frame[0], frame[1], frame[2]); continue; }
                const std::size_t at = static_cast<std::size_t>((y0 + y) * step) * side + (x0 + x) * step;
                const float d = at < depths.size() ? std::clamp(depths[at], 0.0f, 1.0f) : 1.0f;
                const float grey = 0.15f + 0.6f * (1.0f - d);
                put(x0 + x, y0 + y, grey + (frame[0] - grey) * tint, grey + (frame[1] - grey) * tint, grey + (frame[2] - grey) * tint);
            }
    };
    for (const LocalShadowLightState& l : state.lights) {
        float c[3];
        local_shadow_face_colour(l.face, c);
        const float k = l.drawn ? 1.0f : 0.4f;
        const float frame[3] = {c[0] * k, c[1] * k, c[2] * k};
        for (std::uint32_t f = 0; f < l.faces; ++f) tile(l.x[f], l.y[f], l.face, frame, l.drawn ? 0.25f : 0.0f);
        const float m = l.moving_drawn ? 1.0f : 0.4f;
        const float moving[3] = {1.0f * m, 0.2f * m, 0.8f * m};
        for (std::uint32_t f = 0; f < l.moving_faces; ++f) tile(l.mx[f], l.my[f], l.face, moving, l.moving_drawn ? 0.25f : 0.0f);
    }
}

LocalShadowState Renderer::local_shadow_state() const {
    LocalShadowState st;
    st.atlas = stats_.local_shadow_atlas;
    st.views_drawn = stats_.local_shadow_views_rendered;
    st.views_cached = stats_.local_shadow_views_cached;
    st.views_deferred = stats_.local_shadow_views_deferred;
    st.views_moving = stats_.local_shadow_views_moving;
    st.lights_shrunk = stats_.local_shadow_lights_shrunk;
    st.texels_drawn = stats_.local_shadow_texels_rendered;
    const ls::Cache* cache = local_shadow_cache_.get();
    if (cache != nullptr) {
        const ls::Settings& ps = cache->last_settings();
        st.face_cap = std::max(ps.face_cap == 0 ? 0u : std::bit_floor(ps.face_cap), ls::kFloorFace);
        st.atlas_cap = ps.atlas_cap;
        st.update_texels = ps.update_texels;
        st.moving_interval = ps.moving_interval;
    }
    for (std::size_t i = 0; i < lights_.size() && i < stats_.lights; ++i) {
        const ExtractedLight& l = lights_[i];
        if (l.light.kind == LightKind::Directional || !l.light.shadows) continue;
        if (i * 16 + 15 < light_records_.size() && light_records_[i * 16 + 15] < 0) ++st.lights_folded;
    }
    std::map<std::uint32_t, std::size_t> of_light;
    for (const ShadowView& v : shadow_views_) {
        if (!v.local()) continue;
        auto [it, fresh] = of_light.try_emplace(v.light, st.lights.size());
        if (fresh) {
            LocalShadowLightState s;
            const ExtractedLight& l = lights_[v.light];
            s.entity = l.entity;
            s.kind = l.light.kind;
            s.face = v.size;
            const std::uint64_t key = v.light < local_shadow_keys_.size() ? local_shadow_keys_[v.light] : 0u;
            s.asked = cache != nullptr ? cache->wanted(key) : v.size;
            s.shrunk = s.asked > v.size;
            st.lights.push_back(s);
        }
        LocalShadowLightState& s = st.lights[it->second];
        if (v.layer == 2) {
            if (s.moving_faces < 6) { s.mx[s.moving_faces] = v.x; s.my[s.moving_faces] = v.y; ++s.moving_faces; }
            s.moving_drawn = s.moving_drawn || v.render;
        } else if (s.faces < 6) {
            s.x[s.faces] = v.x; s.y[s.faces] = v.y; ++s.faces;
            s.drawn = s.drawn || v.render;
        }
    }
    return st;
}

bool Renderer::read_local_shadow_atlas(std::vector<float>& out, std::uint32_t& size) {
    if (!local_shadow_atlas_.valid() || local_shadow_atlas_size_ == 0) return false;
    return read_texture_r32f(local_shadow_atlas_, local_shadow_atlas_state_, local_shadow_atlas_size_, out, size);
}

}  // namespace jage::renderer
