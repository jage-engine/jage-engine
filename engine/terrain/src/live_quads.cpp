#include "jage/terrain/live_quads.hpp"

#include <algorithm>
#include <cmath>
#include <map>

#include "edit_detail.hpp"
#include "jage/core/profiler.hpp"

namespace jage::terrain {

struct LiveQuads::Impl {
    struct Tile {
        std::string directory;
        EditTile file;
        std::vector<std::uint8_t> paint, holes;  // as edited, one a quad
        std::vector<std::uint16_t> blend;
        std::vector<float> reach;                // the stroke's heaviest dab on each quad
    };
    std::string chunks;
    scene::WorldTerrain terrain;
    scene::WorldGrid grid;
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::map<std::uint32_t, Tile> tiles;
    GlobalRect dirty, touched;
    std::string invalid;
    bool begun = false, painting = true;

    Tile* tile(std::uint32_t cx, std::uint32_t cz, std::string& error) {
        const std::uint32_t key = cz * grid.count_x + cx;
        if (const auto it = tiles.find(key); it != tiles.end()) return &it->second;
        Tile t;
        if (!platform::checked_child(root.get(), chunks, grid.key_of(cx, cz), t.directory, error) || !read_edit_tile(t.directory, terrain, grid, cx, cz, t.file, error, root.get())) return nullptr;
        const std::size_t quads = static_cast<std::size_t>(terrain.samples - 1) * (terrain.samples - 1);
        t.paint = t.file.paint;
        t.holes = t.file.holes;
        t.paint.resize(quads, 0);
        t.holes.resize(quads, 0);
        t.blend = t.file.blend;
        t.blend.resize(quads, 0);
        t.reach.resize(quads, 0);
        return &tiles.emplace(key, std::move(t)).first->second;
    }
    Tile* at(std::uint32_t x, std::uint32_t z, std::size_t& i, std::string& error) {
        const std::uint32_t q = terrain.samples - 1;
        if (!invalid.empty()) { error = invalid; return nullptr; }
        if (x >= grid.count_x * q || z >= grid.count_z * q) { error = "the quad lies beyond the world's grid"; return nullptr; }
        i = static_cast<std::size_t>(z % q) * q + x % q;
        return tile(x / q, z / q, error);
    }
};

LiveQuads::LiveQuads(std::string_view world_directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, std::shared_ptr<const platform::ResolvedRoot> root) : impl_(std::make_unique<Impl>()) {
    Impl& m = *impl_;
    m.terrain = terrain;
    m.grid = grid;
    m.root = std::move(root);
    if (!terrain.set) m.invalid = "the world has no terrain block";
    else if (terrain.valid(m.invalid) && grid.valid(m.invalid)) (void)platform::checked_child(m.root.get(), world_directory, "chunks", m.chunks, m.invalid);
}
LiveQuads::~LiveQuads() = default;

bool LiveQuads::add(const Stroke& dab, std::string& error) {
    JAGE_PROFILE_ZONE("terrain.live.quads", "terrain");
    Impl& m = *impl_;
    if (!m.invalid.empty()) { error = m.invalid; return false; }
    if (!check_stroke(dab, error)) return false;
    const bool paint = dab.brush == Brush::Paint;
    if (!paint && dab.brush != Brush::Hole) { error = "a quad stroke needs paint or hole"; return false; }
    if (m.begun && paint != m.painting) { error = "one stroke paints or cuts, not both"; return false; }
    if (paint && dab.layer >= m.terrain.layers.size()) { error = "layer is outside the world's terrain palette"; return false; }
    const std::uint32_t q = m.terrain.samples - 1, last_x = m.grid.count_x * q - 1, last_z = m.grid.count_z * q - 1;
    const float spacing = static_cast<float>(m.grid.cell) / static_cast<float>(q);
    const double radius = static_cast<double>(dab.radius) / static_cast<double>(spacing);
    const double min_x = std::ceil(dab.x - radius - 0.5) - 1, max_x = std::floor(dab.x + radius - 0.5) + 1;
    const double min_z = std::ceil(dab.z - radius - 0.5) - 1, max_z = std::floor(dab.z + radius - 0.5) + 1;
    if (!std::isfinite(min_x) || !std::isfinite(max_x) || max_x < 0 || max_z < 0 || min_x > last_x || min_z > last_z) { error = "stroke touches no global quads"; return false; }
    const auto bound = [](double v, std::uint32_t last) { return static_cast<std::uint32_t>(std::clamp(v, 0.0, static_cast<double>(last))); };
    const std::uint32_t x0 = bound(min_x, last_x), x1 = bound(max_x, last_x), z0 = bound(min_z, last_z), z1 = bound(max_z, last_z);
    // every tile is read before the first quad changes
    for (std::uint32_t cz = z0 / q; cz <= z1 / q; ++cz)
        for (std::uint32_t cx = x0 / q; cx <= x1 / q; ++cx) {
            bool reached = false;
            for (std::uint32_t z = std::max(z0, cz * q); z <= std::min(z1, cz * q + q - 1) && !reached; ++z)
                for (std::uint32_t x = std::max(x0, cx * q); x <= std::min(x1, cx * q + q - 1) && !reached; ++x) reached = paint ? quad_weight(dab, x, z, spacing) > 0 : brush_quad(dab, x, z, spacing);
            if (reached && m.tile(cx, cz, error) == nullptr) return false;
        }
    const std::uint8_t value = paint ? static_cast<std::uint8_t>(dab.layer) : static_cast<std::uint8_t>(dab.cut ? 1 : 0);
    m.begun = true;
    m.painting = paint;
    for (std::uint32_t z = z0; z <= z1; ++z)
        for (std::uint32_t x = x0; x <= x1; ++x) {
            const float weight = paint ? quad_weight(dab, x, z, spacing) : brush_quad(dab, x, z, spacing) ? 1.0f : 0.0f;
            if (!(weight > 0)) continue;
            std::size_t i = 0;
            Impl::Tile* t = m.at(x, z, i, error);
            if (t == nullptr) return false;
            if (paint) {
                // the edge keeps its falloff however long the brush stays: the heaviest dab counts, laid over the ground before the stroke
                if (weight <= t->reach[i]) continue;
                t->reach[i] = weight;
                const QuadLayers laid = lay_over(detail::quad_of(t->file, i), value, weight);
                if (laid == QuadLayers{t->paint[i], t->blend[i]}) continue;
                t->paint[i] = laid.first;
                t->blend[i] = laid.blend;
            } else if (std::uint8_t& held = t->holes[i]; held == value) continue;
            else held = value;
            m.dirty.grow(x, z);
            m.touched.grow(x, z);
        }
    return true;
}

void LiveQuads::reset() noexcept {
    Impl& m = *impl_;
    for (auto& [key, t] : m.tiles) {
        (void)key;
        std::fill(t.paint.begin(), t.paint.end(), std::uint8_t{0});
        std::fill(t.holes.begin(), t.holes.end(), std::uint8_t{0});
        std::fill(t.blend.begin(), t.blend.end(), std::uint16_t{0});
        std::fill(t.reach.begin(), t.reach.end(), 0.0f);
        std::copy(t.file.blend.begin(), t.file.blend.end(), t.blend.begin());
        std::copy(t.file.paint.begin(), t.file.paint.end(), t.paint.begin());
        std::copy(t.file.holes.begin(), t.file.holes.end(), t.holes.begin());
    }
    m.dirty.grow(m.touched);
}

GlobalRect LiveQuads::take_dirty() noexcept { return std::exchange(impl_->dirty, GlobalRect{}); }
const GlobalRect& LiveQuads::touched() const noexcept { return impl_->touched; }

bool LiveQuads::quad(std::uint32_t x, std::uint32_t z, std::uint8_t& out, std::string& error) {
    std::size_t i = 0;
    const Impl::Tile* t = impl_->at(x, z, i, error);
    if (t == nullptr) return false;
    out = t->holes[i] != 0 ? kCutQuad : t->paint[i];
    return true;
}
bool LiveQuads::blend(std::uint32_t x, std::uint32_t z, std::uint16_t& out, std::string& error) {
    std::size_t i = 0;
    const Impl::Tile* t = impl_->at(x, z, i, error);
    if (t == nullptr) return false;
    out = t->blend[i];
    return true;
}
bool LiveQuads::layer(std::uint32_t x, std::uint32_t z, std::uint8_t& out, std::string& error) {
    std::size_t i = 0;
    const Impl::Tile* t = impl_->at(x, z, i, error);
    if (t == nullptr) return false;
    out = t->paint[i];
    return true;
}

bool LiveQuads::finish(StrokeEdit& out, std::string& error) {
    Impl& m = *impl_;
    out = StrokeEdit{};
    if (!m.invalid.empty()) { error = m.invalid; return false; }
    StrokeEdit edit;
    edit.samples = m.terrain.samples;
    for (const auto& [key, t] : m.tiles) {
        (void)key;
        if (m.painting) detail::paint_diff(t.directory, m.terrain.samples - 1, t.file, t.paint, t.blend, edit);
        else detail::quad_diff(t.directory, EditLayer::Holes, m.terrain.samples - 1, t.file.holes, t.holes, edit);
    }
    out = std::move(edit);
    return true;
}

}  // namespace jage::terrain
