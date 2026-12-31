// The shapes of dry volumes as byte grids (manual 37, "Dry volumes"): masks as they are, closed meshes as distance grids, and masks
// made from ground below the sea.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <string>
#include <utility>

#include "jage/core/saturate.hpp"
#include "jage/water/dry.hpp"

namespace jage::water {
namespace {
using schema::Vec3;
struct D3 { double x = 0, y = 0, z = 0; };
D3 d3(Vec3 v) { return {static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; }
D3 sub(D3 a, D3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
D3 add(D3 a, D3 b, double s) { return {a.x + b.x * s, a.y + b.y * s, a.z + b.z * s}; }
double dot(D3 a, D3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// the squared distance from a point to a triangle, by the region its projection falls in
double distance2(D3 p, D3 a, D3 b, D3 c) {
    const D3 ab = sub(b, a), ac = sub(c, a), ap = sub(p, a);
    const auto to = [&](D3 q) { const D3 d = sub(p, q); return dot(d, d); };
    const double d1 = dot(ab, ap), d2 = dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) return to(a);
    const D3 bp = sub(p, b);
    const double d3v = dot(ab, bp), d4 = dot(ac, bp);
    if (d3v >= 0 && d4 <= d3v) return to(b);
    const double vc = d1 * d4 - d3v * d2;
    if (vc <= 0 && d1 >= 0 && d3v <= 0) return to(add(a, ab, d1 - d3v > 0 ? d1 / (d1 - d3v) : 0));
    const D3 cp = sub(p, c);
    const double d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) return to(c);
    const double vb = d5 * d2 - d1 * d6;
    if (vb <= 0 && d2 >= 0 && d6 <= 0) return to(add(a, ac, d2 - d6 > 0 ? d2 / (d2 - d6) : 0));
    const double va = d3v * d6 - d5 * d4;
    if (va <= 0 && d4 - d3v >= 0 && d5 - d6 >= 0) {
        const double s = d4 - d3v + (d5 - d6);
        return to(add(b, sub(c, b), s > 0 ? (d4 - d3v) / s : 0));
    }
    const double sum = va + vb + vc;
    if (!(sum > 0)) return std::min({to(a), to(b), to(c)});
    return to(add(add(a, ab, vb / sum), ac, vc / sum));
}

// which side of the edge from `a` to `b` a point of the xz plane lies on; both triangles of an edge get opposite answers of one value
double side_of(D3 a, D3 b, double x, double z, bool& on_or_left) {
    const bool swap = b.x < a.x || (b.x == a.x && b.z < a.z);
    const D3& p = swap ? b : a;
    const D3& q = swap ? a : b;
    const double e = (q.x - p.x) * (z - p.z) - (q.z - p.z) * (x - p.x);
    const bool left = e >= 0;
    on_or_left = swap ? !left : left;
    return swap ? -e : e;
}

std::uint8_t level_byte(double v) { return core::saturate_cast<std::uint8_t>(std::clamp(std::floor(127.5 + v * 127.5 + 0.5), 0.0, 255.0)); }

// squared distances along one line to the nearest marked cell (Felzenszwalb and Huttenlocher's lower envelope of parabolas)
void envelope(const double* f, std::size_t n, double* out, std::vector<std::size_t>& v, std::vector<double>& z) {
    constexpr double kInf = std::numeric_limits<double>::infinity();
    v.assign(n, 0);
    z.assign(n + 1, 0);
    std::size_t k = 0;
    bool any = false;
    for (std::size_t q = 0; q < n; ++q) {
        if (f[q] == kInf) continue;
        if (!any) { v[0] = q; z[0] = -kInf; z[1] = kInf; any = true; continue; }
        const double dq = static_cast<double>(q);
        double s = 0;
        for (;;) {
            const double dv = static_cast<double>(v[k]);
            s = ((f[q] + dq * dq) - (f[v[k]] + dv * dv)) / (2 * dq - 2 * dv);
            if (s > z[k] || k == 0) break;
            --k;
        }
        if (s <= z[k]) { v[0] = q; z[0] = -kInf; z[1] = kInf; k = 0; continue; }
        ++k;
        v[k] = q;
        z[k] = s;
        z[k + 1] = kInf;
    }
    if (!any) { std::fill(out, out + n, kInf); return; }
    k = 0;
    for (std::size_t q = 0; q < n; ++q) {
        const double dq = static_cast<double>(q);
        while (z[k + 1] < dq) ++k;
        const double d = dq - static_cast<double>(v[k]);
        out[q] = d * d + f[v[k]];
    }
}

// metres from every cell to the nearest marked one, infinite without one
std::vector<double> distances(const std::vector<std::uint8_t>& marked, std::uint32_t w, std::uint32_t h, double spacing) {
    constexpr double kInf = std::numeric_limits<double>::infinity();
    std::vector<double> d(marked.size());
    for (std::size_t i = 0; i < marked.size(); ++i) d[i] = marked[i] != 0 ? 0.0 : kInf;
    std::vector<double> line(std::max(w, h)), made(std::max(w, h)), z;
    std::vector<std::size_t> v;
    for (std::uint32_t x = 0; x < w; ++x) {
        for (std::uint32_t y = 0; y < h; ++y) line[y] = d[std::size_t{y} * w + x];
        envelope(line.data(), h, made.data(), v, z);
        for (std::uint32_t y = 0; y < h; ++y) d[std::size_t{y} * w + x] = made[y];
    }
    for (std::uint32_t y = 0; y < h; ++y) {
        envelope(&d[std::size_t{y} * w], w, made.data(), v, z);
        for (std::uint32_t x = 0; x < w; ++x) d[std::size_t{y} * w + x] = std::sqrt(made[x]) * spacing;
    }
    return d;
}

constexpr std::uint32_t kMaxGroundSide = 16385;

// the hollows of a grid: each cell's label (0 none), and per label what a basin needs
struct Hollow { std::uint32_t x0 = 0, z0 = 0, x1 = 0, z1 = 0; std::uint64_t cells = 0; float low = 0; bool edge = false, kept = false; };
bool label_hollows(const GroundGrid& g, const BasinOptions& o, std::vector<std::uint32_t>& label, std::vector<Hollow>& hollows, std::string& error) {
    if (g.width < 3 || g.depth < 3 || g.width > kMaxGroundSide || g.depth > kMaxGroundSide || g.heights.size() != std::size_t{g.width} * g.depth) {
        error = "the ground is a grid of 3 to " + std::to_string(kMaxGroundSide) + " heights a side";
        return false;
    }
    if (!(g.spacing > 0) || !std::isfinite(g.spacing) || !std::isfinite(g.x) || !std::isfinite(g.z) || !std::isfinite(o.level) || !(o.grow >= 0) || o.grow > 1000 || !(o.min_area >= 0)) {
        error = "spacing, level, grow (0 to 1000 m) and min_area are finite numbers";
        return false;
    }
    const std::uint32_t w = g.width, d = g.depth;
    label.assign(g.heights.size(), 0);
    hollows.assign(1, {});
    std::vector<std::size_t> open;
    const auto below = [&](std::size_t i) { return static_cast<double>(g.heights[i]) < o.level; };
    for (std::size_t s = 0; s < label.size(); ++s) {
        if (label[s] != 0 || !below(s)) continue;
        const auto id = static_cast<std::uint32_t>(hollows.size());
        Hollow h;
        h.x0 = h.x1 = static_cast<std::uint32_t>(s % w);
        h.z0 = h.z1 = static_cast<std::uint32_t>(s / w);
        h.low = g.heights[s];
        label[s] = id;
        open.assign(1, s);
        while (!open.empty()) {
            const std::size_t i = open.back();
            open.pop_back();
            const auto x = static_cast<std::uint32_t>(i % w), z = static_cast<std::uint32_t>(i / w);
            ++h.cells;
            h.low = std::min(h.low, g.heights[i]);
            h.x0 = std::min(h.x0, x); h.x1 = std::max(h.x1, x); h.z0 = std::min(h.z0, z); h.z1 = std::max(h.z1, z);
            h.edge = h.edge || x == 0 || z == 0 || x + 1 == w || z + 1 == d;
            for (std::uint32_t nz = z > 0 ? z - 1 : 0; nz <= std::min(z + 1, d - 1); ++nz)
                for (std::uint32_t nx = x > 0 ? x - 1 : 0; nx <= std::min(x + 1, w - 1); ++nx) {
                    const std::size_t n = std::size_t{nz} * w + nx;
                    if (label[n] != 0 || !below(n)) continue;
                    label[n] = id;
                    open.push_back(n);
                }
        }
        h.kept = (o.open || !h.edge) && static_cast<double>(h.cells) * g.spacing * g.spacing >= o.min_area;
        hollows.push_back(h);
    }
    return true;
}

// the mask of the hollows `mine` picks over a rectangle of the grid: into the ground by `grow` metres and at most half way to other
// ground below the level, as the signed distance to that border
template <class Mine> void basin_mask(const GroundGrid& g, const BasinOptions& o, const std::vector<std::uint32_t>& label, std::uint32_t x0, std::uint32_t z0, std::uint32_t x1, std::uint32_t z1, Mine mine, Basin& out) {
    const auto margin = core::saturate_cast<std::uint32_t>(std::ceil(o.grow / g.spacing)) + 2;
    const std::uint32_t mx0 = x0 > margin ? x0 - margin : 0, mz0 = z0 > margin ? z0 - margin : 0;
    const std::uint32_t mx1 = std::min(x1 + margin, g.width - 1), mz1 = std::min(z1 + margin, g.depth - 1);
    // other ground below the level counts from twice as far, so a border half way to it is found
    const std::uint32_t rx0 = mx0 > margin ? mx0 - margin : 0, rz0 = mz0 > margin ? mz0 - margin : 0;
    const std::uint32_t rx1 = std::min(mx1 + margin, g.width - 1), rz1 = std::min(mz1 + margin, g.depth - 1);
    const std::uint32_t w = rx1 - rx0 + 1, d = rz1 - rz0 + 1;
    std::vector<std::uint8_t> own(std::size_t{w} * d, 0), other(own.size(), 0);
    for (std::uint32_t z = 0; z < d; ++z)
        for (std::uint32_t x = 0; x < w; ++x) {
            const std::uint32_t l = label[std::size_t{z + rz0} * g.width + x + rx0];
            if (l == 0) continue;
            (mine(l) ? own : other)[std::size_t{z} * w + x] = 1;
        }
    const std::vector<double> to_own = distances(own, w, d, g.spacing), to_other = distances(other, w, d, g.spacing), into = [&] {
        std::vector<std::uint8_t> outside(own.size());
        for (std::size_t i = 0; i < own.size(); ++i) outside[i] = own[i] == 0 ? 1 : 0;
        return distances(outside, w, d, g.spacing);
    }();
    out.width = mx1 - mx0 + 1;
    out.height = mz1 - mz0 + 1;
    out.mask.resize(std::size_t{out.width} * out.height);
    const double band = 3 * g.spacing;
    for (std::uint32_t z = 0; z < out.height; ++z)
        for (std::uint32_t x = 0; x < out.width; ++x) {
            const std::size_t i = std::size_t{z + mz0 - rz0} * w + (x + mx0 - rx0);
            const double near = own[i] != 0 ? -into[i] : to_own[i];
            const double s = std::min(o.grow - near, (to_other[i] - near) * 0.5);
            out.mask[std::size_t{z} * out.width + x] = level_byte(std::clamp(s / band, -1.0, 1.0));
        }
    out.min_x = g.x + (static_cast<double>(mx0) - 0.5) * g.spacing;
    out.min_z = g.z + (static_cast<double>(mz0) - 0.5) * g.spacing;
    out.max_x = g.x + (static_cast<double>(mx1) + 0.5) * g.spacing;
    out.max_z = g.z + (static_cast<double>(mz1) + 0.5) * g.spacing;
}

void set_range(const BasinOptions& o, float low, std::uint64_t cells, double spacing, Basin& b) {
    b.bottom = low - 1.0f;
    b.top = static_cast<float>(o.level + 1.0);
    b.area = static_cast<double>(cells) * spacing * spacing;
    b.depth = o.level - static_cast<double>(low);
}
}  // namespace

bool make_mask_field(std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> coverage, DryField& out, std::string& error) {
    if (width == 0 || height == 0 || width > kMaxMaskSide || height > kMaxMaskSide) { error = std::to_string(width) + " x " + std::to_string(height) + " texels: 1 to " + std::to_string(kMaxMaskSide) + " a side"; return false; }
    if (coverage.size() != std::size_t{width} * height) { error = std::to_string(coverage.size()) + " bytes where width x height is " + std::to_string(std::size_t{width} * height); return false; }
    out = {};
    out.nx = width;
    out.nz = height;
    out.cells = std::move(coverage);
    return true;
}

bool make_mesh_field(std::span<const Vec3> positions, std::span<const std::uint32_t> indices, DryField& out, std::string& error) {
    if (indices.size() < 12 || indices.size() % 3 != 0) { error = "a closed mesh has four triangles or more"; return false; }
    D3 lo{1e300, 1e300, 1e300}, hi{-1e300, -1e300, -1e300};
    for (const std::uint32_t i : indices) {
        if (i >= positions.size()) { error = "an index past the vertices"; return false; }
        const D3 p = d3(positions[i]);
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) { error = "a vertex is not finite"; return false; }
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    const double ext[3] = {hi.x - lo.x, hi.y - lo.y, hi.z - lo.z};
    const double longest = std::max({ext[0], ext[1], ext[2]});
    if (!(std::min({ext[0], ext[1], ext[2]}) > longest * 1e-6)) { error = "the mesh has no volume"; return false; }
    // cells of one size, two beyond the mesh on every side
    double h = longest / static_cast<double>(kMeshFieldSide);
    std::uint32_t n[3] = {};
    for (;;) {
        for (int k = 0; k < 3; ++k) n[k] = core::saturate_cast<std::uint32_t>(std::ceil(ext[k] / h)) + 5;
        if (std::uint64_t{n[0]} * n[1] * n[2] <= kMeshFieldCells) break;
        h *= 1.03125;
    }
    const D3 at{lo.x - 2 * h, lo.y - 2 * h, lo.z - 2 * h};
    const std::size_t nx = n[0], ny = n[1], nz = n[2];
    const double band = 2 * h;
    std::vector<double> near(nx * ny * nz, band * band);
    // per column of the grid the heights at which the surface crosses it, up or down
    struct Crossing { double y = 0; int turn = 0; };
    std::vector<std::vector<Crossing>> columns(nx * nz);
    const auto cell = [&](double v, double from, std::size_t count) { return core::saturate_cast<std::size_t>(std::clamp(v < from ? 0.0 : (v - from) / h, 0.0, static_cast<double>(count - 1))); };
    // the columns stand beside the nodes by a fraction no edge of a modelled mesh shares
    const double shift_x = h * 0.000731, shift_z = h * 0.000417;
    for (std::size_t t = 0; t + 2 < indices.size(); t += 3) {
        const D3 a = d3(positions[indices[t]]), b = d3(positions[indices[t + 1]]), c = d3(positions[indices[t + 2]]);
        const D3 tl{std::min({a.x, b.x, c.x}), std::min({a.y, b.y, c.y}), std::min({a.z, b.z, c.z})}, th{std::max({a.x, b.x, c.x}), std::max({a.y, b.y, c.y}), std::max({a.z, b.z, c.z})};
        const D3 ab = sub(b, a), ac = sub(c, a);
        const D3 normal{ab.y * ac.z - ab.z * ac.y, ab.z * ac.x - ab.x * ac.z, ab.x * ac.y - ab.y * ac.x};
        const double reach = dot(normal, normal) * band * band;
        for (std::size_t z = cell(tl.z - band, at.z, nz); z <= std::min(cell(th.z + band, at.z, nz) + 1, nz - 1); ++z)
            for (std::size_t y = cell(tl.y - band, at.y, ny); y <= std::min(cell(th.y + band, at.y, ny) + 1, ny - 1); ++y)
                for (std::size_t x = cell(tl.x - band, at.x, nx); x <= std::min(cell(th.x + band, at.x, nx) + 1, nx - 1); ++x) {
                    const D3 p{at.x + static_cast<double>(x) * h, at.y + static_cast<double>(y) * h, at.z + static_cast<double>(z) * h};
                    const double off = dot(normal, sub(p, a));
                    if (off * off > reach) continue;
                    double& d = near[x + nx * (y + ny * z)];
                    d = std::min(d, distance2(p, a, b, c));
                }
        const double area = (b.x - a.x) * (c.z - a.z) - (b.z - a.z) * (c.x - a.x);
        if (area == 0) continue;
        for (std::size_t z = cell(tl.z, at.z, nz); z <= std::min(cell(th.z, at.z, nz) + 1, nz - 1); ++z)
            for (std::size_t x = cell(tl.x, at.x, nx); x <= std::min(cell(th.x, at.x, nx) + 1, nx - 1); ++x) {
                const double px = at.x + static_cast<double>(x) * h + shift_x, pz = at.z + static_cast<double>(z) * h + shift_z;
                bool l0 = false, l1 = false, l2 = false;
                const double w0 = side_of(b, c, px, pz, l0), w1 = side_of(c, a, px, pz, l1), w2 = side_of(a, b, px, pz, l2);
                if (l0 != l1 || l1 != l2) continue;
                const double sum = w0 + w1 + w2;
                if (sum == 0) continue;
                columns[x + nx * z].push_back({(w0 * a.y + w1 * b.y + w2 * c.y) / sum, area > 0 ? 1 : -1});
            }
    }
    out = {};
    out.nx = n[0];
    out.ny = n[1];
    out.nz = n[2];
    out.lo = {static_cast<float>(at.x), static_cast<float>(at.y), static_cast<float>(at.z)};
    out.hi = {static_cast<float>(at.x + static_cast<double>(n[0] - 1) * h), static_cast<float>(at.y + static_cast<double>(n[1] - 1) * h), static_cast<float>(at.z + static_cast<double>(n[2] - 1) * h)};
    out.cells.resize(nx * ny * nz);
    std::size_t crossed = 0, holes = 0, inside = 0;
    for (std::size_t z = 0; z < nz; ++z)
        for (std::size_t x = 0; x < nx; ++x) {
            std::vector<Crossing>& col = columns[x + nx * z];
            std::sort(col.begin(), col.end(), [](const Crossing& a, const Crossing& b) { return a.y != b.y ? a.y < b.y : a.turn < b.turn; });
            int turns = 0;
            for (const Crossing& k : col) turns += k.turn;
            crossed += col.empty() ? 0 : 1;
            holes += turns != 0 ? 1 : 0;
            std::size_t next = 0;
            turns = 0;
            for (std::size_t y = 0; y < ny; ++y) {
                const double py = at.y + static_cast<double>(y) * h;
                while (next < col.size() && col[next].y <= py) turns += col[next++].turn;
                const std::size_t i = x + nx * (y + ny * z);
                const double d = std::sqrt(near[i]) / band;
                inside += turns != 0 ? 1 : 0;
                // a share of a cell outwards, as kDryJoin widens a box: more than the bytes round
                out.cells[i] = level_byte((turns != 0 ? d : -d) + 0.015);
            }
        }
    if (holes > 0) { error = "the mesh is not closed: " + std::to_string(holes) + " of " + std::to_string(crossed) + " vertical lines through it leave it open"; out = {}; return false; }
    if (inside == 0) { error = "the mesh encloses no volume"; out = {}; return false; }
    return true;
}

bool find_basins(const GroundGrid& ground, const BasinOptions& options, std::vector<Basin>& out, std::string& error) {
    out.clear();
    std::vector<std::uint32_t> label;
    std::vector<Hollow> hollows;
    if (!label_hollows(ground, options, label, hollows, error)) return false;
    for (std::uint32_t id = 1; id < hollows.size(); ++id) {
        const Hollow& h = hollows[id];
        if (!h.kept) continue;
        Basin b;
        // a kept neighbour's border may cross this one's: both are dry
        basin_mask(ground, options, label, h.x0, h.z0, h.x1, h.z1, [&](std::uint32_t l) { return l == id || hollows[l].kept; }, b);
        if (b.width > kMaxMaskSide || b.height > kMaxMaskSide) { error = "a basin of " + std::to_string(b.width) + " x " + std::to_string(b.height) + " cells is past a mask's " + std::to_string(kMaxMaskSide) + " a side"; return false; }
        set_range(options, h.low, h.cells, ground.spacing, b);
        out.push_back(std::move(b));
    }
    std::stable_sort(out.begin(), out.end(), [](const Basin& a, const Basin& b) { return a.area > b.area; });
    return true;
}

bool merge_basins(const GroundGrid& ground, const BasinOptions& options, Basin& out, std::string& error) {
    out = {};
    std::vector<std::uint32_t> label;
    std::vector<Hollow> hollows;
    if (!label_hollows(ground, options, label, hollows, error)) return false;
    if (ground.width > kMaxMaskSide || ground.depth > kMaxMaskSide) { error = "a mask is at most " + std::to_string(kMaxMaskSide) + " texels a side: a smaller box, or a volume a basin"; return false; }
    std::uint64_t cells = 0;
    float low = 0;
    for (const Hollow& h : hollows) {
        if (!h.kept) continue;
        low = cells == 0 ? h.low : std::min(low, h.low);
        cells += h.cells;
    }
    if (cells == 0) { error = "no ground below the level enclosed by higher ground"; return false; }
    basin_mask(ground, options, label, 0, 0, ground.width - 1, ground.depth - 1, [&](std::uint32_t l) { return hollows[l].kept; }, out);
    set_range(options, low, cells, ground.spacing, out);
    return true;
}

}  // namespace jage::water
