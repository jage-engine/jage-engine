#include "jage/water/river_current.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"

namespace jage::water {
namespace {

float square(float v) { return v * v; }
float distance(Vec3 a, Vec3 b) { return std::sqrt(square(a.x - b.x) + square(a.z - b.z)); }
float between(float a, float b, float t) { return a + (b - a) * t; }
Vec3 between(Vec3 a, Vec3 b, float t) { return {between(a.x, b.x, t), between(a.y, b.y, t), between(a.z, b.z, t)}; }
Vec3 centre(const RiverSection& r) { return between(r.left, r.right, 0.5f); }
bool finite(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }

struct Section {
    RiverSection banks;
    Vec3 mid{};
    float along = 0, breadth = 0, area = 0, grade = 0, acceleration = 0;
    Vec2 direction{};
    float impact = 0, impact_width = 0, wet_centre = 0, fall = 0;
    std::vector<float> depths;
};

float at(const Section& section, float t) {
    const auto n = static_cast<std::size_t>(std::clamp(t, 0.0f, 1.0f) * static_cast<float>(section.depths.size()));
    return section.depths[std::min(n, section.depths.size() - 1)];
}

void drops(std::vector<Section>& rows, const RiverInput& input, RiverCurrent& out) {
    float start = 0, length = 0, width = 0;
    std::size_t lip = 0;
    for (std::size_t i = 1; i < rows.size(); ++i) {
        auto& row = rows[i];
        const auto& above = rows[i - 1];
        auto step = row.banks.toe;
        if (input.infer_drops && !step && above.grade >= 0.5f && row.grade < 0.5f) {
            const float h = rows[lip].mid.y - row.mid.y;
            if (h >= 0.35f) step = RiverStep{rows[lip].mid, row.mid, row.breadth, h};
        }

        if (step && row.breadth > 0 && above.area > 0) {
            start = row.along;
            const auto first = row.banks.toe ? i : lip + 1;
            for (std::size_t k = first; k <= i; ++k) rows[k].fall = std::max(0.0f, step->lip.y - rows[k].mid.y);
            width = std::min({step->width, above.breadth, row.breadth});
            length = std::clamp(2 * step->height, 1.5f, 12.0f);
            const float speed = input.speed * above.acceleration;
            const Vec2 dir = above.direction;
            out.drops.push_back({step->lip, step->foot, width, step->height, speed * above.area, {dir.x * speed, dir.y * speed}});
        }
        if (row.grade < 0.5f) lip = i + 1;
        if (length > 0) {
            row.impact = std::max(0.0f, 1 - (row.along - start) / length);
            row.impact_width = width;
        }
    }
}

}  // namespace

bool fit_mouth(std::span<RiverSection> sections, Vec3 left, Vec3 right, std::string& error) {
    if (sections.size() < 2 || !finite(left) || !finite(right) || left.y != right.y || !(distance(left, right) > 0)) {
        error = "the mouth needs two wet banks at one height";
        return false;
    }
    const auto last = sections.back();
    if (distance(last.left, left) + distance(last.right, right) > distance(last.left, right) + distance(last.right, left))
        std::swap(left, right);
    const float skew = std::max(distance(last.left, left), distance(last.right, right));
    const float reach = std::max(distance(last.left, last.right), 2 * skew);
    const auto side = [&](Vec3 p) { return (right.x - left.x) * (p.z - left.z) - (right.z - left.z) * (p.x - left.x); };
    const float upstream_side = side(centre(sections.front()));
    float along = 0;
    Vec3 next = centre(last);
    for (auto it = sections.rbegin(); it != sections.rend(); ++it) {
        const Vec3 at = centre(*it);
        along += distance(at, next);
        next = at;
        if (along >= reach) break;
        const float amount = 1 - along / reach;
        const auto shift = [&](Vec3 p, Vec3 from, Vec3 to) {
            if (along == 0) return Vec3{to.x, p.y + (to.y - from.y), to.z};
            return Vec3{p.x + amount * (to.x - from.x), p.y + amount * (to.y - from.y), p.z + amount * (to.z - from.z)};
        };
        it->left = shift(it->left, last.left, left);
        it->right = shift(it->right, last.right, right);
        if (it->toe) {
            it->toe->foot = centre(*it);
            it->toe->lip = it->toe->foot;
            it->toe->lip.y += it->toe->height;
        }
        if (along > 0 && (side(it->left) * upstream_side <= 0 || side(it->right) * upstream_side <= 0)) {
            error = "the receiving edge crosses the approach to the river mouth";
            return false;
        }
    }
    sections.back().left = left;
    sections.back().right = right;
    return true;
}

bool river_current(std::span<const RiverSection> sections, const RiverInput& input, RiverCurrent& out, std::string& error) {
    JAGE_PROFILE_ZONE("water.river-current", "water");
    const auto fail = [&](const char* reason) { error = reason; return false; };
    if (sections.size() < 2 || sections.size() > 65536) return fail("a river needs 2 to 65536 sections");
    if (!std::isfinite(input.cell) || !std::isfinite(input.depth) || !std::isfinite(input.speed) ||
        !(input.cell > 0) || !(input.depth > 0) || !(input.speed > 0) || input.speed > 50)
        return fail("use positive cell size and depth and downstream speed up to 50 m/s");
    if (!std::isfinite(input.drift.x) || !std::isfinite(input.drift.y)) return fail("non-finite current at the mouth");
    Vec2 lo{sections[0].left.x, sections[0].left.z}, hi = lo;
    for (const RiverSection& r : sections) {
        if (!std::isfinite(r.depth) || r.depth < 0) return fail("expected a finite nonnegative bed depth");
        if (const auto& step = r.toe; step && (!finite(step->lip) || !finite(step->foot) ||
            !std::isfinite(step->width) || !std::isfinite(step->height) || step->width <= 0 || step->height <= 0))
            return fail("a step needs a lip, foot and positive width and height");
        for (const Vec3 p : {r.left, r.right}) {
            if (!finite(p) || std::fabs(p.y) > 1e7f) return fail("river bank is not finite or has an altitude outside ten million metres");
            lo.x = std::min(lo.x, p.x);
            lo.y = std::min(lo.y, p.z);
            hi.x = std::max(hi.x, p.x);
            hi.y = std::max(hi.y, p.z);
        }
    }
    const float cell = std::max({input.cell, (hi.x - lo.x) / 1020, (hi.y - lo.y) / 1020});
    if (!std::isfinite(cell) || cell > 10000 || cell < 0.001f) return fail("river grid cell outside 0.001 to 10000 m");
    RiverCurrent result;
    FlowField& grid = result.field;
    grid.from_banks = true;
    grid.width = core::saturate_cast<std::uint32_t>(std::ceil((hi.x - lo.x) / cell)) + 2;
    grid.height = core::saturate_cast<std::uint32_t>(std::ceil((hi.y - lo.y) / cell)) + 2;
    grid.min = {lo.x - cell, lo.y - cell};
    grid.max = {grid.min.x + cell * static_cast<float>(grid.width), grid.min.y + cell * static_cast<float>(grid.height)};
    if (!(grid.min.x < grid.max.x) || !(grid.min.y < grid.max.y)) return fail("river bounds cannot represent a cell");
    std::vector<Section> rows;
    for (std::size_t i = 1; i < sections.size(); ++i) {
        const auto& a = sections[i - 1];
        const auto& b = sections[i];
        const float length = distance(centre(a), centre(b));
        if (!std::isfinite(length)) return fail("river length is not finite");
        const auto steps = std::max(1u, core::saturate_cast<unsigned>(std::ceil(length * 2 / cell)));
        if (rows.size() + steps >= 65536) return fail("use a larger cell for this river length");
        for (unsigned j = 0; j < steps; ++j) {
            const float t = static_cast<float>(j) / static_cast<float>(steps);
            Section& row = rows.emplace_back();
            row.banks = {between(a.left, b.left, t), between(a.right, b.right, t)};
            row.banks.depth = between(a.depth > 0 ? a.depth : input.depth, b.depth > 0 ? b.depth : input.depth, t);
            if (j == 0) row.banks.toe = a.toe;
        }
    }
    rows.emplace_back().banks = sections.back();
    float wet_sum = 0, wet_length = 0;
    std::size_t work = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        Section& row = rows[i];
        row.mid = centre(row.banks);
        const float width = distance(row.banks.left, row.banks.right);
        if (!std::isfinite(width) || !(width > 0)) return fail("a river section has no horizontal width");
        const unsigned n = std::clamp(core::saturate_cast<unsigned>(std::ceil(width * 2 / cell)), 16u, 512u);
        work += n;
        if (work > 8000000) return fail("use a larger cell for this river area");
        const float strip = width / static_cast<float>(n);
        for (unsigned j = 0; j < n; ++j) {
            const Vec3 point = between(row.banks.left, row.banks.right, (static_cast<float>(j) + 0.5f) / static_cast<float>(n));
            const float bed = row.banks.depth > 0 ? row.banks.depth : input.depth;
            const float h = input.wet_depth ? input.wet_depth(point, bed) : bed;
            if (!std::isfinite(h)) return fail("non-finite bed sample");
            const float depth = std::clamp(h, 0.0f, 1000.0f);
            row.depths.push_back(depth);
            if (depth > 0) { row.breadth += strip; row.area += strip * depth; row.wet_centre += (static_cast<float>(j) + 0.5f) * strip * strip; }
        }
        if (row.breadth > 0) row.wet_centre /= row.breadth;
        if (i == 0) continue;
        Section& prev = rows[i - 1];
        const float run = distance(row.mid, prev.mid);
        row.along = prev.along + run;
        prev.grade = (prev.mid.y - row.mid.y) / std::max(run, 0.01f);
        if (run > 0.001f) prev.direction = {(row.mid.x - prev.mid.x) / run, (row.mid.z - prev.mid.z) / run};
        else if (i > 1) prev.direction = rows[i - 2].direction;
        if (row.breadth > 0) {
            wet_length += run;
            wet_sum += row.area * run;
            result.wet_area += static_cast<double>(row.breadth) * static_cast<double>(run);
        }
    }
    if (!(wet_length > 0 && wet_sum > 0)) return fail("the stream has no wet sections with a horizontal run");
    rows.back().direction = rows[rows.size() - 2].direction;
    const float mean_area = wet_sum / wet_length;
    for (auto& row : rows) {
        const float confinement = std::clamp(mean_area / std::max(0.01f, row.area), 0.2f, 4.0f);
        const float downhill = std::clamp(row.grade, 0.0f, 2.0f);
        row.acceleration = std::sqrt(confinement * (1 + 6 * downhill));
    }
    drops(rows, input, result);
    if (input.outlet != RiverOutlet::None || (input.fit_sheet && (!input.infer_drops || !result.drops.empty()))) {
        grid.outlet = input.outlet;
        grid.sheet.reserve(rows.size());
        for (const auto& row : rows) {
            std::size_t left = 0, right = row.depths.size();
            while (left < right && row.depths[left] <= 0) ++left;
            while (right > left && row.depths[right - 1] <= 0) --right;
            const auto edge = [&](std::size_t i) {
                return between(row.banks.left, row.banks.right, static_cast<float>(i) / static_cast<float>(row.depths.size()));
            };
            const float depth = *std::max_element(row.depths.begin(), row.depths.end());
            grid.sheet.push_back({edge(left), edge(right), depth, row.fall});
            if (grid.outlet != RiverOutlet::None && row.along == rows.back().along) {
                grid.sheet.back().left = row.banks.left;
                grid.sheet.back().right = row.banks.right;
            }
        }
    }

    const std::size_t cells = static_cast<std::size_t>(grid.width) * grid.height;
    grid.cells.resize(cells);
    if (!result.drops.empty()) grid.white_water.resize(cells);
    std::vector<float> best(cells, std::numeric_limits<float>::max());
    std::size_t upstream = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const Section& row = rows[i];
        if (row.breadth <= 0) continue;
        while (upstream < i && rows[upstream].along < row.along - 5) ++upstream;
        const Vec3 a = row.banks.left, b = row.banks.right;
        const float width = distance(a, b);
        const float nx = (b.x - a.x) / width, nz = (b.z - a.z) / width;
        const int strips = core::saturate_cast<int>(std::ceil(width * 2 / cell));
        for (int j = 0; j <= strips; ++j) {
            const Vec3 p = between(a, b, static_cast<float>(j) / static_cast<float>(strips));
            const int x = core::saturate_cast<int>(std::floor((p.x - grid.min.x) / cell));
            const int z = core::saturate_cast<int>(std::floor((p.z - grid.min.y) / cell));
            if (x < 0 || z < 0 || static_cast<unsigned>(x) >= grid.width || static_cast<unsigned>(z) >= grid.height) continue;
            const auto idx = static_cast<std::size_t>(z) * grid.width + static_cast<unsigned>(x);
            const float px = grid.min.x + (static_cast<float>(x) + 0.5f) * cell;
            const float pz = grid.min.y + (static_cast<float>(z) + 0.5f) * cell;
            const float across = (px - a.x) * nx + (pz - a.z) * nz;
            const float offset = std::fabs((px - a.x) * nz - (pz - a.z) * nx);
            if (across < 0 || across > width || offset > best[idx]) continue;
            const float t = across / width;
            const float depth = at(row, t);
            best[idx] = offset;
            grid.cells[idx] = {};
            if (!grid.white_water.empty()) grid.white_water[idx] = 0;
            if (depth <= 0) continue;
            float bank = std::min(across, width - across);
            const float edge = std::min(3.0f, row.breadth * 0.22f);
            for (float r = cell * 0.5f; r < std::min(bank, edge); r += cell * 0.5f)
                if (at(row, t - r / width) == 0 || at(row, t + r / width) == 0) { bank = r; break; }
            const float side = std::clamp(bank / std::max(0.01f, edge), 0.0f, 1.0f);
            float wake = 0;
            for (std::size_t k = i; k > upstream && k + 32 > i; --k) {
                if (at(rows[k - 1], t) > 0) continue;
                wake = std::max(0.0f, 1 - (row.along - rows[k - 1].along) / 5);
                break;
            }
            const float shallows = std::sqrt(std::min(1.0f, depth / std::max(0.1f, 0.4f * input.depth)));
            const float v = input.speed * row.acceleration * side * shallows * (1 - 0.7f * wake);
            const float edge_distance = std::fabs(across - row.wet_centre);
            const float foam = row.impact * std::clamp(3 - 6 * edge_distance / std::max(0.001f, row.impact_width), 0.0f, 1.0f);
            if (!grid.white_water.empty()) grid.white_water[idx] = static_cast<std::uint8_t>(255 * foam + 0.5f);
            grid.cells[idx] = {v * row.direction.x, v * row.direction.y, std::clamp(wake + foam + 0.3f * row.grade, 0.0f, 1.0f)};
        }
    }
    if (grid.outlet == RiverOutlet::Sea || grid.outlet == RiverOutlet::Lake) {
        const auto& mouth = grid.sheet.back();
        const float width = distance(mouth.left, mouth.right);
        const float nx = (mouth.right.z - mouth.left.z) / width, nz = (mouth.left.x - mouth.right.x) / width;
        const float reach = std::clamp(rows.back().breadth, 2 * cell, std::max(2 * cell, 20.0f));
        for (std::size_t k = 0; k < cells; ++k) {
            const float dx = grid.min.x + (static_cast<float>(k % grid.width) + 0.5f) * cell - mouth.left.x;
            const float dz = grid.min.y + (static_cast<float>(k / grid.width) + 0.5f) * cell - mouth.left.z;
            const float span = dz * nx - dx * nz;
            if (span < -cell || span > width + cell) continue;
            const float d = std::fabs(dx * nx + dz * nz);
            if (d >= reach) continue;
            const float t = std::clamp((d - cell) / (reach - cell), 0.0f, 1.0f);
            const float blend = t * t * (3 - 2 * t);
            auto& current = grid.cells[k];
            current.vx = between(input.drift.x, current.vx, blend);
            current.vz = between(input.drift.y, current.vz, blend);
        }
    }
    out = std::move(result);
    return true;
}

}  // namespace jage::water
