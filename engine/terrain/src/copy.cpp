#include "jage/terrain/copy.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <utility>

#include "edit_detail.hpp"
#include "edit_internal.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"

namespace jage::terrain {
namespace {
constexpr double kFarthest = 1073741824.0;  // samples from the world's corner
constexpr double kRounding = 1e-7;          // of a sample: what the turn's arithmetic may miss the edge by

bool same_bits(float a, float b) noexcept { return std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b); }
std::uint32_t within(double v, std::uint32_t lo, std::uint32_t hi) noexcept { return static_cast<std::uint32_t>(std::clamp(v, static_cast<double>(lo), static_cast<double>(hi))); }

struct Bounds {
    double x0 = std::numeric_limits<double>::infinity(), z0 = x0, x1 = -x0, z1 = -x0;
    void take(const Point2& p) noexcept { x0 = std::min(x0, p.x); z0 = std::min(z0, p.z); x1 = std::max(x1, p.x); z1 = std::max(z1, p.z); }
    void widen(double by) noexcept { x0 -= by; z0 -= by; x1 += by; z1 += by; }
};
std::vector<Point2> source_ring(const CopySpec& spec) {
    if (spec.polygon.active()) return spec.polygon.outline;
    const double x0 = spec.rect.x, z0 = spec.rect.z, x1 = x0 + (spec.rect.width - 1.0), z1 = z0 + (spec.rect.depth - 1.0);
    return {{x0, z0}, {x1, z0}, {x1, z1}, {x0, z1}};
}

// The ground between a grid's samples, along the diagonal the drawn tiles and physics are split by.
float ground_at(std::span<const float> heights, std::uint32_t width, std::uint32_t depth, double x, double z) noexcept {
    const std::uint32_t x0 = within(x, 0, width > 1 ? width - 2 : 0), z0 = within(z, 0, depth > 1 ? depth - 2 : 0);
    const std::uint32_t x1 = std::min(x0 + 1, width - 1), z1 = std::min(z0 + 1, depth - 1);
    const double fx = std::clamp(x - x0, 0.0, 1.0), fz = std::clamp(z - z0, 0.0, 1.0);
    const auto h = [&](std::uint32_t sx, std::uint32_t sz) { return static_cast<double>(heights[static_cast<std::size_t>(sz) * width + sx]); };
    const double a = h(x0, z0), d = h(x1, z1);
    return static_cast<float>(fx >= fz ? a + (h(x1, z0) - a) * fx + (d - h(x1, z0)) * fz : a + (d - h(x0, z1)) * fx + (h(x0, z1) - a) * fz);
}

struct World {
    const scene::WorldTerrain& terrain;
    const scene::WorldGrid& grid;
    const platform::ResolvedRoot* root = nullptr;
    std::string chunks{};
    std::uint32_t quads = 0, last_x = 0, last_z = 0;
    double spacing = 1;

    bool read(std::uint32_t cx, std::uint32_t cz, std::string& directory, EditTile& tile, std::string& error) const {
        return platform::checked_child(root, chunks, grid.key_of(cx, cz), directory, error) && read_edit_tile(directory, terrain, grid, cx, cz, tile, error, root);
    }
    // The chunks that hold a copy of one of these samples.
    void each_chunk(std::uint32_t x0, std::uint32_t z0, std::uint32_t x1, std::uint32_t z1, std::set<std::uint32_t>& out) const {
        for (std::uint32_t cz = z0 == 0 ? 0 : (z0 - 1) / quads; cz <= std::min(z1 / quads, grid.count_z - 1); ++cz)
            for (std::uint32_t cx = x0 == 0 ? 0 : (x0 - 1) / quads; cx <= std::min(x1 / quads, grid.count_x - 1); ++cx) out.insert(cz * grid.count_x + cx);
    }
    // The chunk a point of the grid stands in; false beyond the world.
    bool chunk_of(const Point2& p, std::uint32_t& chunk) const noexcept {
        if (!(p.x >= 0) || !(p.z >= 0) || p.x > last_x || p.z > last_z) return false;
        chunk = std::min(static_cast<std::uint32_t>(p.z) / quads, grid.count_z - 1) * grid.count_x + std::min(static_cast<std::uint32_t>(p.x) / quads, grid.count_x - 1);
        return true;
    }
};

// The tiles of one pass, read by rising chunk number: every sample two of them share must be the same in both, or the copy would tear them.
class Borders {
public:
    bool join(const World& w, std::uint32_t cx, std::uint32_t cz, const EditTile& tile, std::string& error) {
        const std::uint32_t n = w.terrain.samples;
        const auto agrees = [&](std::uint32_t ox, std::uint32_t oz, bool column) {
            const auto it = read_.find(oz * w.grid.count_x + ox);
            if (it == read_.end()) return true;
            const std::vector<float>& theirs = column ? it->second.column : it->second.row;
            for (std::uint32_t i = 0; i < n; ++i) {
                const std::size_t at = column ? static_cast<std::size_t>(i) * n : i;
                if (same_bits(theirs[i], tile.base[at]) && same_bits(theirs[n + i], tile.heights[at])) continue;
                error = "shared sample (" + std::to_string(cx * w.quads + (column ? 0 : i)) + ", " + std::to_string(cz * w.quads + (column ? i : 0)) + ") differs between chunks " + w.grid.key_of(ox, oz) + " and " + w.grid.key_of(cx, cz);
                return false;
            }
            return true;
        };
        if ((cx > 0 && !agrees(cx - 1, cz, true)) || (cz > 0 && !agrees(cx, cz - 1, false))) return false;
        Edge& mine = read_[cz * w.grid.count_x + cx];
        for (const std::vector<float>* of : {&tile.base, &tile.heights})
            for (std::uint32_t i = 0; i < n; ++i) {
                mine.column.push_back((*of)[static_cast<std::size_t>(i) * n + n - 1]);
                mine.row.push_back((*of)[static_cast<std::size_t>(n - 1) * n + i]);
            }
        return true;
    }

private:
    struct Edge { std::vector<float> column, row; };  // the last ones, base and then height
    std::map<std::uint32_t, Edge> read_;
};

// The source as it was before the copy, whole: where the target overlaps it, no changed sample is ever read.
struct Source {
    std::uint32_t x0 = 0, z0 = 0, width = 0, depth = 0;  // samples; one quad less each way
    double base = 0, quantum = 1;
    std::vector<float> heights;
    std::vector<QuadLayers> layers;
    std::vector<std::uint8_t> holes, inside;             // inside: empty for a rectangle, else the quads whose centre the polygon covers

    [[nodiscard]] bool has_quads() const noexcept { return width > 1 && depth > 1; }
    [[nodiscard]] std::size_t quad(std::uint32_t x, std::uint32_t z) const noexcept { return static_cast<std::size_t>(z) * (width - 1) + x; }
    // Metres of a sample; `add`: those over the world's base, as a stamp adds them.
    [[nodiscard]] double height(const scene::WorldTerrain& terrain, std::uint32_t x, std::uint32_t z, bool add) const noexcept {
        const float h = heights[static_cast<std::size_t>(z) * width + x];
        if (!add) return static_cast<double>(h);
        return static_cast<double>(on_grid(terrain, h) ? static_cast<float>(quantum * height_code(terrain, h)) : static_cast<float>(static_cast<double>(h) - base));
    }
    // The four quads around a turned quad's centre (global samples) by their share of it; whole ones come over as they are.
    [[nodiscard]] QuadLayers turned(double x, double z) const noexcept {
        const double u = x - x0 - 0.5, v = z - z0 - 0.5, fu = std::floor(u), fv = std::floor(v), fx = u - fu, fz = v - fv;
        const QuadLayers near = layers[quad(within(std::floor(x - x0), 0, width - 2), within(std::floor(z - z0), 0, depth - 2))];
        std::array<QuadLayers, 4> around;
        for (std::size_t i = 0; i < 4; ++i) {
            const double qx = fu + static_cast<double>(i & 1), qz = fv + static_cast<double>(i >> 1);
            around[i] = near;
            if (qx < 0 || qz < 0 || qx > width - 2.0 || qz > depth - 2.0) continue;
            const std::size_t at = quad(static_cast<std::uint32_t>(qx), static_cast<std::uint32_t>(qz));
            if (inside.empty() || inside[at] != 0) around[i] = layers[at];
        }
        if ((fx == 0 && fz == 0) || (around[0] == around[1] && around[0] == around[2] && around[0] == around[3])) return around[0];
        const std::array<double, 4> shares{(1 - fx) * (1 - fz), fx * (1 - fz), (1 - fx) * fz, fx * fz};
        return mix_layers(around, shares);
    }
    [[nodiscard]] std::uint8_t hole(double x, double z) const noexcept { return holes[quad(within(std::floor(x - x0), 0, width - 2), within(std::floor(z - z0), 0, depth - 2))]; }
};

// Between four samples as heightmap_stamp interpolates, in the frame `at` reads.
template <typename At>
float bilinear(double u, double v, std::uint32_t width, std::uint32_t depth, const At& at) {
    u = std::clamp(u, 0.0, static_cast<double>(width - 1)); v = std::clamp(v, 0.0, static_cast<double>(depth - 1));
    const auto x0 = static_cast<std::uint32_t>(u), z0 = static_cast<std::uint32_t>(v);
    const std::uint32_t x1 = std::min(x0 + 1, width - 1), z1 = std::min(z0 + 1, depth - 1);
    const double fx = u - x0, fz = v - z0, a = at(x0, z0), b = at(x0, z1);
    const double lo = a + (at(x1, z0) - a) * fx, hi = b + (at(x1, z1) - b) * fx;
    return static_cast<float>(lo + (hi - lo) * fz);
}

// Where the target's samples lie in the source, and how much of the copy each takes.
class Area {
public:
    Area(const CopySpec& spec, const CopyTransform& t, double spacing) : spec_(spec), t_(t), spacing_(spacing), fade_(static_cast<double>(spec.polygon.falloff_in > 0 ? spec.polygon.falloff_in : spec.falloff)) {
        for (const Point2& p : source_ring(spec)) bounds_.take(t.to_target(p.x, p.z));
        if (spec.polygon.active()) {
            Polygon to;
            to.outline = copied_ring(t, spec.polygon.outline);
            for (const std::vector<Point2>& h : spec.polygon.holes) to.holes.push_back(copied_ring(t, h));
            to.falloff_in = static_cast<float>(fade_);
            to.falloff_out = spec.polygon.falloff_out;
            scan_.init(to, spec.falloff_curve, spacing);
            bounds_.widen(static_cast<double>(spec.polygon.falloff_out) / spacing + 1);
            return;
        }
        width_ = spec.rect.width; depth_ = spec.rect.depth;
        if (t.quarters < 0) return;
        if (t.quarters % 2 != 0) std::swap(width_, depth_);
        // the corner as a stamp's origin: a sum of halves may miss the whole sample it means
        const auto whole = [this](double v) { const double r = std::round(v); if (std::abs(v - r) < kRounding) return r; slack_ = kRounding; return v; };
        corner_ = {whole(t.dst_x - (width_ - 1.0) * 0.5 * t.scale), whole(t.dst_z - (depth_ - 1.0) * 0.5 * t.scale)};
    }
    [[nodiscard]] const Bounds& bounds() const noexcept { return bounds_; }
    void begin_row(double z) { if (spec_.polygon.active()) scan_.begin_row(z); }
    [[nodiscard]] float weight(double x, double z) const noexcept {
        if (spec_.polygon.active()) return scan_.weight(x, z);
        double u = 0, v = 0;
        frame(x, z, u, v);
        const double edge_x = (width_ - 1.0) * t_.scale, edge_z = (depth_ - 1.0) * t_.scale;
        const double slack = t_.quarters < 0 ? kRounding : slack_;
        if (u < -slack || v < -slack || u > edge_x + slack || v > edge_z + slack) return 0;
        if (!(fade_ > 0) || spec_.falloff_curve == Falloff::Constant) return 1;
        const double d = std::clamp(std::min({u, v, edge_x - u, edge_z - v}) * spacing_ / fade_, 0.0, 1.0);
        return static_cast<float>(spec_.falloff_curve == Falloff::Linear ? d : d * d * (3 - 2 * d));
    }
    // The source's height for a target sample; a rectangle turned by quarters goes the stamp's own way, sum by sum.
    [[nodiscard]] float height(const scene::WorldTerrain& terrain, const Source& from, double x, double z) const noexcept { return height(terrain, from, x, z, spec_.blend == StampBlend::Add); }
    [[nodiscard]] float height(const scene::WorldTerrain& terrain, const Source& from, double x, double z, bool add) const noexcept {
        if (spec_.polygon.active() || t_.quarters < 0) {
            const Point2 p = t_.to_source(x, z);
            return bilinear(p.x - from.x0, p.z - from.z0, from.width, from.depth, [&](std::uint32_t sx, std::uint32_t sz) { return from.height(terrain, sx, sz, add); });
        }
        double u = 0, v = 0;
        frame(x, z, u, v);
        return bilinear(u / t_.scale, v / t_.scale, width_, depth_, [&](std::uint32_t rx, std::uint32_t rz) {
            const std::uint32_t last_x = from.width - 1, last_z = from.depth - 1;
            switch (t_.quarters) {
                case 1: return from.height(terrain, rz, last_z - rx, add);
                case 2: return from.height(terrain, last_x - rx, last_z - rz, add);
                case 3: return from.height(terrain, last_x - rz, rx, add);
                default: return from.height(terrain, rx, rz, add);
            }
        });
    }

private:
    // A target place from the rectangle's corner, in target samples along its own sides.
    void frame(double x, double z, double& u, double& v) const noexcept {
        if (t_.quarters >= 0) { u = x - corner_.x; v = z - corner_.z; return; }
        const Point2 p = t_.to_source(x, z);
        u = (p.x - spec_.rect.x) * t_.scale;
        v = (p.z - spec_.rect.z) * t_.scale;
    }
    const CopySpec& spec_;
    const CopyTransform& t_;
    double spacing_ = 1, fade_ = 0, slack_ = 0;
    Bounds bounds_;
    detail::PolygonScan scan_;
    std::uint32_t width_ = 1, depth_ = 1;
    Point2 corner_;
};

bool read_source(const World& w, const CopySpec& spec, const CopyTransform& t, Source& out, std::string& error, const CopyProgress& progress) {
    out.base = w.terrain.base; out.quantum = w.terrain.quantum;
    if (spec.polygon.active()) {
        Bounds b;
        for (const Point2& p : spec.polygon.outline) b.take(p);
        b.widen(static_cast<double>(spec.polygon.falloff_out) / w.spacing / t.scale + 1);
        out.x0 = within(std::floor(b.x0), 0, w.last_x); out.z0 = within(std::floor(b.z0), 0, w.last_z);
        out.width = within(std::ceil(b.x1), 0, w.last_x) - out.x0 + 1; out.depth = within(std::ceil(b.z1), 0, w.last_z) - out.z0 + 1;
    } else {
        out.x0 = spec.rect.x; out.z0 = spec.rect.z; out.width = spec.rect.width; out.depth = spec.rect.depth;
    }
    out.heights.resize(static_cast<std::size_t>(out.width) * out.depth);
    if (out.has_quads()) {
        out.layers.resize(static_cast<std::size_t>(out.width - 1) * (out.depth - 1));
        out.holes.resize(out.layers.size(), 0);
    }
    std::set<std::uint32_t> chunks;
    w.each_chunk(out.x0, out.z0, out.x0 + out.width - 1, out.z0 + out.depth - 1, chunks);
    Borders borders;
    std::uint64_t done = 0;
    const std::uint32_t n = w.terrain.samples, q = w.quads;
    for (const std::uint32_t chunk : chunks) {
        if (progress && !progress("Reads the source", done++, chunks.size())) { error = "cancelled"; return false; }
        const std::uint32_t cx = chunk % w.grid.count_x, cz = chunk / w.grid.count_x;
        std::string directory;
        EditTile tile;
        if (!w.read(cx, cz, directory, tile, error) || !borders.join(w, cx, cz, tile, error)) return false;
        const std::uint32_t x0 = std::max(out.x0, cx * q), z0 = std::max(out.z0, cz * q);
        const std::uint32_t x1 = std::min(out.x0 + out.width - 1, cx * q + q), z1 = std::min(out.z0 + out.depth - 1, cz * q + q);
        for (std::uint32_t z = z0; z <= z1; ++z)
            for (std::uint32_t x = x0; x <= x1; ++x) out.heights[static_cast<std::size_t>(z - out.z0) * out.width + (x - out.x0)] = tile.heights[static_cast<std::size_t>(z - cz * q) * n + (x - cx * q)];
        for (std::uint32_t z = z0; z < z1; ++z)
            for (std::uint32_t x = x0; x < x1; ++x) {
                const std::size_t from = static_cast<std::size_t>(z - cz * q) * q + (x - cx * q), to = out.quad(x - out.x0, z - out.z0);
                out.layers[to] = detail::quad_of(tile, from);
                if (!tile.holes.empty()) out.holes[to] = tile.holes[from];
            }
    }
    if (!spec.polygon.active() || !out.has_quads()) return true;
    Polygon mask = spec.polygon;
    mask.falloff_in = 0;
    mask.falloff_out = static_cast<float>(static_cast<double>(spec.polygon.falloff_out) / t.scale);
    detail::PolygonScan scan;
    scan.init(mask, Falloff::Constant, w.spacing);
    out.inside.resize(out.layers.size(), 0);
    for (std::uint32_t z = 0; z + 1 < out.depth; ++z) {
        scan.begin_row(out.z0 + z + 0.5);
        for (std::uint32_t x = 0; x + 1 < out.width; ++x) out.inside[out.quad(x, z)] = scan.weight(out.x0 + x + 0.5, out.z0 + z + 0.5) > 0 ? 1 : 0;
    }
    return true;
}

// The mean of the target's ground over the copy's, each sample's step along the outer edge.
bool fit_offset(const World& w, const CopySpec& spec, const CopyTransform& t, const Source& from, double& out, std::string& error, const CopyProgress& progress) {
    std::map<std::uint32_t, std::vector<float>> tiles;
    const std::vector<Point2> ring = source_ring(spec);
    double sum = 0;
    std::uint64_t count = 0;
    for (std::size_t i = 0; i < ring.size(); ++i) {
        const Point2& a = ring[i], &b = ring[(i + 1) % ring.size()];
        const double steps = std::max(1.0, std::ceil(core::detmath::hypot(b.x - a.x, b.z - a.z) * t.scale));
        for (double k = 0; k < steps; ++k) {
            const Point2 p{a.x + (b.x - a.x) * k / steps, a.z + (b.z - a.z) * k / steps}, to = t.to_target(p.x, p.z);
            std::uint32_t chunk = 0;
            if (!w.chunk_of(to, chunk)) continue;
            const std::uint32_t cx = chunk % w.grid.count_x, cz = chunk / w.grid.count_x;
            auto it = tiles.find(chunk);
            if (it == tiles.end()) {
                if (progress && !progress("Fits the edge", i, ring.size())) { error = "cancelled"; return false; }
                std::string directory;
                EditTile tile;
                if (!w.read(cx, cz, directory, tile, error)) return false;
                it = tiles.emplace(chunk, std::move(tile.heights)).first;
            }
            sum += static_cast<double>(ground_at(it->second, w.terrain.samples, w.terrain.samples, to.x - static_cast<double>(cx) * w.quads, to.z - static_cast<double>(cz) * w.quads)) -
                   static_cast<double>(ground_at(from.heights, from.width, from.depth, p.x - from.x0, p.z - from.z0));
            ++count;
        }
    }
    if (count == 0) { error = "fit_edge: the copy's edge lies beyond the world"; return false; }
    out = sum / static_cast<double>(count);
    return true;
}
}  // namespace

Point2 CopyTransform::to_target(double x, double z) const noexcept {
    const double dx = x - src_x, dz = z - src_z;
    return {dst_x + scale * (cosine * dx - sine * dz), dst_z + scale * (sine * dx + cosine * dz)};
}

Point2 CopyTransform::to_source(double x, double z) const noexcept {
    const double dx = x - dst_x, dz = z - dst_z;
    return {src_x + (cosine * dx + sine * dz) / scale, src_z + (cosine * dz - sine * dx) / scale};
}

std::vector<Point2> copied_ring(const CopyTransform& t, std::span<const Point2> ring) {
    std::vector<Point2> out;
    out.reserve(ring.size());
    for (const Point2& p : ring) out.push_back(t.to_target(p.x, p.z));
    return out;
}

Point2 copy_target_on_samples(const CopyTransform& t) noexcept {
    if (t.quarters < 0 || t.scale != 1) return {t.dst_x, t.dst_z};
    // where the source's sample (0, 0) lands is a whole sample
    const Point2 zero = t.to_target(0, 0);
    return {t.dst_x + (std::round(zero.x) - zero.x), t.dst_z + (std::round(zero.z) - zero.z)};
}

bool in_copy_source(const CopySpec& spec, double x, double z) noexcept {
    if (!spec.polygon.active()) {
        const Region& r = spec.rect;
        return x >= r.x && z >= r.z && x <= r.x + (r.width - 1.0) && z <= r.z + (r.depth - 1.0);
    }
    Polygon mask = spec.polygon;
    mask.falloff_in = mask.falloff_out = 0;
    detail::PolygonScan scan;
    scan.init(mask, Falloff::Constant, 1);
    scan.begin_row(z);
    return scan.weight(x, z) > 0;
}

bool check_copy(const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, const CopySpec& spec, CopyTransform& t, std::string& error) {
    t = {};
    error.clear();
    if (!terrain.set) { error = "the world has no terrain block"; return false; }
    if (!terrain.valid(error) || !grid.valid(error)) return false;
    const float spacing = static_cast<float>(grid.cell) / static_cast<float>(terrain.samples - 1);
    if (!std::isfinite(spacing) || spacing <= 0) { error = "terrain sample spacing must be positive finite metres"; return false; }
    if (!(std::abs(spec.target_x) <= kFarthest) || !(std::abs(spec.target_z) <= kFarthest)) { error = "the target must be global samples within 2^30"; return false; }
    if (!(std::abs(spec.angle) <= 1e9)) { error = "angle must be finite degrees"; return false; }
    if (!(spec.scale >= 0.01) || !(spec.scale <= 100)) { error = "scale must be 0.01 to 100"; return false; }
    if (!(std::abs(spec.height_offset) <= 1e9f)) { error = "height_offset must be finite metres"; return false; }
    if (spec.fit_edge && spec.height_offset != 0) { error = "pass height_offset or fit_edge, not both"; return false; }
    if (spec.fit_edge && spec.blend == StampBlend::Add) { error = "fit_edge finds a height to stand on: blend add stands on the ground already"; return false; }
    if (!(spec.falloff >= 0) || !(spec.falloff <= 1e9f)) { error = "falloff must be zero or more metres"; return false; }
    if (spec.falloff_curve > Falloff::Smooth || spec.blend > StampBlend::Max) { error = "unknown falloff curve or blend"; return false; }
    if (!(spec.strength >= 0) || !(spec.strength <= 1)) { error = "strength must be 0 to 1"; return false; }
    Bounds b;
    if (spec.polygon.active()) {
        if (!check_polygon(spec.polygon, error)) return false;
        if (spec.falloff > 0 && spec.polygon.falloff_in > 0) { error = "pass falloff or the region's falloff_in, not both"; return false; }
    } else if (!check_region(terrain, grid, spec.rect, error)) return false;
    for (const Point2& p : source_ring(spec)) b.take(p);
    const double last_x = static_cast<double>(grid.count_x) * (terrain.samples - 1), last_z = static_cast<double>(grid.count_z) * (terrain.samples - 1);
    if (b.x0 < 0 || b.z0 < 0 || b.x1 > last_x || b.z1 > last_z) { error = "the source must lie in the world's samples"; return false; }
    t.src_x = (b.x0 + b.x1) * 0.5; t.src_z = (b.z0 + b.z1) * 0.5;
    t.dst_x = spec.target_x; t.dst_z = spec.target_z;
    t.scale = spec.scale;
    double turn = core::detmath::fmod(spec.angle, 360.0);
    if (turn < 0) turn += 360;
    static constexpr std::array<std::array<double, 2>, 4> kQuarters{{{1, 0}, {0, 1}, {-1, 0}, {0, -1}}};
    for (std::size_t i = 0; i < kQuarters.size(); ++i)
        if (turn == static_cast<double>(i) * 90 || (i == 0 && turn == 360)) { t.quarters = static_cast<int>(i); t.cosine = kQuarters[i][0]; t.sine = kQuarters[i][1]; return true; }
    t.quarters = -1;
    core::detmath::sincos(turn * (3.14159265358979323846 / 180.0), t.sine, t.cosine);
    return true;
}

bool prepare_copy(std::string_view world_directory, const scene::WorldTerrain& terrain, const scene::WorldGrid& grid, const CopySpec& spec, CopyResult& out,
                  std::string& error, const platform::ResolvedRoot* root, std::span<CopyPoint> points, const CopyProgress& progress) {
    JAGE_PROFILE_ZONE("terrain.copy", "terrain");
    out = {};
    CopyResult result;
    if (!check_copy(terrain, grid, spec, result.transform, error)) return false;
    const CopyTransform& t = result.transform;
    World w{terrain, grid, root};
    if (!platform::checked_child(root, world_directory, "chunks", w.chunks, error)) return false;
    const std::uint32_t n = terrain.samples, q = w.quads = n - 1;
    w.last_x = grid.count_x * q; w.last_z = grid.count_z * q;
    w.spacing = static_cast<double>(static_cast<float>(grid.cell) / static_cast<float>(q));
    Source from;
    if (!read_source(w, spec, t, from, error, progress)) return false;
    result.height_offset = static_cast<double>(spec.height_offset);
    if (spec.fit_edge && !fit_offset(w, spec, t, from, result.height_offset, error, progress)) return false;

    std::map<std::uint32_t, std::vector<std::size_t>> standing;  // the points by the chunk they land in
    for (std::size_t i = 0; i < points.size(); ++i) {
        CopyPoint& p = points[i];
        const double x = p.x - from.x0, z = p.z - from.z0;
        p.had_ground = x >= 0 && z >= 0 && x < from.width && z < from.depth && (!from.has_quads() || from.hole(p.x, p.z) == 0);
        if (p.had_ground) p.before = ground_at(from.heights, from.width, from.depth, x, z);
        std::uint32_t chunk = 0;
        p.has_ground = w.chunk_of(t.to_target(p.x, p.z), chunk);
        if (p.has_ground) standing[chunk].push_back(i);
    }

    Area area(spec, t, w.spacing);
    const Bounds& to = area.bounds();
    const bool quads = (spec.paint || spec.holes) && from.has_quads(), ground = spec.heights || spec.paint || spec.holes;
    const bool reaches = to.x1 >= 0 && to.z1 >= 0 && to.x0 <= w.last_x && to.z0 <= w.last_z;
    std::set<std::uint32_t> chunks;
    const std::uint32_t tx0 = within(std::floor(to.x0), 0, w.last_x), tz0 = within(std::floor(to.z0), 0, w.last_z), tx1 = within(std::ceil(to.x1), 0, w.last_x), tz1 = within(std::ceil(to.z1), 0, w.last_z);
    if (ground && reaches) w.each_chunk(tx0, tz0, tx1, tz1, chunks);
    for (const auto& [chunk, at] : standing) chunks.insert(chunk);

    StrokeEdit& edit = result.edit;
    edit.samples = n;
    Borders borders;
    bool touched = false;
    std::uint64_t done = 0;
    std::vector<float> sample_weight(static_cast<std::size_t>(n) * n), quad_share(static_cast<std::size_t>(q) * q);
    for (const std::uint32_t chunk : chunks) {
        if (progress && !progress("Computes the target", done++, chunks.size())) { error = "cancelled"; return false; }
        const std::uint32_t cx = chunk % grid.count_x, cz = chunk / grid.count_x, ox = cx * q, oz = cz * q;
        std::fill(sample_weight.begin(), sample_weight.end(), 0.0f);
        std::fill(quad_share.begin(), quad_share.end(), 0.0f);
        bool covered = false;
        const auto cover = [&](std::vector<float>& weights, std::uint32_t side, double middle) {
            for (std::uint32_t z = 0; z < side; ++z) {
                if (oz + z + 1 < tz0 || oz + z > tz1) continue;
                area.begin_row(oz + z + middle);
                for (std::uint32_t x = 0; x < side; ++x) {
                    if (ox + x + 1 < tx0 || ox + x > tx1) continue;
                    const float v = area.weight(ox + x + middle, oz + z + middle);
                    weights[static_cast<std::size_t>(z) * side + x] = v;
                    covered = covered || v > 0;
                }
            }
        };
        if (spec.heights && reaches) cover(sample_weight, n, 0);
        if (quads && reaches) cover(quad_share, q, 0.5);
        touched = touched || covered;
        const auto here = standing.find(chunk);
        if (!covered && here == standing.end()) continue;  // the bounds of a turned area hold chunks it misses

        std::string directory;
        EditTile tile;
        if (!w.read(cx, cz, directory, tile, error) || !borders.join(w, cx, cz, tile, error)) return false;
        Sculpt sculpt = tile.sculpt;
        SampleRect region;
        bool dirty = false;
        for (std::uint32_t z = 0; spec.heights && z < n; ++z)
            for (std::uint32_t x = 0; x < n; ++x) {
                const std::size_t i = static_cast<std::size_t>(z) * n + x;
                if (!(sample_weight[i] > 0)) continue;
                float height = area.height(terrain, from, ox + x, oz + z);
                if (result.height_offset != 0) height = static_cast<float>(static_cast<double>(height) + result.height_offset);
                const float before = tile.sculpt.at(x, z);
                float after = stamp_delta(tile.base[i], before, height, spec.blend, sample_weight[i] * spec.strength);
                if (after == 0) after = 0;  // no negative zero
                if (same_bits(after, before)) continue;
                if (!detail::sculpt_fits(terrain, tile.base[i], after)) {
                    error = "the copy makes a height outside the world range at global sample (" + std::to_string(ox + x) + ", " + std::to_string(oz + z) + ")";
                    return false;
                }
                sculpt.set(x, z, after);
                detail::include(region, x, z, !dirty);
                dirty = true;
                if ((x > 0 || cx == 0) && (z > 0 || cz == 0)) { ++result.heights; ++edit.changed; }  // a shared sample counts once
            }
        std::vector<std::uint8_t> paint = tile.paint, holes = tile.holes;
        std::vector<std::uint16_t> blend = tile.blend;
        if (quads) {
            paint.resize(quad_share.size(), 0); holes.resize(quad_share.size(), 0); blend.resize(quad_share.size(), 0);
            for (std::uint32_t z = 0; z < q; ++z)
                for (std::uint32_t x = 0; x < q; ++x) {
                    const std::size_t i = static_cast<std::size_t>(z) * q + x;
                    const double share = static_cast<double>(quad_share[i] * spec.strength);
                    if (!(share > 0)) continue;
                    const Point2 p = t.to_source(ox + x + 0.5, oz + z + 0.5);
                    if (spec.paint) {
                        QuadLayers laid = from.turned(p.x, p.z);
                        if (share < 1) laid = mix_layers(std::array{detail::quad_of(tile, i), laid}, std::array{1 - share, share});
                        paint[i] = laid.first;
                        blend[i] = laid.blend;
                    }
                    if (spec.holes && share >= 0.5) holes[i] = from.hole(p.x, p.z);
                }
        }
        if (here != standing.end()) {
            std::vector<float> stands = tile.base;
            for (std::uint32_t z = 0; z < n; ++z) for (std::uint32_t x = 0; x < n; ++x) if (const float d = sculpt.at(x, z); d != 0) stands[static_cast<std::size_t>(z) * n + x] += d;
            for (const std::size_t i : here->second) {
                const Point2 p = t.to_target(points[i].x, points[i].z);
                const double x = p.x - ox, z = p.z - oz;
                points[i].has_ground = holes.empty() || holes[static_cast<std::size_t>(within(z, 0, q - 1)) * q + within(x, 0, q - 1)] == 0;
                if (!points[i].has_ground) continue;
                points[i].after = ground_at(stands, n, n, x, z);
                float alone = points[i].before;
                if (spec.heights) {
                    const std::uint32_t qx = within(x, 0, q - 1), qz = within(z, 0, q - 1);
                    std::array<float, 4> corners{};
                    for (std::uint32_t c = 0; c < 4; ++c) corners[c] = static_cast<float>(static_cast<double>(area.height(terrain, from, ox + qx + (c & 1), oz + qz + (c >> 1), false)) + result.height_offset);
                    alone = ground_at(corners, 2, 2, x - qx, z - qz);
                }
                points[i].change = points[i].after - alone;
            }
        }
        if (dirty) detail::sculpt_diff(directory, region, tile.sculpt, sculpt, edit);
        std::uint64_t was = edit.changed;
        if (quads && spec.paint) detail::paint_diff(directory, q, tile, paint, blend, edit);
        result.paint += edit.changed - was;
        was = edit.changed;
        if (quads && spec.holes) detail::quad_diff(directory, EditLayer::Holes, q, tile.holes, holes, edit);
        result.holes += edit.changed - was;
    }
    if (ground && !touched) { error = "the copy's target lies beyond the world"; return false; }
    out = std::move(result);
    return true;
}

}  // namespace jage::terrain
