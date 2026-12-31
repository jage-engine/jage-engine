// The arms of an area and what the things that stand on them ask of their edges.
#include <limits>
#include <numbers>

#include "junction_area.hpp"
#include "jage/core/detmath.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::area {
namespace dm = core::detmath;
namespace {

constexpr std::size_t kBlock = 8, kMostArms = 64, kMostPoints = 20000, kMostThings = 4096;
constexpr double kMostExtent = 4000.0, kMostHalf = 100.0, kMostKerb = 0.3;
constexpr double kFree = std::numeric_limits<double>::max();

[[nodiscard]] bool finite(double v) noexcept { return std::isfinite(v); }
[[nodiscard]] bool finite(XZ p) noexcept { return finite(p.x) && finite(p.z); }

[[nodiscard]] Foot foot_of(const Work& work, const Thing& thing) {
    double s = 0, c = 0;
    dm::sincos(thing.turn * std::numbers::pi / 180.0, s, c);
    Foot foot{work.local(thing.at), {s, -c}, thing.box_across, thing.box_along, thing.radius, {}};
    if (thing.line.empty()) return foot;
    // its middle is the middle of its box
    const V2 right = right_of(foot.axis);
    XZ low{1e30, 1e30}, high{-1e30, -1e30};
    for (const XZ p : thing.line) {
        low = {std::min(low.x, p.x), std::min(low.z, p.z)};
        high = {std::max(high.x, p.x), std::max(high.z, p.z)};
        const V2 v = foot.at + right * p.x + foot.axis * p.z;
        if (foot.shape.empty() || !(to_pt(v) == to_pt(foot.shape.back()))) foot.shape.push_back(v);
    }
    foot.at = foot.at + right * ((low.x + high.x) * 0.5) + foot.axis * ((low.z + high.z) * 0.5);
    foot.radius = 0;
    foot.across = high.x - low.x;
    foot.along = high.z - low.z;
    return foot;
}

struct Row {
    double metre = 0;
    V2 centre, along;
    std::array<double, 2> half{};
    std::array<bool, 2> held{};
};

// The model's points in the area's frame, or a sentence that says what is wrong with them.
[[nodiscard]] std::string read_model(const Work& work, const Arm& arm, const ModelEdge& edge, const Row& end, Model& out) {
    const std::vector<EdgePoint>& points = edge.points;
    const std::string of = "The model's edge at arm " + arm.id;
    if (points.size() < 2 || points.size() > 1000) return of + " needs 2 to 1000 points.";
    if (!finite(edge.run) || edge.run < 0.5 || edge.run > 200) return of + " needs a run of 0.50 m to 200 m.";
    const V2 left = left_of(end.along);
    std::vector<double> off;
    for (std::size_t i = 0; i < points.size(); ++i) {
        const EdgePoint& p = points[i];
        if (!finite(p.at) || !finite(p.height) || std::fabs(p.height) > 1e5) return of + " has a point that is not a number.";
        const V2 d = work.local(p.at) - end.centre;
        off.push_back(dot(d, left));
        if (i > 0 && !(to_pt(work.local(p.at)) == to_pt(work.local(points[i - 1].at))) && off[i] > off[i - 1] - 0.003) return of + " turns back on itself at point " + std::to_string(i + 1) + ".";
    }
    const V2 one = work.local(points.front().at) - end.centre, other = work.local(points.back().at) - end.centre;
    const double middle = std::fabs(dot(one + other, end.along)) * 0.5;
    if (middle > 2.0) return of + " has its middle " + in_metres(middle) + " off the arm's end; 2.00 m are the most.";
    if (std::fabs(dot(one - other, end.along)) > off.front() - off.back()) return of + " stands more than 45 degrees askew to the arm.";
    const auto road = [&](std::size_t i) { return points[i].strip <= SurfaceStrip::cycle; };
    std::size_t from = 0;
    while (from + 1 < points.size() && !road(from)) ++from;
    std::size_t to = from;
    while (to + 1 < points.size() && road(to)) ++to;
    if (to == from) return of + " has no carriageway.";
    for (std::size_t i = to; i + 1 < points.size(); ++i)
        if (road(i)) return of + " has two carriageways; give each an arm.";
    const auto same = [&](std::size_t i) { return to_pt(work.local(points[i].at)) == to_pt(work.local(points[i + 1].at)); };
    for (std::size_t i = 0; i + 1 < points.size(); ++i)
        if (same(i) && i + 1 != from && i != to) return of + " has a step at point " + std::to_string(i + 1) + " that is not the kerb of the carriageway.";
    const std::array<double, 2> own = end.half;
    out.edge = {off[from], off[to]};
    for (const std::size_t side : {kLeft, kRight})
        if (const double by = std::fabs((side == kLeft ? off[from] : -off[to]) - own[side]); by > 0.5 * edge.run)
            return of + " is " + in_metres(by) + " off the arm's " + (side == kLeft ? "left" : "right") + " edge; within a run of " + in_metres(edge.run) + " it can be " + in_metres(0.5 * edge.run) + ".";
    // the kerb's back: past its face and its top
    std::size_t back_left = from, back_right = to;
    while (back_left > 0 && (points[back_left - 1].strip == SurfaceStrip::kerb_face || points[back_left - 1].strip == SurfaceStrip::kerb_top)) --back_left;
    while (back_right + 1 < points.size() && (points[back_right].strip == SurfaceStrip::kerb_face || points[back_right].strip == SurfaceStrip::kerb_top)) ++back_right;
    out.kerb = {off[back_left], off[back_right]};
    out.walk = {off.front(), off.back()};
    for (std::size_t i = points.size(); i-- > 0;) {
        const Pt p = to_pt(work.local(points[i].at));
        if (out.points.empty() || !(out.points.back() == p)) {
            out.points.push_back(p);
            out.low.push_back(kFree);
            out.high.push_back(kFree);
        }
        const std::size_t at = out.points.size() - 1;
        const double h = points[i].height;
        if (i >= from && i <= to) out.low[at] = h;
        if (i < from || i > to) out.high[at] = h;
        if ((i == from || i == to) && out.high[at] == kFree) out.high[at] = h;
        if (i == back_right) out.back[kRight] = at;
        if (i == to) out.front[kRight] = at;
        if (i == from) out.front[kLeft] = at;
        if (i == back_left) out.back[kLeft] = at;
    }
    // the height where the arm's line meets the edge
    out.middle = off[from] < 0 ? points[from].height : points[to].height;
    for (std::size_t i = from; i < to; ++i)
        if (off[i] >= 0 && off[i + 1] <= 0 && off[i] > off[i + 1]) out.middle = points[i].height + (points[i + 1].height - points[i].height) * off[i] / (off[i] - off[i + 1]);
    out.run = edge.run;
    return {};
}

}  // namespace

double Foot::extent(V2 d) const noexcept {
    double most = 0;
    for (const V2 p : shape) most = std::max(most, std::fabs(dot(p - at, d)));
    if (!shape.empty()) return most;
    return radius > 0 ? radius : std::fabs(dot(left_of(axis), d)) * across * 0.5 + std::fabs(dot(axis, d)) * along * 0.5;
}

std::vector<V2> Foot::corners() const {
    if (!shape.empty()) return shape;
    if (radius > 0) return {};
    const V2 a = axis * (along * 0.5), b = left_of(axis) * (across * 0.5);
    return {at + a - b, at + a + b, at - a + b, at - a - b};
}

Ring Foot::outline(double grown) const {
    if (shape.empty()) return radius > 0 ? circle(at, radius + grown) : grown_convex(corners(), grown);
    Ring line;
    for (const V2 p : shape) line.push_back(to_pt(p));
    if (ring_area(line) < 0) std::reverse(line.begin(), line.end());
    Rings one, out;
    if (!clip(Op::unite, {line}, {}, one) || one.empty() || !grow(one, grown, out) || out.empty()) return {};
    return *std::max_element(out.begin(), out.end(), [](const Ring& a, const Ring& b) { return ring_area(a) < ring_area(b); });
}

std::string in_metres(double v) {
    const auto hundredths = core::saturate_cast<std::int64_t>(std::floor(std::fabs(v) * 100.0 + 0.5));
    std::string low = std::to_string(hundredths % 100);
    if (low.size() < 2) low.insert(0, "0");
    return (v < 0 && hundredths ? "-" : "") + std::to_string(hundredths / 100) + "." + low + " m";
}

double smooth(double from, double to, double x) noexcept {
    const double t = std::clamp((x - from) / (to - from), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

void Work::fault(FaultKind kind, std::string item, std::string field, std::string sentence, V2 at, std::int32_t first, std::int32_t second, double amount, Level level) {
    faults->push_back({kind, {std::move(item), std::move(field), std::move(sentence), level}, world(at), first, second, amount});
}

void ArmLine::index_blocks() {
    blocks_.clear();
    for (std::size_t i = 0; i < spans(); i += kBlock) {
        Block b{{1e30, 1e30}, {-1e30, -1e30}};
        for (std::size_t k = i; k <= std::min(i + kBlock, spans()); ++k) {
            const V2 v = centre[k % size()];
            b.low = {std::min(b.low.x, v.x), std::min(b.low.y, v.y)};
            b.high = {std::max(b.high.x, v.x), std::max(b.high.y, v.y)};
        }
        blocks_.push_back(b);
    }
}

Near ArmLine::nearest(V2 p) const noexcept {
    double best = std::numeric_limits<double>::max();
    std::size_t at = 0;
    double part = 0;
    const std::size_t n = size();
    for (std::size_t b = 0; b < blocks_.size(); ++b) {
        const double dx = std::max({blocks_[b].low.x - p.x, p.x - blocks_[b].high.x, 0.0}), dy = std::max({blocks_[b].low.y - p.y, p.y - blocks_[b].high.y, 0.0});
        if (dx * dx + dy * dy >= best) continue;
        for (std::size_t i = b * kBlock, end = std::min(i + kBlock, spans()); i < end; ++i) {
            const V2 a = centre[i], d = centre[(i + 1) % n] - a;
            const double t = std::clamp(dot(p - a, d) / dot(d, d), 0.0, 1.0);
            const V2 q = p - (a + d * t);
            const double l = dot(q, q);
            if (l < best) best = l, at = i, part = t;
        }
    }
    const std::size_t next = (at + 1) % n;
    const V2 d = centre[next] - centre[at], q = p - (centre[at] + d * part);
    const double end = next == 0 ? length : metre[next], distance = std::sqrt(best);
    Near near{metre[at] + (end - metre[at]) * part, area::cross(d, q) >= 0 ? distance : -distance, distance, static_cast<std::uint32_t>(at), part, false};
    if (!ring) near.beyond = (at == 0 && part <= 0 && dot(q, d) < -1e-9) || (at + 1 == spans() && part >= 1 && dot(q, d) > 1e-9);
    return near;
}

V2 ArmLine::at(double m, V2* direction, Near* row) const noexcept {
    const std::size_t n = size();
    if (ring) {
        m = m - length * std::floor(m / length);
    } else {
        m = std::clamp(m, 0.0, length);
    }
    const auto it = std::upper_bound(metre.begin(), metre.end(), m);
    std::size_t i = it == metre.begin() ? 0 : static_cast<std::size_t>(it - metre.begin()) - 1;
    i = std::min(i, spans() - 1);
    const std::size_t next = (i + 1) % n;
    const double end = next == 0 ? length : metre[next], t = (m - metre[i]) / (end - metre[i]);
    if (direction) *direction = unit(along[i] * (1.0 - t) + along[next] * t);
    if (row) row->index = static_cast<std::uint32_t>(i), row->part = t;
    return centre[i] * (1.0 - t) + centre[next] * t;
}

double ArmLine::half_at(std::size_t side, const Near& near) const noexcept {
    const std::size_t next = (near.index + 1) % size();
    return half[side][near.index] * (1.0 - near.part) + half[side][next] * near.part;
}

double ArmLine::outside(const Near& near) const noexcept {
    return std::max(0.0, near.distance - half_at(near.sideways >= 0 ? kLeft : kRight, near));
}

double ArmLine::apart(double a, double b) const noexcept {
    const double d = std::fabs(a - b);
    return ring ? std::min(d, length - d) : d;
}

bool lay_arms(Work& work) {
    const Junction& in = *work.in;
    const auto refuse = [&](const std::string& item, std::string field, std::string sentence) {
        work.fault(FaultKind::input, item, std::move(field), std::move(sentence), {});
        return false;
    };
    if (in.arms.empty() || in.arms.size() > kMostArms) return refuse("", "arms", "An area needs 1 to 64 arms, this one has " + std::to_string(in.arms.size()) + ".");
    if (in.things.size() > kMostThings || in.fields.size() > kMostThings) return refuse("", "things", "An area holds at most 4096 things and 4096 fields.");
    XZ low{1e300, 1e300}, high{-1e300, -1e300};
    for (const Arm& arm : in.arms) {
        if (arm.points.size() < (arm.ring ? 8u : 2u) || arm.points.size() > kMostPoints)
            return refuse(arm.id, "points", "Arm " + arm.id + " has " + std::to_string(arm.points.size()) + " points; a line needs 2, a ring 8, and 20000 are the most.");
        double last = -std::numeric_limits<double>::max();
        for (const ArmPoint& p : arm.points) {
            if (!finite(p.at) || !finite(p.direction) || !finite(p.metre) || !finite(p.left) || !finite(p.right) || std::fabs(p.at.x) > 1e9 || std::fabs(p.at.z) > 1e9)
                return refuse(arm.id, "points", "Arm " + arm.id + " has a point that is not a number or lies beyond 1000000 km.");
            if (p.metre - last < 0.01) return refuse(arm.id, "metre", "Arm " + arm.id + " has two points closer than 1 cm along the way.");
            if (p.left < 0 || p.right < 0 || p.left > kMostHalf || p.right > kMostHalf || p.left + p.right < 0.9)
                return refuse(arm.id, "left", "Arm " + arm.id + " is " + in_metres(p.left + p.right) + " wide; 0.90 m to 200 m are allowed.");
            last = p.metre;
            low = {std::min(low.x, p.at.x), std::min(low.z, p.at.z)};
            high = {std::max(high.x, p.at.x), std::max(high.z, p.at.z)};
        }
        if (!finite(arm.walk_left) || !finite(arm.walk_right) || !finite(arm.kerb) || !finite(arm.fall) || arm.walk_left < 0 || arm.walk_right < 0 || arm.walk_left > kMostHalf ||
            arm.walk_right > kMostHalf || arm.kerb < 0 || arm.kerb > kMostKerb || std::fabs(arm.fall) > 0.2)
            return refuse(arm.id, "walk", "Arm " + arm.id + " has a walk, kerb or fall outside what is allowed: walks to 100 m, kerbs to 0.30 m, a fall to 20 %.");
        if (!arm.height) return refuse(arm.id, "height", "Arm " + arm.id + " has no height source.");
    }
    if (high.x - low.x > kMostExtent || high.z - low.z > kMostExtent) return refuse("", "arms", "The area is more than 4000 m wide; cut its ways into several areas.");
    work.origin_x = core::saturate_cast<std::int64_t>(std::floor((low.x + high.x) * 0.5));
    work.origin_z = core::saturate_cast<std::int64_t>(std::floor((low.z + high.z) * 0.5));
    work.arms.resize(in.arms.size());
    for (std::size_t a = 0; a < in.arms.size(); ++a) {
        const Arm& arm = in.arms[a];
        ArmLine& line = work.arms[a];
        line.arm = &arm;
        line.ring = arm.ring;
        line.walk_width = {arm.walk_left, arm.walk_right};
        line.first = arm.points.front().metre;
        std::vector<Row> rows;
        for (const ArmPoint& p : arm.points) rows.push_back({p.metre - line.first, work.local(p.at), unit({p.direction.x, -p.direction.z}), {p.left, p.right}, {p.left_fixed, p.right_fixed}});
        const double end = rows.back().metre;
        for (const KerbHeight& k : arm.kerbs) {
            if (!finite(k.from) || !finite(k.to) || !finite(k.height) || !finite(k.run) || k.to < k.from || k.height < 0 || k.height > kMostKerb || k.run < 0.05 || k.run > 100) {
                work.fault(FaultKind::input, arm.id, "kerbs", "A kerb of arm " + arm.id + " needs from before to, a height of 0 to 0.30 m and a run of 0.05 m to 100 m.", rows[0].centre);
                continue;
            }
            line.kerbs.push_back({k.left, k.from - line.first, k.to - line.first, k.height, k.run});
        }
        // a row where a kerb's height begins to change, so the change lies where it is asked for
        for (const KerbHeight& k : line.kerbs)
            for (const double m : {k.from - k.run, k.from, k.to, k.to + k.run}) {
                if (m <= 0.05 || m >= end - 0.05) continue;
                const auto next = std::lower_bound(rows.begin(), rows.end(), m, [](const Row& r, double v) { return r.metre < v; });
                const Row &p = *(next - 1), &q = *next;
                if (m - p.metre < 0.02 || q.metre - m < 0.02) continue;
                const double t = (m - p.metre) / (q.metre - p.metre);
                rows.insert(next, {m, p.centre + (q.centre - p.centre) * t, unit(p.along + (q.along - p.along) * t),
                                   {p.half[0] + (q.half[0] - p.half[0]) * t, p.half[1] + (q.half[1] - p.half[1]) * t}, {p.held[0] || q.held[0], p.held[1] || q.held[1]}});
            }
        line.open = {arm.goes_on_start, arm.goes_on_end};
        for (const std::size_t at : {std::size_t{0}, std::size_t{1}}) {
            const ModelEdge& edge = at ? arm.edge_end : arm.edge_start;
            if (edge.points.empty() || arm.ring) continue;
            Model model;
            if (const std::string wrong = read_model(work, arm, edge, at ? rows.back() : rows.front(), model); !wrong.empty()) {
                work.fault(FaultKind::input, arm.id, at ? "edge_end" : "edge_start", wrong, at ? rows.back().centre : rows.front().centre, static_cast<std::int32_t>(a));
                continue;
            }
            // rows the edge would cut into make room; one row behind it is cut off again along the edge
            const Row row = at ? rows.back() : rows.front();
            double skew = 0;
            for (const Pt p : model.points) skew = std::max(skew, std::fabs(dot(to_v(p) - row.centre, row.along)));
            while (rows.size() > 3 && std::fabs(rows[at ? rows.size() - 2 : 1].metre - row.metre) < skew + 0.4) rows.erase(at ? rows.end() - 2 : rows.begin() + 1);
            Row behind = row;
            const double by = (0.5 + 2.0 * skew) * (at ? 1.0 : -1.0);
            behind.metre += by;
            behind.centre = row.centre + row.along * by;
            rows.insert(at ? rows.end() : rows.begin(), behind);
            for (const std::size_t side : {kLeft, kRight}) {
                const double height = model.high[model.front[side]] - model.low[model.front[side]];
                line.kerbs.push_back({side == kLeft, row.metre, row.metre, std::clamp(height, 0.0, kMostKerb), model.run});
            }
            line.open[at] = true;
            line.model[at] = std::move(model);
        }
        const double shift = rows.front().metre;
        line.first += shift;
        for (KerbHeight& k : line.kerbs) k.from -= shift, k.to -= shift;
        if (line.model[0]) line.model[0]->row = 1;
        if (line.model[1]) line.model[1]->row = rows.size() - 2;
        for (const Row& row : rows) {
            line.metre.push_back(row.metre - shift);
            line.centre.push_back(row.centre);
            line.along.push_back(row.along);
            line.left.push_back(left_of(row.along));
            for (const std::size_t side : {kLeft, kRight}) {
                line.half[side].push_back(row.half[side]);
                line.held[side].push_back(row.held[side]);
                line.walk_at[side].push_back(line.walk_width[side]);
            }
        }
        for (std::size_t i = 0; i < line.spans(); ++i)
            if (length(line.centre[(i + 1) % line.size()] - line.centre[i]) < 0.01) return refuse(arm.id, "points", "Arm " + arm.id + " has two points in one place.");
        line.length = line.metre.back() + (arm.ring ? length(line.centre.front() - line.centre.back()) : 0.0);
        line.index_blocks();
    }
    return true;
}

void ask_things(Work& work, RoadAnswer round, std::size_t only) {
    const Junction& in = *work.in;
    std::vector<Stand>& stands = work.stands;
    std::vector<Foot>& feet = work.feet;
    for (std::uint32_t t = 0; t < in.things.size(); ++t) {
        const Thing& thing = in.things[t];
        const bool shaped = thing.line.size() >= 3 && thing.line.size() <= 2000 && std::all_of(thing.line.begin(), thing.line.end(), [](XZ p) { return finite(p) && std::fabs(p.x) <= 200 && std::fabs(p.z) <= 200; });
        const bool sound = finite(thing.at) && finite(thing.turn) && finite(thing.radius) && finite(thing.clear) && finite(thing.lane) && finite(thing.box_across) && finite(thing.box_along) &&
                           thing.radius >= 0 && thing.radius <= 100 && thing.clear >= 0 && thing.clear <= 20 && thing.lane >= 0 && thing.lane <= 50 &&
                           (thing.line.empty() || shaped) && (shaped || thing.radius > 0 || (thing.box_across > 0 && thing.box_along > 0 && thing.box_across <= 200 && thing.box_along <= 200)) && std::fabs(work.local(thing.at).x) < 8000 &&
                           std::fabs(work.local(thing.at).y) < 8000;
        feet.push_back(sound ? foot_of(work, thing) : Foot{});
        if (sound && feet[t].outline(0.05).size() < 3) feet[t] = Foot{};
        if (!feet[t].sound()) {
            work.fault(FaultKind::input, thing.id, "shape", "Thing " + thing.id + " needs a radius, a box or a closed line of 3 to 2000 points, a place near the area, and distances that are numbers.", {});
            continue;
        }
        for (std::uint32_t a = 0; a < work.arms.size(); ++a) {
            const ArmLine& line = work.arms[a];
            const Near near = line.nearest(feet[t].at);
            if (near.beyond) continue;
            V2 along;
            (void)line.at(near.metre, &along);
            const Stand s{t, a, near.metre, near.sideways, feet[t].extent(left_of(along)), feet[t].extent(along), line.half_at(kLeft, near) + line.half_at(kRight, near)};
            if (near.distance < line.half_at(near.sideways >= 0 ? kLeft : kRight, near) + s.across + thing.clear) stands.push_back(s);
        }
    }
    // One greatest and one least shift per point and side, whatever the number of things.
    std::vector<std::array<std::vector<double>, 2>> out(work.arms.size()), in_by(work.arms.size());
    for (std::size_t a = 0; a < work.arms.size(); ++a)
        for (std::size_t side = 0; side < 2; ++side) out[a][side].assign(work.arms[a].size(), 0.0), in_by[a][side].assign(work.arms[a].size(), 0.0);
    std::vector<RoadAnswer> chosen(in.things.size(), RoadAnswer::Stand);
    std::vector<double> priority(in.things.size(), std::numeric_limits<double>::max());
    for (Stand& s : stands) {
        const Thing& thing = in.things[s.thing];
        ArmLine& line = work.arms[s.arm];
        const Near near = line.nearest(feet[s.thing].at);
        const double need = s.across + thing.clear;
        const std::array<double, 2> edge{line.half_at(kLeft, near), line.half_at(kRight, near)}, off{s.sideways, -s.sideways};
        const std::size_t own = s.sideways >= 0 ? kLeft : kRight, other = 1 - own;
        RoadAnswer answer = thing.answer;
        // a thing in a parking strip stands in the strip and moves no edge on that side
        const bool parked = std::any_of(line.arm->strips.begin(), line.arm->strips.end(), [&](const ArmStrip& p) {
            return p.strip == SurfaceStrip::parking && s.metre > p.from - line.first && s.metre < p.to - line.first && s.sideways > p.right - s.across && s.sideways < p.left + s.across;
        });
        if (answer == RoadAnswer::Auto) {
            const double room = edge[other] + off[own] - need;
            const bool at_edge = edge[own] - off[own] - need <= 1.2;
            if (thing.building) answer = RoadAnswer::StepBack;
            else if (parked || !at_edge || room < 2.0 * thing.lane - 0.8) answer = RoadAnswer::Island;
            else answer = room >= 2.0 * thing.lane ? RoadAnswer::Round : RoadAnswer::Narrow;
            if (answer == RoadAnswer::Round && round != answer && (only == s.thing || only == in.things.size())) {
                answer = round;
                work.fault(FaultKind::answer, thing.id, "needs.answer", "The round kerb of " + thing.id + " on " +
                           line.arm->id + " could not join the outline. The road uses " + std::string(answer_name(answer)) + ".",
                           feet[s.thing].at, static_cast<std::int32_t>(s.arm), -1, 0, Level::warning);
            }
        }
        s.answer = answer;
        const double station = line.first + s.metre;
        const bool inside_bay = parked && std::any_of(line.arm->strips.begin(), line.arm->strips.end(), [&](const ArmStrip& p) {
            return p.strip == SurfaceStrip::parking && station - s.along >= p.from && station + s.along <= p.to &&
                   s.sideways - s.across >= p.right && s.sideways + s.across <= p.left;
        });
        s.in_lane = !inside_bay && off[own] < edge[own] + s.across;
        if (near.distance < priority[s.thing]) priority[s.thing] = near.distance, chosen[s.thing] = answer;
        if (answer == RoadAnswer::Round || answer == RoadAnswer::Stand) continue;
        const double flat = std::max(0.0, s.along - 1.0);
        for (std::size_t i = 0; i < line.size(); ++i) {
            const double far = std::max(0.0, line.apart(line.metre[i], s.metre) - flat);
            const double run = 1.0 - smooth(3.0, kRun, far);
            const auto push = [&](std::size_t side, double by, double k) {
                double& v = out[s.arm][side][i];
                v = std::max(v, k * std::max(0.0, by));
            };
            if (answer == RoadAnswer::Island) {
                for (const std::size_t side : {kLeft, kRight})
                    if (!parked || side == other) push(side, off[side] + need + thing.lane - edge[side], run);
            } else if (answer == RoadAnswer::Split) {
                const double after = 1.0 - smooth(kRun, 2.0 * kRun - 3.0, far);
                for (const std::size_t side : {kLeft, kRight}) push(side, off[side] + need * run + thing.lane - edge[side], after);
            } else {
                const double step = edge[own] - (off[own] - need);
                in_by[s.arm][own][i] = std::min(in_by[s.arm][own][i], -run * std::max(0.0, step));
                if (answer == RoadAnswer::StepBack) push(other, step, run);
            }
        }
    }
    // An edge that goes out stops at a measured width and before another thing beside the road.
    work.stopped.resize(work.arms.size());
    for (std::uint32_t a = 0; a < work.arms.size(); ++a) {
        ArmLine& line = work.arms[a];
        for (std::size_t side = 0; side < 2; ++side) {
            std::vector<double>& v = out[a][side];
            std::vector<std::int32_t>& stopped = work.stopped[a][side];
            stopped.assign(line.size(), -1);
            for (std::size_t i = 0; i < line.size(); ++i)
                if (line.held[side][i] && v[i] > 0) v[i] = 0, stopped[i] = kMeasured;
            for (std::size_t t = 0; t < in.things.size(); ++t) {
                if (!feet[t].sound()) continue;
                const Near near = line.nearest(feet[t].at);
                const double off = side == kLeft ? near.sideways : -near.sideways, edge = line.half_at(side, near);
                if (near.beyond || off < edge || off > edge + 30.0) continue;
                V2 along;
                (void)line.at(near.metre, &along);
                const double room = off - feet[t].extent(left_of(along)) - in.things[t].clear - edge;
                if (room <= 0) continue;
                const double flat = feet[t].extent(along) + 1.0;
                for (std::size_t i = 0; i < line.size(); ++i)
                    if (const double most = room + 0.25 * std::max(0.0, line.apart(line.metre[i], near.metre) - flat); most < v[i]) v[i] = most, stopped[i] = static_cast<std::int32_t>(t);
            }
            for (std::size_t i = 0; i < line.size(); ++i) line.half[side][i] += in_by[a][side][i] < 0 ? in_by[a][side][i] : v[i];
        }
    }
    for (std::size_t t = 0; t < in.things.size(); ++t) (*work.answers)[t].done = chosen[t];
    // What is cut out of the road; islands no car passes between grow together.
    std::vector<std::uint32_t> whole;
    std::vector<Ring> grown(in.things.size());
    for (std::uint32_t t = 0; t < in.things.size(); ++t) {
        if (!feet[t].sound() || in.things[t].answer == RoadAnswer::Stand ||
            (round == RoadAnswer::Stand && chosen[t] == RoadAnswer::Stand && priority[t] < std::numeric_limits<double>::max())) continue;
        grown[t] = feet[t].outline(in.things[t].clear + 0.006);
        work.cut_out.push_back(grown[t]);
        if (chosen[t] == RoadAnswer::Island || chosen[t] == RoadAnswer::Split) whole.push_back(t);
        if (chosen[t] != RoadAnswer::Split) continue;
        for (const Stand& s : stands) {
            if (s.thing != t || s.answer != RoadAnswer::Split) continue;
            const ArmLine& line = work.arms[s.arm];
            const double flat = std::max(0.0, s.along - 1.0), need = s.across + in.things[t].clear;
            std::array<std::vector<Pt>, 2> edges;
            for (int i = -14; i <= 14; ++i) {
                const double d = static_cast<double>(i) * (kRun + flat) / 14.0;
                if (!line.ring && (s.metre + d < 0 || s.metre + d > line.length)) continue;
                V2 along;
                const V2 c = line.at(s.metre + d, &along) + left_of(along) * s.sideways;
                const double w = std::max(0.45, need * (1.0 - smooth(3.0, kRun, std::max(0.0, std::fabs(d) - flat))));
                edges[0].push_back(to_pt(c + left_of(along) * w));
                edges[1].push_back(to_pt(c - left_of(along) * w));
            }
            if (edges[0].size() < 2) continue;
            Ring lens = edges[1];
            lens.insert(lens.end(), edges[0].rbegin(), edges[0].rend());
            work.cut_out.push_back(std::move(lens));
        }
    }
    for (std::size_t i = 0; i < whole.size(); ++i)
        for (std::size_t k = 0; k < i; ++k) {
            const Ring &a = grown[whole[i]], &b = grown[whole[k]];
            const V2 between = feet[whole[i]].at - feet[whole[k]].at;
            const double lane = std::min(in.things[whole[i]].lane, in.things[whole[k]].lane);
            const double gap = length(between) - feet[whole[i]].extent(unit(between)) - feet[whole[k]].extent(unit(between)) - in.things[whole[i]].clear - in.things[whole[k]].clear;
            if (gap >= 5.0) continue;
            bool lengthwise = false;
            for (const Stand& s : stands)
                if (s.thing == whole[i]) {
                    V2 along;
                    (void)work.arms[s.arm].at(s.metre, &along);
                    lengthwise = lengthwise || std::fabs(dot(unit(between), along)) > 0.9;
                }
            if (gap >= lane && !lengthwise) continue;
            std::vector<Pt> points = a;
            points.insert(points.end(), b.begin(), b.end());
            work.cut_out.push_back(hull(std::move(points)));
        }
}

double ArmLine::kerb_at(std::size_t side, double m) const noexcept {
    double low = arm->kerb, high = arm->kerb;
    for (const KerbHeight& k : kerbs) {
        if (k.left != (side == kLeft)) continue;
        const double h = arm->kerb + (k.height - arm->kerb) * std::clamp(1.0 - std::max(k.from - m, m - k.to) / k.run, 0.0, 1.0);
        low = std::min(low, h), high = std::max(high, h);
    }
    return low < arm->kerb ? low : high;
}

bool ArmLine::has_walk(std::size_t side) const noexcept {
    return std::any_of(walk_at[side].begin(), walk_at[side].end(), [](double w) { return w > 0; });
}

void fit_models(Work& work) {
    for (ArmLine& line : work.arms)
        for (const std::optional<Model>& m : line.model) {
            if (!m) continue;
            for (std::size_t i = 0; i < line.size(); ++i) {
                const bool behind = m->row == 1 ? i == 0 : i == line.size() - 1;
                const double part = behind ? 1.0 : 1.0 - smooth(0, m->run, std::fabs(line.metre[i] - line.metre[m->row]));
                for (const std::size_t side : {kLeft, kRight}) {
                    const double way = side == kLeft ? 1.0 : -1.0;
                    line.half[side][i] += (m->edge[side] * way - line.half[side][i]) * part;
                    const double walk = (m->walk[side] - m->edge[side]) * way - std::max(kKerbWidth, (m->kerb[side] - m->edge[side]) * way);
                    line.walk_at[side][i] += (std::max(0.0, walk) - line.walk_at[side][i]) * part;
                }
            }
        }
}

void measure_things(Work& work) {
    const Junction& in = *work.in;
    const SegmentGrid grid(work.outline.road);
    for (std::uint32_t t = 0; t < in.things.size(); ++t) {
        const Thing& thing = in.things[t];
        const Foot& foot = work.feet[t];
        ThingAnswer& answer = (*work.answers)[t];
        if (!foot.sound()) continue;
        const std::vector<V2> corners = foot.corners();
        const double reach = foot.radius + (foot.across + foot.along) * 0.5 + thing.clear + 1.0;
        double least = reach;
        grid.near(foot.at, reach, [&](const SegmentGrid::Segment& s) {
            const V2 a = to_v(s.a), b = to_v(s.b);
            if (corners.empty()) least = std::min(least, distance(foot.at, a, b) - foot.radius);
            for (std::size_t i = 0; i < corners.size(); ++i) {
                const V2 p = corners[i], q = corners[(i + 1) % corners.size()];
                least = std::min({least, distance(p, a, b), distance(q, a, b), distance(a, p, q), distance(b, p, q)});
            }
        });
        const bool on_road = inside(work.outline.road, to_pt(foot.probe()));
        answer.clear = on_road ? 0.0 : std::max(0.0, least);
        if (answer.done != RoadAnswer::Stand && answer.clear < thing.clear - 0.01)
            work.fault(FaultKind::too_close, thing.id, "needs.clear", "Thing " + thing.id + " has " + in_metres(answer.clear) + " to the carriageway, less than the " + in_metres(thing.clear) + " it asks for.",
                       foot.at, -1, -1, answer.clear);
        bool measured = false;
        for (const Stand& s : work.stands) {
            const ArmLine& line = work.arms[s.arm];
            if (s.thing != t || std::fabs(s.sideways) >= s.width * 0.5) continue;
            if (s.answer == RoadAnswer::Stand) {
                work.fault(FaultKind::no_lane, thing.id, "needs.answer", "Thing " + thing.id + " stands in the carriageway of arm " + line.arm->id + ".", foot.at, static_cast<std::int32_t>(s.arm), -1, 0,
                           Level::warning);
                continue;
            }
            // the free pieces of the line across the arm where the thing stands
            V2 along;
            const V2 c = line.at(s.metre, &along), across = left_of(along);
            // the lane begins at the edge of the island the thing shares with others
            double low = 0, high = 0;
            for (std::size_t r = 1; r < work.outline.road.size(); ++r) {
                if (!inside(work.outline.road[r], to_pt(foot.probe()))) continue;
                for (const Pt p : work.outline.road[r]) low = std::min(low, dot(to_v(p) - c, across)), high = std::max(high, dot(to_v(p) - c, across));
            }
            low = std::min(low - thing.lane - 1.0, -s.width * 0.5 - thing.lane - 6.0);
            high = std::max(high + thing.lane + 1.0, s.width * 0.5 + thing.lane + 6.0);
            std::vector<double> cuts;
            for (const SegmentGrid::Segment& e : grid.segments()) {
                const double u = dot(to_v(e.a) - c, along), v = dot(to_v(e.b) - c, along);
                if ((u < 0) == (v < 0)) continue;
                cuts.push_back(dot(to_v(e.a) + (to_v(e.b) - to_v(e.a)) * (u / (u - v)) - c, across));
            }
            std::sort(cuts.begin(), cuts.end());
            double lane = 0;
            for (std::size_t i = 0; i + 1 < cuts.size(); i += 2) lane = std::max(lane, std::min(cuts[i + 1], high) - std::max(cuts[i], low));
            answer.lane = measured ? std::min(answer.lane, lane) : lane;
            measured = true;
            if (lane >= std::min(thing.lane, s.width) - 0.03) continue;
            std::string why;
            const std::uint32_t row = line.nearest(foot.at).index;
            for (const std::size_t side : {kLeft, kRight}) {
                const std::int32_t by = work.stopped[s.arm][side][row];
                if (by == -1) continue;
                why += why.empty() ? " The arm's " : " and its ";
                why += side == kLeft ? "left edge" : "right edge";
                why += by == kMeasured ? " keeps its measured width" : " stops before thing " + in.things[static_cast<std::size_t>(by)].id;
            }
            if (!why.empty()) why += ".";
            work.fault(FaultKind::no_lane, thing.id, "needs.lane",
                       "Beside thing " + thing.id + " arm " + line.arm->id + " keeps " + in_metres(lane) + ", less than the lane of " + in_metres(thing.lane) + " it asks for." + why, foot.at,
                       static_cast<std::int32_t>(s.arm), -1, lane);
        }
    }
}

}  // namespace jage::roads::area
JAGE_FP_STRICT_END

namespace jage::roads {

std::vector<XZ> Thing::outline(double gap) const {
    if (!(gap >= 0 && gap <= 70) || !std::isfinite(turn) || !(radius >= 0 && radius <= 100) ||
        !(box_across >= 0 && box_across <= 200 && box_along >= 0 && box_along <= 200) || line.size() > 2000) return {};
    for (const XZ p : line) if (!(std::abs(p.x) <= 200 && std::abs(p.z) <= 200)) return {};
    Thing local = *this;
    local.at = {};
    const auto foot = area::foot_of(area::Work{},local);
    std::vector<XZ> result;
    if (!foot.sound()) return result;
    for (const auto& p : foot.outline(gap)) {
        const auto v = area::to_v(p);
        result.push_back({v.x,-v.y});
    }
    return result;
}

Arm ring_arm(std::string id, XZ centre, double radius, double width) {
    Arm arm;
    arm.id = std::move(id);
    arm.ring = true;
    if (!std::isfinite(radius) || !std::isfinite(width) || radius <= 0 || width <= 0 || radius > area::kMostExtent) return arm;
    const double outer = radius + width * 0.5, chord = std::min(1.5, std::sqrt(8.0 * 0.01 * outer) * radius / std::max(outer, 0.01));
    const int n = std::max(16, core::saturate_cast<int>(std::ceil(2.0 * std::numbers::pi * radius / std::max(chord, 0.05))));
    for (int i = 0; i < n; ++i) {
        double s = 0, c = 0;
        const double turn = 2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(n);
        core::detmath::sincos(turn, s, c);
        arm.points.push_back({turn * radius, {centre.x + radius * c, centre.z - radius * s}, {-s, -c}, width * 0.5, width * 0.5});
    }
    return arm;
}

}  // namespace jage::roads
