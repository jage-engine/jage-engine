#include "jage/spline/terrain.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

#include "jage/core/profiler.hpp"

namespace jage::spline {
namespace {

// The composed f32 grid of the whole world in global samples.
bool world_bounds(const scene::WorldTerrain& block, const scene::WorldGrid& grid, HeightGrid& bounds, std::string& error) {
    if (!terrain::check_region(block, grid, {0, 0, 1, 1}, error)) return false;
    bounds.format = HeightGrid::Format::Float32;
    bounds.width = grid.count_x * (block.samples - 1) + 1; bounds.depth = grid.count_z * (block.samples - 1) + 1;
    bounds.spacing = static_cast<double>(static_cast<float>(grid.cell) / static_cast<float>(block.samples - 1));
    bounds.origin_x = grid.origin_x; bounds.origin_z = grid.origin_z;
    if (!std::isfinite(bounds.spacing) || bounds.spacing <= 0) { error = "terrain sample spacing must be positive finite metres"; return false; }
    return true;
}

bool check_corridor(const SplineCorridor& corridor, std::string& error) {
    for (const float v : {corridor.width, corridor.shoulder, corridor.depth, corridor.side_slope, corridor.step, corridor.start, corridor.end, corridor.softness, corridor.noise, corridor.noise_scale})
        if (!std::isfinite(v)) { error = "corridor parameters must be finite"; return false; }
    if (corridor.mode > CorridorMode::Raise || corridor.shape > CorridorShape::Sharp) { error = "unknown corridor mode or shape"; return false; }
    return true;
}

// Global samples x0 z0 x1 z1 (inclusive) of the centreline's band.
bool band_rect(const std::vector<CorridorSample>& centre, const SplineCorridor& corridor, const HeightGrid& bounds, std::uint32_t r[4], std::string& error) {
    double reach = 0;
    const double wander = std::max(0.0, static_cast<double>(corridor.noise));
    double min_x = centre.front().position.x, max_x = min_x, min_z = centre.front().position.z, max_z = min_z;
    for (const auto& s : centre) {
        if (!std::isfinite(s.position.x) || !std::isfinite(s.position.y) || !std::isfinite(s.position.z)) { error = "corridor centreline must be finite"; return false; }
        reach = std::max(reach, s.section.width >= 0 ? s.section.width / 2 + std::max(0.0, s.section.shoulder) : static_cast<double>(corridor.width) / 2 + static_cast<double>(corridor.shoulder));
        min_x = std::min(min_x, s.position.x); max_x = std::max(max_x, s.position.x);
        min_z = std::min(min_z, s.position.z); max_z = std::max(max_z, s.position.z);
    }
    reach += wander;
    const auto bound = [](double v, std::uint32_t count) { return static_cast<std::uint32_t>(std::clamp(v, 0.0, static_cast<double>(count - 1))); };
    r[0] = bound(std::floor((min_x - reach - bounds.origin_x) / bounds.spacing), bounds.width);
    r[1] = bound(std::floor((min_z - reach - bounds.origin_z) / bounds.spacing), bounds.depth);
    r[2] = bound(std::ceil((max_x + reach - bounds.origin_x) / bounds.spacing), bounds.width);
    r[3] = bound(std::ceil((max_z + reach - bounds.origin_z) / bounds.spacing), bounds.depth);
    return true;
}

template <class T> bool sample_before(const T& a, const T& b) noexcept { return a.z != b.z ? a.z < b.z : a.x < b.x; }
bool inside(const std::uint32_t r[4], std::uint32_t x, std::uint32_t z) noexcept { return x >= r[0] && x <= r[2] && z >= r[1] && z <= r[3]; }

void put32(std::vector<std::uint8_t>& out, std::uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
std::uint32_t get32(const std::uint8_t* p) { std::uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(p[i]) << (8 * i); return v; }
constexpr std::uint32_t kMagic = 0x47434653u;  // "SFCG"
constexpr std::uint32_t kHeights = 3, kVersion = 4;

float get_float(const std::uint8_t* p) { const std::uint32_t bits = get32(p); float v = 0; std::memcpy(&v, &bits, sizeof v); return v; }
void put_float(std::vector<std::uint8_t>& out, float v) { std::uint32_t bits = 0; std::memcpy(&bits, &v, sizeof bits); put32(out, bits); }
// Less than the world's height grid can show is rounding, not a stroke.
bool stroked(const scene::WorldTerrain& block, float ground, float own) noexcept { return std::fabs(static_cast<double>(ground) - static_cast<double>(own)) > block.quantum * 0.25; }

// The composed ground of `r` as one grid.
bool read_grid(std::string_view directory, const scene::WorldTerrain& block, const scene::WorldGrid& grid, const HeightGrid& bounds, const std::uint32_t r[4],
               terrain::Stamp& patch, HeightGrid& out, std::string& error, const platform::ResolvedRoot* root) {
    if (!terrain::read_region(directory, block, grid, {r[0], r[1], r[2] - r[0] + 1, r[3] - r[1] + 1}, patch, error, root)) return false;
    out = bounds;
    out.width = patch.width; out.depth = patch.depth;
    out.origin_x = grid.origin_x + static_cast<double>(r[0]) * bounds.spacing;
    out.origin_z = grid.origin_z + static_cast<double>(r[1]) * bounds.spacing;
    out.f32 = patch.heights;
    return true;
}
// A zone's layer and the metres it takes to go over, at a place along the curve.
struct Zone {
    const schema::Buffer<schema::StringId, kInlinePoints>& layers;
    const schema::Buffer<float, kInlinePoints>& blends;
    schema::StringId layer;
    float blend = 0;
    std::vector<int> found{};  // per entry of `layers`, or the one: its index in the palette, -1 none

    void look_up(const scene::WorldTerrain& block) {
        const auto index = [&](schema::StringId name) {
            const auto it = std::find(block.layers.begin(), block.layers.end(), schema::intern_text(name));
            return it == block.layers.end() ? -1 : static_cast<int>(it - block.layers.begin());
        };
        if (layers.empty()) found.push_back(index(layer));
        for (const schema::StringId name : layers) found.push_back(index(name));
    }
    [[nodiscard]] bool any() const { return std::any_of(found.begin(), found.end(), [](int i) { return i >= 0; }); }
    [[nodiscard]] double width(std::size_t a, std::size_t b, double t) const {
        if (blends.empty()) return static_cast<double>(blend);
        const double from = static_cast<double>(blends[std::min(a, blends.size() - 1)]), to = static_cast<double>(blends[std::min(b, blends.size() - 1)]);
        return from + (to - from) * t;
    }
    void lay(terrain::QuadLayers& quad, std::size_t a, std::size_t b, double t, double weight) const {
        const int from = found[std::min(a, found.size() - 1)], to = found[std::min(b, found.size() - 1)];
        const double turn = t * t * (3 - 2 * t);
        if (from >= 0) quad = terrain::lay_over(quad, static_cast<std::uint8_t>(from), static_cast<float>(to < 0 ? weight * (1 - turn) : weight));
        if (to >= 0 && to != from) quad = terrain::lay_over(quad, static_cast<std::uint8_t>(to), static_cast<float>(weight * turn));
    }
};
// 1 inside `edge`, 0 outside it, over `blend` metres around it.
double inside_of(double distance, double edge, double blend) noexcept {
    if (!(blend > 0)) return distance <= edge ? 1 : 0;
    const double t = std::clamp((edge + blend / 2 - distance) / blend, 0.0, 1.0);
    return t * t * (3 - 2 * t);
}

// The quads of a rectangle while the corridors run over it.
struct Quads {
    const scene::WorldTerrain& block;
    terrain::QuadPatch patch;
    bool tracks = false;  // the bands are wanted of every run
    std::vector<std::uint8_t> covered, bare, band;  // band: 1 in a run's band, 2 in that of the run whose strokes go

    [[nodiscard]] bool dropped(std::size_t i) const { return band[i] != 1; }

    // `g` is the ground before the run: the quads take their heights from its corners
    void run(const CorridorRun& one, std::span<const CorridorSample> centre, const HeightGrid& g, double lower_from, bool drops) {
        const SplineCorridor& c = one.corridor;
        Zone zones[3] = {{c.bank_layers, c.bank_blends, c.bank_layer, c.bank_blend}, {c.shoulder_layers, c.shoulder_blends, c.shoulder_layer, c.shoulder_blend}, {c.bed_layers, c.bed_blends, c.bed_layer, c.bed_blend}};
        for (Zone& z : zones) z.look_up(block);
        const bool lays = lays_layers(c);
        if ((!lays && !c.clear_plants && !tracks) || g.width < 2 || g.depth < 2) return;
        HeightGrid mid = g;
        mid.width = g.width - 1; mid.depth = g.depth - 1;
        mid.origin_x += g.spacing / 2; mid.origin_z += g.spacing / 2;
        mid.f32.resize(mid.size());
        for (std::size_t z = 0; z < mid.depth; ++z)
            for (std::size_t x = 0; x < mid.width; ++x) {
                const std::size_t i = z * g.width + x;
                mid.f32[z * mid.width + x] = (g.f32[i] + g.f32[i + 1] + g.f32[i + g.width] + g.f32[i + g.width + 1]) / 4;
            }
        std::vector<CorridorPlace> places;
        (void)apply_corridor(std::span<const HeightGrid>(&mid, 1), centre, c, false, lower_from, &places);
        const std::size_t points = std::max<std::size_t>(1, one.curve->points().size());
        for (const CorridorPlace& p : places) {
            band[p.texel] = drops || band[p.texel] == 2 ? 2 : 1;
            if (c.clear_plants && p.share > 0.5 && (p.over <= 0 || (c.mode == CorridorMode::Carve && p.after < p.surface))) {
                if (bare.empty()) bare.assign(mid.size(), 0);
                bare[p.texel] = 1;
            }
            if (!lays) continue;
            covered[p.texel] = 1;
            const std::size_t from = static_cast<std::size_t>(std::max(0.0, p.point)), a = from % points, b = (from + 1) % points;
            const double t = std::clamp(p.point - static_cast<double>(from), 0.0, 1.0);
            const double x = mid.origin_x + static_cast<double>(p.texel % mid.width) * mid.spacing, z = mid.origin_z + static_cast<double>(p.texel / mid.width) * mid.spacing;
            // a border wanders by a part of its own width, so no contour of the distance shows through it
            const auto torn = [&](double blend, std::uint32_t seed) { return blend > 0 ? p.over + 0.4 * blend * terrain::lattice_noise(x / (1.7 * blend), z / (1.7 * blend), seed) : p.over; };
            const double bank = zones[0].width(a, b, t), shoulder = zones[1].width(a, b, t), bed = zones[2].width(a, b, t);
            const double moved = std::fabs(p.after - p.before) / std::max(0.05, p.side_slope), wander = bank > 0 ? 0.3 * bank * terrain::lattice_noise(x / (1.7 * bank), z / (1.7 * bank), 0x51ed270bu) : 0;
            const double inwards = bank > 0 ? std::clamp((moved + wander * std::min(1.0, moved / bank)) / bank, 0.0, 1.0) : (moved > 0 ? 1.0 : 0.0);
            const double strip = std::min(static_cast<double>(c.shoulder_strip), std::max(0.0, p.shoulder - shoulder / 2));
            terrain::QuadLayers& quad = patch.quads[p.texel];
            if (zones[0].any()) zones[0].lay(quad, a, b, t, p.share * inwards * inwards * (3 - 2 * inwards));
            if (zones[1].any() && strip > 0) zones[1].lay(quad, a, b, t, p.share * inside_of(torn(shoulder, 0x2f6e2b1du), strip, shoulder));
            if (zones[2].any()) zones[2].lay(quad, a, b, t, p.share * inside_of(torn(bed, 0x7c15a3d9u), 0, bed));
        }
    }
};

// The runs' centrelines, in their order; one too short for a band is empty.
bool centrelines(std::span<const CorridorRun> runs, std::vector<std::vector<CorridorSample>>& out, std::string& error) {
    out.clear();
    for (const CorridorRun& run : runs) {
        if (run.curve == nullptr) { error = "a corridor without a curve"; return false; }
        if (!check_corridor(run.corridor, error)) return false;
        out.push_back(corridor_centreline(*run.curve, run.corridor, run.sweep.has_value() ? &*run.sweep : nullptr));
        if (out.back().size() < 2) out.back().clear();
    }
    return true;
}
// The runs in the given order, each side river after the one it ends in.
std::vector<std::size_t> run_order(std::span<const CorridorRun> runs) {
    std::vector<std::size_t> order(runs.size());
    for (std::size_t i = 0; i < runs.size(); ++i) order[i] = i;
    for (std::size_t i = 0, moves = 0; i < order.size() && moves < runs.size() * runs.size();) {
        const CorridorRun& run = runs[order[i]];
        const auto next = order.begin() + static_cast<std::ptrdiff_t>(i) + 1;
        const auto later = run.mouth ? std::find_if(next, order.end(), [&](std::size_t k) { return runs[k].stable != 0 && runs[k].stable == run.receiver; }) : order.end();
        if (later == order.end()) { ++i; continue; }
        std::rotate(next - 1, next, later + 1);
        ++moves;
    }
    return order;
}
// Each run clamps `g` in order; `covered` marks the samples of their bands, `in_one` those of the run `one`.
void run_corridors(std::span<const CorridorRun> runs, const std::vector<std::vector<CorridorSample>>& centres, HeightGrid& g, std::vector<std::uint8_t>& covered,
                   const CorridorRun* one, std::vector<std::uint8_t>& in_one, Quads* quads = nullptr) {
    covered.assign(g.size(), 0);
    in_one.assign(g.size(), 0);
    for (const std::size_t k : run_order(runs)) {
        if (centres[k].empty()) continue;
        const CorridorSample& last = centres[k].back();
        const double lower_from = runs[k].mouth ? last.distance - 2 * last.section.width - last.section.shoulder : 1e300;
        if (quads != nullptr) quads->run(runs[k], centres[k], g, lower_from, &runs[k] == one);
        CorridorEdit edit = apply_corridor(std::span<const HeightGrid>(&g, 1), centres[k], runs[k].corridor, false, lower_from);
        g.f32 = std::move(edit.grids.front().f32);
        const std::vector<std::uint8_t>& band = edit.covered.front();
        for (std::size_t i = 0; i < covered.size(); ++i) covered[i] = static_cast<std::uint8_t>(covered[i] | band[i]);
        if (&runs[k] == one) in_one = band;
    }
}
// `fresh` in the place of what `list` holds of `r`; both ascending.
template <class T>
void replace_in(std::vector<T>& list, const std::uint32_t r[4], const std::vector<T>& fresh) {
    std::erase_if(list, [&](const T& s) { return inside(r, s.x, s.z); });
    std::vector<T> all(list.size() + fresh.size());
    std::merge(list.begin(), list.end(), fresh.begin(), fresh.end(), all.begin(), sample_before<T>);
    list = std::move(all);
}
// The entries of the rows of `r`.
template <class T>
std::span<const T> rows_of(const std::vector<T>& list, const std::uint32_t r[4]) {
    T low, high;
    low.x = 0; low.z = r[1];
    high.x = ~0u; high.z = r[3];
    const auto from = std::lower_bound(list.begin(), list.end(), low, sample_before<T>);
    return {from, std::upper_bound(from, list.end(), high, sample_before<T>)};
}
// The quads between the samples of `r`; false when there are none.
bool quads_of(const std::uint32_t r[4], std::uint32_t out[4]) noexcept {
    if (r[2] <= r[0] || r[3] <= r[1]) return false;
    out[0] = r[0]; out[1] = r[1]; out[2] = r[2] - 1; out[3] = r[3] - 1;
    return true;
}

}  // namespace

namespace {
template <class T>
void put_rows(std::vector<std::uint8_t>& out, const std::vector<T>& list) {
    std::vector<std::uint32_t> rows;
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (i > 0 && list[i - 1].z == list[i].z && list[i - 1].x + 1 == list[i].x) { ++rows.back(); continue; }
        rows.insert(rows.end(), {list[i].x, list[i].z, 1u});
    }
    put32(out, static_cast<std::uint32_t>(rows.size() / 3));
    for (const std::uint32_t v : rows) put32(out, v);
}
// The places of put_rows with `size` bytes each behind them; `at` ends behind those.
template <class T, class Read>
bool get_rows(std::span<const std::uint8_t> bytes, std::size_t& at, std::size_t size, std::vector<T>& list, std::string& error, Read&& read) {
    const auto short_of = [&](std::uint64_t n) { if (bytes.size() - at >= n) return false; error = "a corridor ground file cut short"; return true; };
    if (short_of(4)) return false;
    const std::uint32_t n = get32(bytes.data() + at);
    at += 4;
    if (short_of(std::uint64_t{n} * 12)) return false;
    const std::size_t rows = at;
    at += std::size_t{n} * 12;
    for (std::uint32_t i = 0; i < n; ++i) {
        const std::uint8_t* row = bytes.data() + rows + std::size_t{i} * 12;
        T first;
        first.x = get32(row); first.z = get32(row + 4);
        const std::uint32_t wide = get32(row + 8);
        if (wide == 0 || first.x > ~0u - wide) { error = "a corridor ground file of the wrong length"; return false; }
        if (short_of(std::uint64_t{wide} * size)) return false;
        if (!list.empty() && !sample_before(list.back(), first)) { error = "a corridor ground file whose samples are out of order or twice"; return false; }
        for (std::uint32_t k = 0; k < wide; ++k, at += size, ++first.x) { read(bytes.data() + at, first); list.push_back(first); }
    }
    return true;
}
}  // namespace

std::vector<std::uint8_t> encode_corridor_ground(const CorridorGround& ground) {
    std::vector<std::uint8_t> out;
    if (ground.empty()) return out;
    // version 4 is version 3 with the quads and the plants behind it: without them an older editor goes on reading the file
    const bool painted = !ground.quads.empty() || !ground.plants.empty();
    put32(out, kMagic);
    put32(out, painted ? kVersion : kHeights);
    put32(out, static_cast<std::uint32_t>(ground.corridors.size()));
    for (const CorridorGround::Corridor& c : ground.corridors) {
        put32(out, static_cast<std::uint32_t>(c.stable)); put32(out, static_cast<std::uint32_t>(c.stable >> 32));
        for (const std::uint32_t v : c.rect) put32(out, v);
        put32(out, c.adopted ? 1 : 0);
    }
    // rows of neighbouring samples: x, z and count of each, then the heights of all in the same order
    put_rows(out, ground.samples);
    for (const CorridorGround::Sample& s : ground.samples) { put_float(out, s.height); put_float(out, s.own); }
    if (!painted) return out;
    put_rows(out, ground.quads);
    for (const CorridorGround::Quad& q : ground.quads) for (const terrain::QuadLayers& l : {q.below, q.own}) { out.push_back(l.first); out.push_back(static_cast<std::uint8_t>(l.blend)); out.push_back(static_cast<std::uint8_t>(l.blend >> 8)); }
    put_rows(out, ground.plants);
    for (const CorridorGround::Plant& p : ground.plants) put32(out, p.below);
    return out;
}

bool decode_corridor_ground(std::span<const std::uint8_t> bytes, CorridorGround& out, std::string& error) {
    out = CorridorGround{};
    if (bytes.empty()) return true;
    if (bytes.size() < 12 || get32(bytes.data()) != kMagic) { error = "not a corridor ground file (SFCG)"; return false; }
    const std::uint32_t version = get32(bytes.data() + 4);
    if (version == 0 || version > kVersion) { error = "a corridor ground file of version " + std::to_string(version) + ", this editor reads versions 1, 3 and 4"; return false; }
    if (version == 2) { error = "a corridor ground file of version 2, which only a test build wrote: give the corridors' ground back with that build, then apply them here"; return false; }
    std::size_t at = 8;
    const std::size_t entry = version == 1 ? 24 : 28;
    const auto need = [&](std::size_t n) { return bytes.size() - at >= n; };
    const std::uint32_t corridors = get32(bytes.data() + at);
    at += 4;
    if (!need(std::size_t{corridors} * entry + 4)) { error = "a corridor ground file cut short"; return false; }
    for (std::uint32_t i = 0; i < corridors; ++i, at += entry) {
        CorridorGround::Corridor c;
        c.stable = std::uint64_t{get32(bytes.data() + at)} | (std::uint64_t{get32(bytes.data() + at + 4)} << 32);
        for (int k = 0; k < 4; ++k) c.rect[k] = get32(bytes.data() + at + 8 + 4 * static_cast<std::size_t>(k));
        c.adopted = version >= 2 && get32(bytes.data() + at + 24) != 0;
        out.corridors.push_back(c);
    }
    if (version == 1) {
        const std::uint32_t n = get32(bytes.data() + at);
        at += 4;
        if (bytes.size() - at != std::size_t{n} * 12) { error = "a corridor ground file of the wrong length"; return false; }
        out.samples.resize(n);
        for (std::uint32_t i = 0; i < n; ++i, at += 12) {
            out.samples[i] = {get32(bytes.data() + at), get32(bytes.data() + at + 4), get_float(bytes.data() + at + 8), std::numeric_limits<float>::quiet_NaN()};
            if (i > 0 && !sample_before(out.samples[i - 1], out.samples[i])) { error = "a corridor ground file whose samples are out of order or twice"; return false; }
        }
        return true;
    }
    if (!get_rows(bytes, at, 8, out.samples, error, [](const std::uint8_t* p, CorridorGround::Sample& v) { v.height = get_float(p); v.own = get_float(p + 4); })) return false;
    const auto layers = [](const std::uint8_t* p) { return terrain::QuadLayers{p[0], static_cast<std::uint16_t>(p[1] | (p[2] << 8))}; };
    if (version == kVersion && (!get_rows(bytes, at, 6, out.quads, error, [&](const std::uint8_t* p, CorridorGround::Quad& v) { v.below = layers(p); v.own = layers(p + 3); }) ||
                         !get_rows(bytes, at, 4, out.plants, error, [](const std::uint8_t* p, CorridorGround::Plant& v) { v.below = get32(p); }))) return false;
    if (at != bytes.size()) { error = "a corridor ground file of the wrong length"; return false; }
    return true;
}

bool lays_layers(const SplineCorridor& c) noexcept {
    const schema::StringId none{};
    const auto any = [&](schema::StringId one, const auto& list) { return list.empty() ? !(one == none) : std::any_of(list.begin(), list.end(), [&](schema::StringId v) { return !(v == none); }); };
    return any(c.bed_layer, c.bed_layers) || any(c.shoulder_layer, c.shoulder_layers) || any(c.bank_layer, c.bank_layers);
}

std::vector<std::string> unknown_layers(const SplineCorridor& c, const scene::WorldTerrain& block) {
    std::vector<std::string> out;
    const auto look = [&](schema::StringId id) {
        const std::string name(schema::intern_text(id));
        if (!name.empty() && std::find(block.layers.begin(), block.layers.end(), name) == block.layers.end() && std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
    };
    for (const schema::StringId one : {c.bed_layer, c.shoulder_layer, c.bank_layer}) look(one);
    for (const auto* list : {&c.bed_layers, &c.shoulder_layers, &c.bank_layers}) for (const schema::StringId one : *list) look(one);
    return out;
}

void remap_corridor_layers(CorridorGround& ground, std::span<const std::uint32_t> remap) {
    const auto to = [&](std::uint32_t layer) { return layer < remap.size() ? remap[layer] & 0xFFu : layer; };
    for (CorridorGround::Quad& q : ground.quads)
        for (terrain::QuadLayers* l : {&q.below, &q.own}) {
            l->first = static_cast<std::uint8_t>(to(l->first));
            if ((l->blend >> 8) != 0) l->blend = static_cast<std::uint16_t>((l->blend & 0xFF00u) | to(l->blend & 0xFFu));
        }
}

bool clear_corridor_plants(CorridorGround& ground, const std::uint32_t rect[4], std::span<const std::uint8_t> bare, std::span<std::uint32_t> cells, std::span<const std::uint8_t> drop) {
    const std::uint32_t wide = rect[2] - rect[0] + 1, deep = rect[3] - rect[1] + 1;
    if (cells.size() != std::size_t{wide} * deep || (!bare.empty() && bare.size() != cells.size()) || (!drop.empty() && drop.size() != cells.size())) return false;
    const std::vector<std::uint32_t> before(cells.begin(), cells.end());
    std::vector<std::uint8_t> kept(cells.size(), 0);  // a plant set into the bed since
    std::vector<CorridorGround::Plant> fresh;
    std::size_t had = 0;
    for (const CorridorGround::Plant& p : rows_of(ground.plants, rect)) {
        if (!inside(rect, p.x, p.z)) continue;
        ++had;
        const std::size_t i = std::size_t{p.z - rect[1]} * wide + (p.x - rect[0]);
        const bool stays = !bare.empty() && bare[i] != 0;
        kept[i] = cells[i] != 0 && (drop.empty() || drop[i] == 0) ? 1 : 0;
        if (stays) { fresh.push_back(p); if (kept[i] == 0) cells[i] = 0; kept[i] = 2; }
        else if (kept[i] == 0) cells[i] = p.below;
    }
    for (std::size_t i = 0; i < bare.size(); ++i)
        if (bare[i] != 0 && kept[i] != 2) { fresh.push_back({rect[0] + static_cast<std::uint32_t>(i % wide), rect[1] + static_cast<std::uint32_t>(i / wide), cells[i]}); cells[i] = 0; }
    std::sort(fresh.begin(), fresh.end(), sample_before<CorridorGround::Plant>);
    const bool changed = !std::equal(before.begin(), before.end(), cells.begin()) || fresh.size() != had;
    replace_in(ground.plants, rect, fresh);
    return changed;
}

bool prepare_terrain_corridor(std::string_view directory, const scene::WorldTerrain& block,
                              const scene::WorldGrid& grid, const Curve& curve, const SplineCorridor& corridor,
                              terrain::StrokeEdit& out, std::string& error, const platform::ResolvedRoot* root, const SplineSweep* sweep) {
    out = terrain::StrokeEdit{};
    error.clear();
    HeightGrid bounds;
    if (!world_bounds(block, grid, bounds, error) || !check_corridor(corridor, error)) return false;
    const auto centre = corridor_centreline(curve, corridor, sweep);
    const auto issues = validate_corridor(centre, std::span<const HeightGrid>(&bounds, 1), corridor);
    if (!issues.empty()) { error = issues.front().message; return false; }
    std::uint32_t r[4];
    if (!band_rect(centre, corridor, bounds, r, error)) return false;
    terrain::Stamp patch;
    if (!terrain::read_region(directory, block, grid, {r[0], r[1], r[2] - r[0] + 1, r[3] - r[1] + 1}, patch, error, root)) return false;
    bounds.width = patch.width; bounds.depth = patch.depth;
    bounds.origin_x = grid.origin_x + static_cast<double>(r[0]) * bounds.spacing;
    bounds.origin_z = grid.origin_z + static_cast<double>(r[1]) * bounds.spacing;
    bounds.f32 = std::move(patch.heights);
    CorridorEdit edit = apply_corridor(std::span<const HeightGrid>(&bounds, 1), centre, corridor, false);
    patch.heights = std::move(edit.grids.front().f32);
    return terrain::prepare_patch(directory, block, grid, patch, terrain::StampBlend::Replace, 1, out, error, root);
}

bool corridor_rect(const scene::WorldTerrain& block, const scene::WorldGrid& grid, const Curve& curve, const SplineCorridor& corridor, std::uint32_t rect[4], std::string& error, const SplineSweep* sweep) {
    HeightGrid bounds;
    if (!world_bounds(block, grid, bounds, error) || !check_corridor(corridor, error)) return false;
    const auto centre = corridor_centreline(curve, corridor, sweep);
    if (centre.size() < 2) { error = "the corridor has no centreline"; return false; }
    return band_rect(centre, corridor, bounds, rect, error);
}

bool build_corridor_ground(std::string_view directory, const scene::WorldTerrain& block, const scene::WorldGrid& grid, const std::uint32_t r[4],
                           std::span<const CorridorRun> runs, const CorridorGround& ground, terrain::Stamp& patch, std::vector<CorridorGround::Sample>& fresh,
                           std::string& error, const platform::ResolvedRoot* root, StrokeDrop* drop, CorridorPaint* paint) {
    if (!unadopted_corridors(ground, r).empty()) { error = "a corridor ground of version 1 is adopted before it is built again"; return false; }
    HeightGrid bounds, g;
    if (!world_bounds(block, grid, bounds, error) || !read_grid(directory, block, grid, bounds, r, patch, g, error, root)) return false;
    const std::span<const CorridorGround::Sample> held = rows_of(ground.samples, r);
    const auto at = [&](const CorridorGround::Sample& s) { return std::size_t{s.z - r[1]} * patch.width + (s.x - r[0]); };
    for (const CorridorGround::Sample& s : held) if (inside(r, s.x, s.z)) g.f32[at(s)] = s.height;
    const std::vector<float> below = g.f32;
    std::vector<std::uint8_t> covered, dropped;
    // the quads: only where a corridor lays layers or clears plants, or did
    std::uint32_t rq[4];
    const bool whole = paint != nullptr && quads_of(r, rq);
    std::span<const CorridorGround::Quad> laid;
    if (whole) laid = rows_of(ground.quads, rq);
    const bool layers = whole && (std::any_of(runs.begin(), runs.end(), [](const CorridorRun& run) { return lays_layers(run.corridor); }) || std::any_of(laid.begin(), laid.end(), [&](const CorridorGround::Quad& q) { return inside(rq, q.x, q.z); }));
    const bool bare = whole && std::any_of(runs.begin(), runs.end(), [](const CorridorRun& run) { return run.corridor.clear_plants; });
    Quads quads{block, {}, drop != nullptr, {}, {}, {}};
    std::vector<terrain::QuadLayers> found, below_quads;
    const auto quad_at = [&](const CorridorGround::Quad& q) { return std::size_t{q.z - rq[1]} * quads.patch.width + (q.x - rq[0]); };
    const bool wanted = layers || bare || (whole && drop != nullptr);
    if (wanted) {
        quads.patch.x = rq[0]; quads.patch.z = rq[1]; quads.patch.width = rq[2] - rq[0] + 1; quads.patch.depth = rq[3] - rq[1] + 1;
        quads.patch.quads.assign(std::size_t{quads.patch.width} * quads.patch.depth, {});
        quads.covered.assign(quads.patch.quads.size(), 0);
        quads.band.assign(quads.patch.quads.size(), 0);
        if (layers && !terrain::read_quads(directory, block, grid, quads.patch, error, root)) return false;
        found = quads.patch.quads;
        for (const CorridorGround::Quad& q : laid) if (inside(rq, q.x, q.z)) quads.patch.quads[quad_at(q)] = q.below;
        below_quads = quads.patch.quads;
    }
    std::vector<std::vector<CorridorSample>> centres;
    if (!centrelines(runs, centres, error)) return false;
    run_corridors(runs, centres, g, covered, drop != nullptr ? drop->of : nullptr, dropped, wanted ? &quads : nullptr);
    if (paint != nullptr) {
        *paint = CorridorPaint{};
        if (layers) {
            for (std::size_t i = 0; i < found.size(); ++i)
                if (quads.covered[i] != 0) paint->covered.push_back({rq[0] + static_cast<std::uint32_t>(i % quads.patch.width), rq[1] + static_cast<std::uint32_t>(i / quads.patch.width), below_quads[i], quads.patch.quads[i]});
            for (const CorridorGround::Quad& q : laid) {
                if (!inside(rq, q.x, q.z) || found[quad_at(q)] == q.own || (drop != nullptr && quads.dropped(quad_at(q)))) continue;
                quads.patch.quads[quad_at(q)] = found[quad_at(q)];
            }
            paint->quads = std::move(quads.patch);
        }
        if (drop != nullptr && !quads.band.empty()) {
            paint->plants.drop.resize(quads.band.size());
            for (std::size_t i = 0; i < quads.band.size(); ++i) paint->plants.drop[i] = quads.dropped(i) ? 1 : 0;
        }
        paint->plants.bare = std::move(quads.bare);
    }
    std::vector<float> built = g.f32;
    for (const CorridorGround::Sample& s : held) {
        if (!inside(r, s.x, s.z)) continue;
        const std::size_t i = at(s);
        const float now = patch.heights[i];
        if (std::isnan(s.own) || !stroked(block, now, s.own)) continue;
        if (drop != nullptr && (dropped[i] != 0 || covered[i] == 0)) { ++drop->dropped; continue; }
        // the same corridor under the stroke leaves the ground bit for bit as it is
        if (std::memcmp(&built[i], &s.own, sizeof(float)) == 0) { built[i] = now; continue; }
        // a stroke that would leave the world's heights ends at them, so a corridor can always be moved and deleted
        const double top = static_cast<double>(built[i]) + (static_cast<double>(now) - static_cast<double>(s.own));
        built[i] = static_cast<float>(std::clamp(top, block.base, block.base + block.quantum * 65535.0));
    }
    patch.heights = std::move(built);
    fresh.clear();
    for (std::uint32_t z = 0; z < patch.depth; ++z)
        for (std::uint32_t x = 0; x < patch.width; ++x) {
            const std::size_t i = std::size_t{z} * patch.width + x;
            if (covered[i] != 0) fresh.push_back({r[0] + x, r[1] + z, below[i], g.f32[i]});
        }
    return true;
}

bool prepare_corridor_ground(std::string_view directory, const scene::WorldTerrain& block, const scene::WorldGrid& grid,
                             const std::uint32_t rect[4], std::span<const CorridorRun> runs, CorridorGround& ground,
                             terrain::StrokeEdit& out, std::string& error, const platform::ResolvedRoot* root, StrokeDrop* drop, BedPlants* plants) {
    out = terrain::StrokeEdit{};
    error.clear();
    HeightGrid bounds;
    if (!world_bounds(block, grid, bounds, error)) return false;
    const std::uint32_t r[4] = {rect[0], rect[1], std::min(rect[2], bounds.width - 1), std::min(rect[3], bounds.depth - 1)};
    if (r[0] > r[2] || r[1] > r[3]) return true;
    terrain::Stamp patch;
    std::vector<CorridorGround::Sample> fresh;
    CorridorPaint paint;
    if (!build_corridor_ground(directory, block, grid, r, runs, ground, patch, fresh, error, root, drop, &paint)) return false;
    replace_in(ground.samples, r, fresh);
    if (std::uint32_t rq[4]; quads_of(r, rq)) replace_in(ground.quads, rq, paint.covered);
    if (plants != nullptr) *plants = std::move(paint.plants);
    if (!terrain::prepare_patch(directory, block, grid, patch, terrain::StampBlend::Replace, 1, out, error, root)) return false;
    return paint.quads.quads.empty() || terrain::add_quads(directory, block, grid, paint.quads, out, error, root);
}

bool corridor_unread(std::span<const std::uint8_t> file, std::uint64_t stable) noexcept {
    if (file.empty()) return false;
    if (file.size() < 12 || get32(file.data()) != kMagic || get32(file.data() + 4) < kHeights || get32(file.data() + 4) > kVersion) return true;
    const std::uint32_t n = get32(file.data() + 8);
    if ((file.size() - 12) / 28 < n) return true;
    for (std::uint32_t i = 0; i < n; ++i) {
        const std::uint8_t* c = file.data() + 12 + std::size_t{i} * 28;
        if ((std::uint64_t{get32(c)} | (std::uint64_t{get32(c + 4)} << 32)) == stable) return get32(c + 24) == 0;
    }
    return false;
}

std::vector<std::size_t> unadopted_corridors(const CorridorGround& ground, const std::uint32_t rect[4]) {
    const auto meet = [](const std::uint32_t a[4], const std::uint32_t b[4]) { return a[0] <= b[2] && b[0] <= a[2] && a[1] <= b[3] && b[1] <= a[3]; };
    std::vector<std::size_t> out;
    std::vector<std::uint8_t> in(ground.corridors.size(), 0);
    for (bool more = true; more;) {
        more = false;
        for (std::size_t i = 0; i < ground.corridors.size(); ++i) {
            const CorridorGround::Corridor& c = ground.corridors[i];
            if (in[i] != 0 || c.adopted) continue;
            if (!meet(c.rect, rect) && std::none_of(out.begin(), out.end(), [&](std::size_t o) { return meet(c.rect, ground.corridors[o].rect); })) continue;
            in[i] = 1;
            out.push_back(i);
            more = true;
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool adopt_corridor_ground(std::string_view directory, const scene::WorldTerrain& block, const scene::WorldGrid& grid, std::span<const std::size_t> group, std::span<const CorridorRun> runs,
                           CorridorGround& ground, OlderStrokes& strokes, std::string& error, const platform::ResolvedRoot* root) {
    JAGE_PROFILE_ZONE("spline.corridor_adopt", "spline");
    strokes = {};
    error.clear();
    if (group.empty()) return true;
    HeightGrid bounds;
    std::vector<std::vector<CorridorSample>> centres;
    if (!world_bounds(block, grid, bounds, error) || !centrelines(runs, centres, error)) return false;
    const auto in_group = [&](std::uint32_t x, std::uint32_t z) { return std::any_of(group.begin(), group.end(), [&](std::size_t i) { return inside(ground.corridors[i].rect, x, z); }); };
    // read tile by tile, and of each only the box around the group's samples and bands: a river's own box holds far more ground than its bed
    const std::uint32_t quads = block.samples - 1;
    const auto tile = [&](std::uint32_t v, std::uint32_t count) { return std::min(v / quads, count - 1); };
    struct Box { std::uint32_t r[4] = {~0u, ~0u, 0, 0}; };
    std::vector<Box> wanted(std::size_t{grid.count_x} * grid.count_z);
    const auto want = [&](std::uint32_t tx, std::uint32_t tz, std::uint32_t x0, std::uint32_t z0, std::uint32_t x1, std::uint32_t z1) {
        std::uint32_t* b = wanted[std::size_t{tz} * grid.count_x + tx].r;
        b[0] = std::min(b[0], std::max(x0, tx * quads)); b[1] = std::min(b[1], std::max(z0, tz * quads));
        b[2] = std::max(b[2], std::min(x1, tx + 1 == grid.count_x ? bounds.width - 1 : (tx + 1) * quads - 1));
        b[3] = std::max(b[3], std::min(z1, tz + 1 == grid.count_z ? bounds.depth - 1 : (tz + 1) * quads - 1));
    };
    std::vector<std::pair<std::size_t, std::size_t>> held;  // the tile and the place of each sample
    for (std::size_t i = 0; i < ground.samples.size(); ++i) {
        const CorridorGround::Sample& s = ground.samples[i];
        if (!std::isnan(s.own) || !in_group(s.x, s.z)) continue;
        if (s.x >= bounds.width || s.z >= bounds.depth) { error = "a corridor ground file with samples beyond the world"; return false; }
        const std::uint32_t tx = tile(s.x, grid.count_x), tz = tile(s.z, grid.count_z);
        want(tx, tz, s.x, s.z, s.x, s.z);
        held.emplace_back(std::size_t{tz} * grid.count_x + tx, i);
    }
    std::sort(held.begin(), held.end());
    for (std::size_t k = 0; k < runs.size(); ++k)
        for (std::size_t i = 0; i + 1 < centres[k].size(); ++i) {
            std::uint32_t r[4];
            if (!band_rect({centres[k][i], centres[k][i + 1]}, runs[k].corridor, bounds, r, error)) return false;
            for (const std::size_t g : group) {
                const std::uint32_t* c = ground.corridors[g].rect;
                const std::uint32_t x0 = std::max(r[0], c[0]), z0 = std::max(r[1], c[1]), x1 = std::min(r[2], c[2]), z1 = std::min(r[3], c[3]);
                if (x0 > x1 || z0 > z1) continue;
                for (std::uint32_t z = tile(z0, grid.count_z); z <= tile(z1, grid.count_z); ++z)
                    for (std::uint32_t x = tile(x0, grid.count_x); x <= tile(x1, grid.count_x); ++x) want(x, z, x0, z0, x1, z1);
            }
        }
    std::vector<CorridorGround::Sample> all;
    std::size_t next = 0;
    for (std::size_t t = 0; t < wanted.size(); ++t) {
        const std::uint32_t* r = wanted[t].r;
        if (r[0] > r[2]) continue;
        terrain::Stamp patch;
        HeightGrid g;
        if (!read_grid(directory, block, grid, bounds, r, patch, g, error, root)) return false;
        std::vector<std::uint8_t> known(g.size(), 0), covered, none;
        for (; next < held.size() && held[next].first == t; ++next) {
            const CorridorGround::Sample& s = ground.samples[held[next].second];
            const std::size_t i = std::size_t{s.z - r[1]} * patch.width + (s.x - r[0]);
            g.f32[i] = s.height;
            known[i] = 1;
        }
        const std::vector<float> below = g.f32;
        run_corridors(runs, centres, g, covered, nullptr, none);
        for (std::uint32_t z = 0; z < patch.depth; ++z)
            for (std::uint32_t x = 0; x < patch.width; ++x) {
                const std::size_t i = std::size_t{z} * patch.width + x;
                if (known[i] == 0 && (covered[i] == 0 || !in_group(r[0] + x, r[1] + z))) continue;
                const bool more = stroked(block, patch.heights[i], g.f32[i]);
                // a stroke, or ground a widened corridor has not reached yet: either way the ground below it
                if (known[i] == 0 && more) { ++strokes.beside; continue; }
                all.push_back({r[0] + x, r[1] + z, below[i], g.f32[i]});
                if (more) ++strokes.on_top;
            }
    }
    std::sort(all.begin(), all.end(), sample_before<CorridorGround::Sample>);
    std::erase_if(ground.samples, [&](const CorridorGround::Sample& s) { return std::isnan(s.own) && in_group(s.x, s.z); });
    std::vector<CorridorGround::Sample> merged(ground.samples.size() + all.size());
    std::merge(ground.samples.begin(), ground.samples.end(), all.begin(), all.end(), merged.begin(), sample_before<CorridorGround::Sample>);
    ground.samples = std::move(merged);
    for (const std::size_t i : group) ground.corridors[i].adopted = true;
    return true;
}

}  // namespace jage::spline
