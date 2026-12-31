#include "render_impl.hpp"

#include <cmath>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"

namespace jage::terrain {
namespace {
std::uint8_t channel(float v) noexcept {
    return static_cast<std::uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
}

std::int64_t fixed(double v) {
    return core::saturate_cast<std::int64_t>(std::round(v));
}

constexpr std::uint32_t kColourSide = 512;
constexpr std::int64_t kUnit = 4096;
constexpr std::int64_t kHeight = 1 << 20;
std::int64_t height_at(const RenderTile& tile, std::int64_t x, std::int64_t z, std::int64_t base, std::int64_t quantum) {
    const auto ix = std::min(static_cast<int>(x / kUnit), static_cast<int>(tile.samples) - 2);
    const auto iz = std::min(static_cast<int>(z / kUnit), static_cast<int>(tile.samples) - 2);
    const auto tx = x - ix * kUnit, tz = z - iz * kUnit;
    const auto row = [&](int j) { return tile.code(ix, j) * (kUnit - tx) + tile.code(ix + 1, j) * tx; };
    const auto code = (row(iz) * (kUnit - tz) + row(iz + 1) * tz + kUnit / 2) / kUnit;
    return base + (code * quantum + kUnit * kHeight / 2) / (kUnit * kHeight);
}
}

JageTerrainClipmap::JageTerrainClipmap(const scene::WorldTerrain& t, const scene::WorldGrid& grid, const TerrainMaterial& material, const detail::LayerArrays& layers)
    : grid_(grid), base_(t.base), quantum_(t.quantum), palette_(std::make_shared<Palette>()), slots_(static_cast<std::size_t>(grid.count_x) * grid.count_z) {
    auto& p = *palette_;
    const double spacing = grid.cell / (t.samples - 1);
    p.extent_x = material.colour_quads_x ? material.colour_quads_x * spacing : grid.cell * grid.count_x;
    p.extent_z = material.colour_quads_z ? material.colour_quads_z * spacing : grid.cell * grid.count_z;
    p.layers.fill({channel(material.color.r), channel(material.color.g), channel(material.color.b)});
    for (std::size_t i = 0; i < std::min(p.layers.size(), layers.remap.size()); ++i) {
        const auto index = layers.remap[i];
        if (index >= layers.records.size()) continue;
        const auto& mean = layers.records[index].diffuse_remap_scale;
        p.layers[i] = {channel(mean[0]), channel(mean[1]), channel(mean[2])};
    }
}

namespace detail {
assets::TextureBlob clipmap_colour_blob(const assets::TextureBlob& blob) {
    assets::TextureBlob out;
    if (blob.mips.empty()) return out;
    auto mip = std::find_if(blob.mips.begin(), blob.mips.end(), [](const assets::TextureMip& m) { return std::max(m.width, m.height) <= kColourSide; });
    if (mip == blob.mips.end()) mip = std::prev(mip);
    out.format = blob.format;
    out.width = mip->width;
    out.height = mip->height;
    out.srgb = blob.srgb;
    out.mips.push_back(*mip);
    return out;
}
}  // namespace detail

void JageTerrainClipmap::colour_map(const assets::TextureBlob& blob, bool srgb) {
    if (blob.mips.empty()) return;
    auto mip = std::find_if(blob.mips.begin(), blob.mips.end(), [](const assets::TextureMip& m) { return std::max(m.width, m.height) <= kColourSide; });
    if (mip == blob.mips.end()) mip = std::prev(mip);
    palette_->format = blob.format;
    palette_->srgb = srgb;
    palette_->source = *mip;
}

void JageTerrainClipmap::Palette::read(bool on, std::uint32_t count) {
    if (count == 0) return;
    const bool before = readers > 0;
    readers = on ? readers + count : readers - std::min(readers, count);
    if (before == (readers > 0)) return;
    if (readers == 0) {
        std::vector<Colour>().swap(map);
        return;
    }
    if (source.bytes.empty()) return;
    assets::Image image;
    std::string error;
    const std::size_t size = static_cast<std::size_t>(source.width) * source.height;
    if (!assets::decode_texture(format, source.width, source.height, source.bytes, image, error) || image.pixels.size() != size * 4) {
        core::emit(core::Severity::Warning, "terrain", "the scene clipmap takes the layers' mean colours: the colour map does not decode" + (error.empty() ? std::string() : " (" + error + ")"));
        source = {};
        return;
    }
    std::array<std::uint8_t, 256> lut{};
    for (std::size_t i = 0; i < lut.size(); ++i) {
        const float v = static_cast<float>(i) / 255.0f;
        lut[i] = !srgb ? static_cast<std::uint8_t>(i) : channel(v <= 0.04045f ? v / 12.92f : core::detmath::powf((v + 0.055f) / 1.055f, 2.4f));
    }
    width = source.width;
    height = source.height;
    map.resize(size);
    for (std::size_t i = 0; i < size; ++i) for (std::size_t k = 0; k < 3; ++k) map[i][k] = lut[image.pixels[4 * i + k]];
}

void JageTerrainClipmap::observed(bool on) {
    readers_ = on ? readers_ + 1 : readers_ - std::min(readers_, 1u);
    palette_->read(on, 1);
}

std::uint64_t JageTerrainClipmap::cpu_bytes() const noexcept {
    return sizeof(*this) + slots_.capacity() * sizeof(Slot) + (near_ ? 0 : sizeof(Palette) + palette_->map.capacity() * sizeof(Colour) + palette_->source.bytes.capacity());
}

void JageTerrainClipmap::set_far(const std::shared_ptr<JageTerrainClipmap>& near) {
    near_ = near;
    palette_->read(false, readers_);
    palette_ = near->palette_;
    palette_->read(true, readers_);
}

void JageTerrainClipmap::change(std::size_t cell, const Box& box) {
    auto [it, added] = changes_.try_emplace(cell, box);
    if (!added) for (int k = 0; k < 3; ++k) {
        it->second.lo[k] = std::min(it->second.lo[k], box.lo[k]);
        it->second.hi[k] = std::max(it->second.hi[k], box.hi[k]);
    }
}

void JageTerrainClipmap::set(std::size_t cell, std::shared_ptr<const RenderTile> tile) {
    const std::lock_guard lock(mutex_);
    bounds_dirty_ = true;
    Slot& slot = slots_[cell];
    if (slot.tile) change(cell, slot.box);
    slot.tile = std::move(tile);
    if (slot.tile) {
        slot.box = box_of(*slot.tile);
        change(cell, slot.box);
    }
}

JageTerrainClipmap::Box JageTerrainClipmap::box_of(const RenderTile& t) const {
    const double x = grid_.origin_x + grid_.cell * t.cx, z = grid_.origin_z + grid_.cell * t.cz;
    const double reach = renderer::kClipmapDistanceReach * renderer::scene_clipmap_voxel_size(renderer::kClipmapMaxLevels - 1);
    return {{x, static_cast<double>(t.lo.back()) - reach, z}, {x + grid_.cell, static_cast<double>(t.hi.back()), z + grid_.cell}};
}

void JageTerrainClipmap::edit(std::size_t cell, std::shared_ptr<const RenderTile> tile, const TileRect& rect) {
    const std::lock_guard lock(mutex_);
    Slot& slot = slots_[cell];
    const Box next = box_of(*tile);
    // a sample more on each side: a height reaches to its neighbours
    const double spacing = grid_.cell / (tile->samples - 1);
    const double lo[2] = {next.lo[0] + spacing * (rect.x0 - 1), next.lo[2] + spacing * (rect.z0 - 1)}, hi[2] = {next.lo[0] + spacing * (rect.x1 + 1), next.lo[2] + spacing * (rect.z1 + 1)};
    Box box{{std::max(next.lo[0], lo[0]), next.lo[1], std::max(next.lo[2], lo[1])}, {std::min(next.hi[0], hi[0]), next.hi[1], std::min(next.hi[2], hi[1])}};
    if (slot.tile) { box.lo[1] = std::min(box.lo[1], slot.box.lo[1]); box.hi[1] = std::max(box.hi[1], slot.box.hi[1]); }
    slot.tile = std::move(tile);
    slot.box = next;
    bounds_dirty_ = true;
    if (box.lo[0] <= box.hi[0] && box.lo[2] <= box.hi[2]) change(cell, box);
}

void JageTerrainClipmap::bounds(double lo[3], double hi[3]) const noexcept {
    const std::lock_guard lock(mutex_);
    if (!bounds_dirty_) {
        std::copy_n(bounds_.lo, 3, lo);
        std::copy_n(bounds_.hi, 3, hi);
        return;
    }
    bool first = true;
    for (const Slot& s : slots_) if (s.tile) {
        for (int k = 0; k < 3; ++k) {
            lo[k] = first ? s.box.lo[k] : std::min(lo[k], s.box.lo[k]);
            hi[k] = first ? s.box.hi[k] : std::max(hi[k], s.box.hi[k]);
        }
        first = false;
    }
    if (first) for (int k = 0; k < 3; ++k) { lo[k] = 1; hi[k] = -1; }
    std::copy_n(lo, 3, bounds_.lo);
    std::copy_n(hi, 3, bounds_.hi);
    bounds_dirty_ = false;
}

void JageTerrainClipmap::take_changes(std::vector<Box>& out) {
    const std::lock_guard lock(mutex_);
    for (const auto& change : changes_) out.push_back(change.second);
    changes_.clear();
}

std::shared_ptr<const RenderTile> JageTerrainClipmap::at(double x, double z) const {
    const double cx = (x - grid_.origin_x) / grid_.cell, cz = (z - grid_.origin_z) / grid_.cell;
    if (cx < 0 || cz < 0 || cx >= grid_.count_x || cz >= grid_.count_z) return {};
    const std::lock_guard lock(mutex_);
    return slots_[static_cast<std::size_t>(cz) * grid_.count_x + static_cast<std::size_t>(cx)].tile;
}

void JageTerrainClipmap::voxelise(std::uint32_t level, const renderer::ClipmapInt3& brick, renderer::ClipmapBrick& rows,
                                   std::span<renderer::ClipmapCellSum> sums) const {
    constexpr int n = static_cast<int>(renderer::kClipmapBrick);
    const double v = renderer::scene_clipmap_voxel_size(level);
    const double ox = brick.x * (n * v), oz = brick.z * (n * v);
    const auto base = fixed((base_ / v - static_cast<double>(brick.y) * n) * 16);
    const auto quantum = std::clamp<std::int64_t>(fixed(quantum_ / v * 16 * kHeight), 0, 1LL << 33);
    const auto one_tile = [&](const scene::WorldGrid& grid) {
        const auto inside = [&](double corner, double origin) {
            const double index = (corner - origin) / grid.cell;
            return (index - std::floor(index)) * grid.cell + v * n <= grid.cell;
        };
        return inside(ox, grid.origin_x) && inside(oz, grid.origin_z);
    };
    const bool whole = one_tile(grid_);
    const auto resident = whole ? at(ox + v * 0.5, oz + v * 0.5) : nullptr;
    if (whole && !resident) return;
    const bool covered = near_ && one_tile(near_->grid_);
    if (covered && near_->at(ox + v * 0.5, oz + v * 0.5)) return;
    const auto& palette = *palette_;
    for (int z = 0; z < n; ++z) for (int x = 0; x < n; ++x) {
        const double wx = ox + (x + 0.5) * v, wz = oz + (z + 0.5) * v;
        if (near_ && !covered && near_->at(wx, wz)) continue;
        const auto part = whole ? nullptr : at(wx, wz);
        const auto& tile = whole ? resident : part;
        if (!tile) continue;
        const auto& t = *tile;
        const auto end = (t.samples - 1) * kUnit;
        const auto position = [&](double d) { return std::clamp(fixed(d * static_cast<double>(end) / grid_.cell), std::int64_t{0}, end); };
        const double dx = wx - grid_.origin_x - t.cx * grid_.cell, dz = wz - grid_.origin_z - t.cz * grid_.cell;
        const int qx = static_cast<int>(std::min(end - 1, position(dx)) / kUnit);
        const int qz = static_cast<int>(std::min(end - 1, position(dz)) / kUnit);
        const std::uint8_t layer = t.surface.empty() ? 0 : t.quad(qx, qz);
        if (layer == kCutQuad) continue;
        const auto x0 = position(dx - v * 0.5), x1 = position(dx + v * 0.5);
        const auto z0 = position(dz - v * 0.5), z1 = position(dz + v * 0.5);
        const auto height = [&](std::int64_t i, std::int64_t j) { return height_at(t, i, j, base, quantum); };
        const auto a = height(x0, z0), b = height(x1, z0), c = height(x0, z1), d = height(x1, z1);
        auto lo = std::min({a, b, c, d}), hi = std::max({a, b, c, d});
        for (auto j = z0 / kUnit + 1; j * kUnit < z1; ++j) for (auto i = x0 / kUnit + 1; i * kUnit < x1; ++i) {
            const auto h = height(i * kUnit, j * kUnit);
            lo = std::min(lo, h); hi = std::max(hi, h);
        }
        if (hi <= 0 || lo >= n * 16 + 64) continue;
        Colour colour = palette.layers[layer];
        if (!palette.map.empty()) {
            const double u = (ox + ((x & ~1) + 1) * v - grid_.origin_x) / palette.extent_x;
            const double w = (oz + ((z & ~1) + 1) * v - grid_.origin_z) / palette.extent_z;
            const auto i = std::min(palette.width - 1, static_cast<std::uint32_t>(std::clamp(u, 0.0, 1.0) * palette.width));
            const auto j = std::min(palette.height - 1, static_cast<std::uint32_t>(std::clamp(w, 0.0, 1.0) * palette.height));
            colour = palette.map[static_cast<std::size_t>(j) * palette.width + i];
        }
        for (int y = 0; y < n; ++y) {
            if (y * 16 >= hi || (y + 1) * 16 <= lo - 64) continue;
            rows.rows[static_cast<std::size_t>(y + z * n)] |= 1u << static_cast<unsigned>(x);
            if ((y + 1) * 16 < lo) continue;
            auto& sum = sums[static_cast<std::size_t>(x / 2 + (y / 2 + z / 2 * 8) * 8)];
            ++sum.n;
            sum.r += colour[0]; sum.g += colour[1]; sum.b += colour[2];
            sum.nx += 32 * (a + c - b - d);
            sum.ny += 1024;
            sum.nz += 32 * (a + b - c - d);
        }
    }
}
}
