#include "jage/terrain/live_stroke.hpp"

#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <set>
#include <unordered_map>

#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "edit_internal.hpp"

namespace jage::terrain {

namespace {
bool equal(float a, float b) { return std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b); }
}  // namespace

void GlobalRect::grow(std::uint32_t x, std::uint32_t z) noexcept {
    if (empty()) { *this = GlobalRect{x, z, x, z}; return; }
    x0 = std::min(x0, x); z0 = std::min(z0, z);
    x1 = std::max(x1, x); z1 = std::max(z1, z);
}
void GlobalRect::grow(const GlobalRect& r) noexcept {
    if (r.empty()) return;
    grow(r.x0, r.z0);
    grow(r.x1, r.z1);
}

struct LiveStroke::Impl {
    struct Tile {
        std::string directory;
        EditTile file;
        std::vector<float> before, delta;  // the sculpt layer as on disk and as edited, by sample
        SampleRect region;
        bool dirty = false;
    };
    struct Copy { Tile* tile; std::uint32_t x, z; };
    struct Out { std::uint32_t x, z; float delta; };

    std::string chunks;
    scene::WorldTerrain terrain;
    scene::WorldGrid grid;
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::unordered_map<std::uint32_t, std::unique_ptr<Tile>> tiles;
    GlobalRect dirty, touched;
    std::vector<Out> out;
    std::string invalid;

    Tile* tile(std::uint32_t cx, std::uint32_t cz, std::string& error) {
        const std::uint32_t key = cz * grid.count_x + cx;
        if (const auto it = tiles.find(key); it != tiles.end()) return it->second.get();
        JAGE_PROFILE_ZONE("terrain.live.read", "terrain");
        auto t = std::make_unique<Tile>();
        t->directory = platform::join(chunks, grid.key_of(cx, cz));
        if (!read_edit_tile(t->directory, terrain, grid, cx, cz, t->file, error, root.get())) return nullptr;
        t->before.assign(t->file.base.size(), 0.0f);
        const std::uint32_t side = (terrain.samples + kSculptSide - 1) / kSculptSide;
        for (const auto& [index, block] : t->file.sculpt.blocks)
            for (std::uint32_t i = 0; i < block.size(); ++i) {
                const std::uint32_t x = index % side * kSculptSide + i % kSculptSide, z = index / side * kSculptSide + i / kSculptSide;
                if (x < terrain.samples && z < terrain.samples) t->before[static_cast<std::size_t>(z) * terrain.samples + x] = block[i];
            }
        t->delta = t->before;
        return tiles.emplace(key, std::move(t)).first->second.get();
    }
    // The one, two or four copies of a global sample, the first the tile of the lower grid index; they have to agree.
    std::size_t copies(std::uint32_t x, std::uint32_t z, std::array<Copy, 4>& c, std::string& error) {
        const std::uint32_t q = terrain.samples - 1;
        const std::uint32_t x0 = x == 0 ? 0 : (x - 1) / q, x1 = std::min(x / q, grid.count_x - 1);
        const std::uint32_t z0 = z == 0 ? 0 : (z - 1) / q, z1 = std::min(z / q, grid.count_z - 1);
        std::size_t n = 0;
        for (std::uint32_t cz = z0; cz <= z1; ++cz)
            for (std::uint32_t cx = x0; cx <= x1; ++cx) {
                Tile* t = tile(cx, cz, error);
                if (t == nullptr) return 0;
                c[n++] = Copy{t, x - cx * q, z - cz * q};
            }
        for (std::size_t k = 1; k < n; ++k) {
            const std::size_t i = index(c[0]), j = index(c[k]);
            if (equal(c[0].tile->file.base[i], c[k].tile->file.base[j]) && equal(c[0].tile->delta[i], c[k].tile->delta[j])) continue;
            error = "shared sample (" + std::to_string(x) + ", " + std::to_string(z) + ") differs between " + c[0].tile->directory + " and " + c[k].tile->directory;
            return 0;
        }
        return n;
    }
    [[nodiscard]] std::size_t index(const Copy& c) const noexcept { return static_cast<std::size_t>(c.z) * terrain.samples + c.x; }
    [[nodiscard]] float composed(const Copy& c) const noexcept {
        const std::size_t i = index(c);
        return c.tile->delta[i] == 0 ? c.tile->file.base[i] : c.tile->file.base[i] + c.tile->delta[i];
    }
    void mark(Tile& t, std::uint32_t x, std::uint32_t z) noexcept {
        if (!t.dirty) { t.region = SampleRect{x, z, x + 1, z + 1}; t.dirty = true; return; }
        t.region.x0 = std::min(t.region.x0, x); t.region.z0 = std::min(t.region.z0, z);
        t.region.x1 = std::max(t.region.x1, x + 1); t.region.z1 = std::max(t.region.z1, z + 1);
    }
};

LiveStroke::LiveStroke(std::string_view world_directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, std::shared_ptr<const platform::ResolvedRoot> root)
    : impl_(std::make_unique<Impl>()) {
    Impl& m = *impl_;
    m.chunks = platform::join(world_directory, "chunks");
    m.terrain = terrain;
    m.grid = grid;
    m.root = std::move(root);
    if (!terrain.set) m.invalid = "the world has no terrain block";
    else if (!terrain.valid(m.invalid)) return;
    else (void)grid.valid(m.invalid);
}
LiveStroke::~LiveStroke() = default;

bool LiveStroke::add(const Stroke& dab, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.live.dab", "terrain");
    Impl& m = *impl_;
    if (!m.invalid.empty()) { error = m.invalid; return false; }
    if (!check_stroke(dab, error)) return false;
    const std::uint32_t last_x = last_sample_x(m.terrain, m.grid), last_z = last_sample_z(m.terrain, m.grid);
    const float spacing = static_cast<float>(m.grid.cell) / static_cast<float>(m.terrain.samples - 1);
    if (!std::isfinite(spacing) || spacing <= 0) { error = "terrain sample spacing must be positive finite metres"; return false; }
    if (dab.brush == Brush::Paint || dab.brush == Brush::Hole) { error = "a live stroke paints heights only"; return false; }
    detail::Footprint area(dab, spacing);
    if (!area.init(last_x, last_z, error)) return false;
    m.out.clear();
    std::array<Impl::Copy, 4> at, near;
    bool touched = false;
    for (std::uint32_t z = area.z0; z <= area.z1; ++z) {
        area.begin_row(z);
        for (std::uint32_t x = area.x0; x <= area.x1; ++x) {
            const float weight = area.weight(x, z);
            if (weight <= 0) continue;
            touched = true;
            if (m.copies(x, z, at, error) == 0) return false;
            const std::size_t i = m.index(at[0]);
            const float base = at[0].tile->file.base[i], before = at[0].tile->delta[i];
            float smooth = 0;
            if (dab.brush == Brush::Smooth) {
                double sum = 0;
                for (int dz = -1; dz <= 1; ++dz)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const auto nx = static_cast<std::uint32_t>(std::clamp(static_cast<std::int64_t>(x) + dx, std::int64_t{0}, static_cast<std::int64_t>(last_x)));
                        const auto nz = static_cast<std::uint32_t>(std::clamp(static_cast<std::int64_t>(z) + dz, std::int64_t{0}, static_cast<std::int64_t>(last_z)));
                        if (m.copies(nx, nz, near, error) == 0) return false;
                        sum += static_cast<double>(m.composed(near[0]));
                    }
                smooth = static_cast<float>(sum / 9.0);
            }
            float after = detail::brush_delta_with_weight(dab, x, z, spacing, weight, base, before, smooth);
            if (after == 0) after = 0;
            const float height = after == 0 ? base : base + after;
            if (!std::isfinite(after) || after == FLT_MAX || !std::isfinite(height) || height == FLT_MAX ||
                static_cast<double>(height) < m.terrain.base - m.terrain.quantum * 0.5 || static_cast<double>(height) > m.terrain.base + m.terrain.quantum * 65535.5) {
                error = "stroke produces a height outside the world range at global sample (" + std::to_string(x) + ", " + std::to_string(z) + ")";
                return false;
            }
            if (!equal(after, before)) m.out.push_back(Impl::Out{x, z, after});
        }
    }
    if (!touched) { error = "stroke touches no global samples"; return false; }
    for (const Impl::Out& o : m.out) {
        const std::size_t n = m.copies(o.x, o.z, at, error);
        for (std::size_t k = 0; k < n; ++k) { at[k].tile->delta[m.index(at[k])] = o.delta; }
        for (std::size_t k = 0; k < n; ++k) m.mark(*at[k].tile, at[k].x, at[k].z);
        m.dirty.grow(o.x, o.z);
        m.touched.grow(o.x, o.z);
    }
    return true;
}

void LiveStroke::reset() noexcept {
    Impl& m = *impl_;
    for (auto& [key, t] : m.tiles) { t->delta = t->before; t->dirty = false; }
    m.dirty.grow(m.touched);
}

GlobalRect LiveStroke::take_dirty() noexcept { return std::exchange(impl_->dirty, GlobalRect{}); }
const GlobalRect& LiveStroke::touched() const noexcept { return impl_->touched; }

bool LiveStroke::height(std::uint32_t x, std::uint32_t z, float& out, std::string& error) {
    Impl& m = *impl_;
    if (!m.invalid.empty()) { error = m.invalid; return false; }
    const std::uint32_t q = m.terrain.samples - 1;
    const std::uint32_t cx = std::min(x / q, m.grid.count_x - 1), cz = std::min(z / q, m.grid.count_z - 1);
    Impl::Tile* t = m.tile(cx, cz, error);
    if (t == nullptr) return false;
    out = m.composed(Impl::Copy{t, std::min(x - cx * q, q), std::min(z - cz * q, q)});
    return true;
}

bool LiveStroke::finish(StrokeEdit& out, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.live.finish", "terrain");
    Impl& m = *impl_;
    out = StrokeEdit{};
    if (!m.invalid.empty()) { error = m.invalid; return false; }
    const std::uint32_t n = m.terrain.samples;
    StrokeEdit edit;
    edit.samples = n;
    std::map<std::uint32_t, Impl::Tile*> order;
    for (auto& [key, t] : m.tiles) if (t->dirty) order.emplace(key, t.get());
    for (auto& [key, t] : order) {
        const std::uint32_t cx = key % m.grid.count_x, cz = key / m.grid.count_x;
        Sculpt edited = t->file.sculpt;
        SampleRect region;
        bool any = false;
        for (std::uint32_t z = t->region.z0; z < t->region.z1; ++z)
            for (std::uint32_t x = t->region.x0; x < t->region.x1; ++x) {
                const std::size_t i = static_cast<std::size_t>(z) * n + x;
                if (equal(t->delta[i], t->before[i])) continue;
                edited.set(x, z, t->delta[i]);
                region = any ? SampleRect{std::min(region.x0, x), std::min(region.z0, z), std::max(region.x1, x + 1), std::max(region.z1, z + 1)} : SampleRect{x, z, x + 1, z + 1};
                any = true;
                // a shared sample counts once, at the tile of the lower grid index
                if ((x != 0 || cx == 0) && (z != 0 || cz == 0)) ++edit.changed;
            }

        if (!any) continue;
        edited.prune();
        TileDiff diff;
        diff.directory = t->directory;
        diff.region = region;
        diff.before_hash = core::sha256(sculpt_bytes(t->file.sculpt));
        diff.after_hash = core::sha256(sculpt_bytes(edited));
        std::set<std::uint32_t> blocks;
        for (const auto& b : t->file.sculpt.blocks) blocks.insert(b.first);
        for (const auto& b : edited.blocks) blocks.insert(b.first);
        for (const std::uint32_t index : blocks) {
            const auto a = t->file.sculpt.blocks.find(index), b = edited.blocks.find(index);
            const bool had = a != t->file.sculpt.blocks.end(), has = b != edited.blocks.end();
            if (had && has && a->second == b->second) continue;
            BlockDiff block;
            block.index = index; block.had_before = had; block.has_after = has;
            if (had) block.before = a->second;
            if (has) block.after = b->second;
            diff.blocks.push_back(std::move(block));
        }
        edit.tiles.push_back(std::move(diff));
    }
    out = std::move(edit);
    return true;
}

}  // namespace jage::terrain
