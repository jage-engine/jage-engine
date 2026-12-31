// The heights of the surface: every arm keeps its climb and its fall on the triangles, and the rows at its ends are held.
#include <limits>
#include <map>

#include "junction_ground.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::area {
namespace {

constexpr double kFree = std::numeric_limits<double>::max();
constexpr double kPull = 0.01, kFaint = 1e-6, kKerbTop = 20.0;
constexpr int kSpread = 6;

struct Wish {
    V2 slope;
    double height = 0;
    // How much of the height the arms on whose strip the place lies ask for.
    double held = 0;
};

[[nodiscard]] Wish wish_at(const Work& work, V2 p, double origin, bool road, std::vector<Share>& scratch) {
    shares(work, p, scratch);
    Wish out;
    double most = 0;
    for (const Share& s : scratch) most = std::max(most, s.part);
    const double alone = std::max(0.0, 2.0 * most - 1.0);
    for (const Share& s : scratch) {
        const ArmLine& line = work.arms[s.arm];
        V2 along;
        (void)line.at(s.near.metre, &along);
        const double fall = road ? line.arm->fall * alone : 0.0;
        out.slope = out.slope + (along * level_at(work, s.arm, s.near, true) + left_of(along) * (s.near.sideways >= 0 ? -fall : fall)) * s.part;
        out.height += s.part * (level_at(work, s.arm, s.near) - origin - fall * s.near.distance);
        if (line.outside(s.near) <= 0) out.held += s.part;
    }
    return out;
}

struct Sheet {
    std::vector<V2> at;
    std::vector<double> known;
    std::vector<std::array<std::uint32_t, 3>> triangles;
    std::vector<double> weight;
};

// The surface through the known points whose slope is nearest to what the arms ask for. Where it comes out steeper than
// `limit` it is solved again with more weight on the limit there, which spreads the climb.
void settle(const Work& work, V2 centre, Sheet& sheet, double origin, bool road, double limit) {
    std::vector<std::pair<double, std::uint32_t>> order;
    for (std::uint32_t i = 0; i < sheet.at.size(); ++i)
        if (sheet.known[i] == kFree) order.emplace_back(length(sheet.at[i] - centre), i);
    if (order.empty()) return;
    std::sort(order.begin(), order.end());
    std::vector<std::uint32_t> place(sheet.at.size(), kNone);
    for (std::uint32_t i = 0; i < order.size(); ++i) place[order[i].second] = i;
    std::vector<Share> scratch;
    struct Part {
        std::uint32_t triangle;
        double area, pull;
        std::array<V2, 3> grad;
        V2 slope;
        double height;
    };
    std::vector<Part> parts;
    for (std::uint32_t t = 0; t < sheet.triangles.size(); ++t) {
        const auto& v = sheet.triangles[t];
        if (place[v[0]] == kNone && place[v[1]] == kNone && place[v[2]] == kNone) continue;
        const std::array<V2, 3> p{sheet.at[v[0]], sheet.at[v[1]], sheet.at[v[2]]};
        const double twice = cross(p[1] - p[0], p[2] - p[0]);
        const Wish wish = wish_at(work, (p[0] + p[1] + p[2]) * (1.0 / 3.0), origin, road, scratch);
        Part part{t, 0.5 * twice * sheet.weight[t], 0, {}, wish.slope, wish.height};
        part.pull = part.area / 3.0 * (road ? std::max(kPull * wish.held, kFaint) : kFaint);
        for (std::size_t i = 0; i < 3; ++i) part.grad[i] = left_of(p[(i + 2) % 3] - p[(i + 1) % 3]) * (1.0 / twice);
        parts.push_back(part);
    }
    std::vector<double>& known = sheet.known;
    for (int round = 0;; ++round) {
        Envelope system(order.size());
        for (const Part& part : parts) {
            const auto& v = sheet.triangles[part.triangle];
            for (std::size_t i = 0; i < 3; ++i) {
                const std::uint32_t a = place[v[i]];
                if (a == kNone) continue;
                system.add_right(a, part.area * dot(part.grad[i], part.slope) + part.pull * part.height);
                system.add(a, a, part.pull);
                for (std::size_t k = 0; k < 3; ++k) {
                    const double stiff = part.area * dot(part.grad[i], part.grad[k]);
                    if (place[v[k]] == kNone) system.add_right(a, -stiff * known[v[k]]);
                    else if (place[v[k]] <= a) system.add(a, place[v[k]], stiff);
                }
            }
        }
        const std::vector<double> x = system.solve();
        for (std::size_t i = 0; i < order.size(); ++i) known[order[i].second] = x[i];
        if (round == kSpread) return;
        bool over = false;
        for (Part& part : parts) {
            const auto& v = sheet.triangles[part.triangle];
            const V2 slope = part.grad[0] * known[v[0]] + part.grad[1] * known[v[1]] + part.grad[2] * known[v[2]];
            const double steep = length(slope);
            if (steep <= limit) continue;
            over = true;
            part.area *= 4.0;
            part.slope = slope * (0.95 * limit / steep);
        }
        if (!over) return;
    }
}

struct Joined {
    std::vector<std::uint32_t> parent;
    explicit Joined(std::size_t n) : parent(n) {
        for (std::uint32_t i = 0; i < n; ++i) parent[i] = i;
    }
    [[nodiscard]] std::uint32_t root(std::uint32_t i) {
        while (parent[i] != i) i = parent[i] = parent[parent[i]];
        return i;
    }
    void join(std::uint32_t a, std::uint32_t b) {
        a = root(a), b = root(b);
        parent[std::max(a, b)] = std::min(a, b);
    }
};

}  // namespace

std::array<double, 7> section(const Work& work, std::uint32_t arm, std::size_t row, std::int64_t origin) {
    const ArmLine& line = work.arms[arm];
    const double h = work.heights[arm][row] - static_cast<double>(origin), right = h - line.arm->fall * line.half[kRight][row], left = h - line.arm->fall * line.half[kLeft][row];
    const double over_right = right + lowered(work, to_v(line.front[kRight][row]), line.kerb_at(kRight, line.metre[row]));
    const double over_left = left + lowered(work, to_v(line.front[kLeft][row]), line.kerb_at(kLeft, line.metre[row]));
    return {over_right, over_right, right, h, left, over_left, over_left};
}

Ground lay_ground(Work& work, const Mesh& mesh, const std::vector<std::uint8_t>& strip) {
    const std::vector<Mesh::Triangle>& triangles = mesh.triangles();
    const std::vector<Pt>& points = mesh.points();
    Ground out;
    double sum = 0, count = 0;
    for (const std::vector<double>& level : work.heights)
        for (const double h : level) sum += h, count += 1;
    out.origin = core::saturate_cast<std::int64_t>(std::floor(sum / std::max(count, 1.0)));
    const auto origin = static_cast<double>(out.origin);
    V2 centre{};
    for (const Pt p : points) centre = centre + to_v(p) * (1.0 / static_cast<double>(points.size()));
    // the rows at the open ends are the arms' own
    std::map<Pt, std::array<double, 2>> held;
    const auto hold = [&](Pt p, double low, double high) {
        const auto [it, fresh] = held.try_emplace(p, std::array<double, 2>{low, high});
        if (it->second[0] == kFree) it->second[0] = low;
        if (it->second[1] == kFree) it->second[1] = high;
    };
    for (const Cut& cut : work.cuts) {
        const ArmLine& line = work.arms[cut.arm];
        std::vector<Pt> row;
        std::vector<double> low, high;
        if (const std::optional<Model>& m = line.model[cut.to_end]; m && m->row == cut.index) {
            row = m->points;
            for (std::size_t k = 0; k < row.size(); ++k) low.push_back(m->low[k] == kFree ? kFree : m->low[k] - origin), high.push_back(m->high[k] == kFree ? kFree : m->high[k] - origin);
        } else {
            const std::array<double, 7> h = section(work, cut.arm, cut.index, out.origin);
            const std::size_t i = cut.index;
            row = {line.walk[kRight][i], line.back[kRight][i], line.front[kRight][i], line.middle[i], line.front[kLeft][i], line.back[kLeft][i], line.walk[kLeft][i]};
            low = {kFree, kFree, h[2], h[3], h[4], kFree, kFree};
            high = {h[0], h[1], h[1], kFree, h[5], h[5], h[6]};
        }
        for (std::size_t k = 0; k < row.size(); ++k) hold(row[k], low[k], high[k]);
        // a strip's line that meets the row lies on the straight way between two of its points
        for (const Pt p : points)
            for (std::size_t k = 0; k + 1 < row.size(); ++k) {
                if (p == row[k] || p == row[k + 1] || row[k] == row[k + 1]) continue;
                const V2 a = to_v(row[k]), b = to_v(row[k + 1]), v = to_v(p);
                if (distance(v, a, b) > 1.6 * kStep) continue;
                const double t = length(v - a) / length(b - a);
                const auto between = [&](const std::vector<double>& h) { return h[k] == kFree || h[k + 1] == kFree ? kFree : h[k] + (h[k + 1] - h[k]) * t; };
                hold(p, between(low), between(high));
                break;
            }
    }
    Sheet road;
    std::vector<std::uint32_t> id(points.size(), kNone);
    for (std::size_t t = 0; t < triangles.size(); ++t) {
        if (!is_road(strip[t])) continue;
        std::array<std::uint32_t, 3> v{};
        for (std::size_t i = 0; i < 3; ++i) {
            const std::uint32_t p = triangles[t].v[i];
            if (id[p] == kNone) {
                id[p] = static_cast<std::uint32_t>(road.at.size());
                road.at.push_back(to_v(points[p]));
                const auto it = held.find(points[p]);
                road.known.push_back(it == held.end() ? kFree : it->second[0]);
            }
            v[i] = id[p];
        }
        road.triangles.push_back(v);
        road.weight.push_back(1.0);
    }
    settle(work, centre, road, origin, true, work.limit);
    out.road.assign(points.size(), 0.0);
    for (std::size_t p = 0; p < points.size(); ++p)
        if (id[p] != kNone) out.road[p] = road.known[id[p]];
    // corners of tops that meet over an edge without a wall are one point
    Joined corners(triangles.size() * 3);
    const auto corner = [](std::size_t t, std::size_t i) { return static_cast<std::uint32_t>(3 * t + i); };
    for (std::size_t t = 0; t < triangles.size(); ++t) {
        if (!is_top(strip[t])) continue;
        for (std::size_t i = 0; i < 3; ++i) {
            const std::uint32_t o = triangles[t].n[i];
            if (o == Mesh::kNo || o < t || !is_top(strip[o]) || triangles[t].net[i][kWallLayer] != 0) continue;
            for (const std::size_t k : {(i + 1) % 3, (i + 2) % 3})
                for (std::size_t c = 0; c < 3; ++c)
                    if (triangles[o].v[c] == triangles[t].v[k]) corners.join(corner(t, k), corner(o, c));
        }
    }
    Sheet tops;
    std::vector<std::uint32_t> top_id(corners.parent.size(), kNone);
    out.top_of.assign(triangles.size(), {kNone, kNone, kNone});
    for (std::size_t t = 0; t < triangles.size(); ++t) {
        if (!is_top(strip[t])) continue;
        const V2 middle = (to_v(points[triangles[t].v[0]]) + to_v(points[triangles[t].v[1]]) + to_v(points[triangles[t].v[2]])) * (1.0 / 3.0);
        for (std::size_t i = 0; i < 3; ++i) {
            const std::uint32_t p = triangles[t].v[i], root = corners.root(corner(t, i));
            if (top_id[root] == kNone) {
                top_id[root] = static_cast<std::uint32_t>(tops.at.size());
                const V2 at = to_v(points[p]);
                tops.at.push_back(at);
                const auto it = held.find(points[p]);
                // the kerb of a point on the carriageway's edge asks from just behind it, on its own side of a wall
                tops.known.push_back(it != held.end() && it->second[1] != kFree ? it->second[1] : id[p] != kNone ? out.road[p] + kerb_height(work, at + (middle - at) * 0.01) : kFree);
            }
            out.top_of[t][i] = top_id[root];
        }
        tops.triangles.push_back(out.top_of[t]);
        tops.weight.push_back(strip[t] == static_cast<std::uint8_t>(SurfaceStrip::kerb_top) ? kKerbTop : 1.0);
    }
    settle(work, centre, tops, origin, false, kFree);
    out.top = std::move(tops.known);
    return out;
}

void name_steep(Work& work, const Mesh& mesh, const std::vector<std::uint8_t>& strip, const Ground& ground) {
    struct Steep {
        double slope;
        V2 at;
    };
    std::vector<Steep> found;
    for (std::size_t t = 0; t < strip.size(); ++t) {
        if (!is_road(strip[t])) continue;
        const Mesh::Triangle& tri = mesh.triangles()[t];
        std::array<V2, 3> p;
        std::array<double, 3> h{};
        for (std::size_t i = 0; i < 3; ++i) p[i] = to_v(mesh.points()[tri.v[i]]), h[i] = static_cast<double>(static_cast<float>(ground.road[tri.v[i]]));
        const double twice = cross(p[1] - p[0], p[2] - p[0]), longest = std::max({length(p[1] - p[0]), length(p[2] - p[1]), length(p[0] - p[2])});
        const V2 slope = left_of((p[2] - p[1]) * h[0] + (p[0] - p[2]) * h[1] + (p[1] - p[0]) * h[2]) * (1.0 / twice);
        // a triangle counts when it leaves the bound by more than 5 mm over its own width
        if ((length(slope) - work.limit) * twice / longest > 0.005) found.push_back({length(slope), (p[0] + p[1] + p[2]) * (1.0 / 3.0)});
    }
    std::sort(found.begin(), found.end(), [](const Steep& a, const Steep& b) { return std::tie(b.slope, a.at.x, a.at.y) < std::tie(a.slope, b.at.x, b.at.y); });
    std::vector<V2> named;
    std::vector<Share> near;
    const auto percent = [](double v) { return std::to_string(core::saturate_cast<std::int64_t>(std::floor(v * 100.0 + 0.5))) + " %"; };
    for (const Steep& s : found) {
        if (std::any_of(named.begin(), named.end(), [&](V2 n) { return length(n - s.at) < 20.0; })) continue;
        named.push_back(s.at);
        shares(work, s.at, near);
        std::sort(near.begin(), near.end(), [](const Share& a, const Share& b) { return std::pair(-a.part, a.arm) < std::pair(-b.part, b.arm); });
        const auto id = [&](std::size_t i) { return near.size() > i ? work.arms[near[i].arm].arm->id : std::string{}; };
        const std::string who = near.size() > 1 ? "Arms " + id(0) + " and " + id(1) + " meet" : "Arm " + id(0) + " runs";
        work.fault(FaultKind::steep, id(0), "points", who + " at a slope of " + percent(s.slope) + "; the steepest this area may have is " + percent(work.limit) + ".", s.at,
                   near.empty() ? -1 : static_cast<std::int32_t>(near[0].arm), near.size() > 1 ? static_cast<std::int32_t>(near[1].arm) : -1, s.slope);
    }
}

}  // namespace jage::roads::area
JAGE_FP_STRICT_END
