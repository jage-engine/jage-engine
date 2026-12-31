// Lines inside the carriageway: strips along an arm and what things leave of them, named fields, and the edges of crossings.
#include "junction_area.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::area {
namespace {

// A line that runs along the kerb lies this far behind it, so it leaves no sliver in the road.
constexpr double kBehind = 0.07;

[[nodiscard]] bool names_road(SurfaceStrip s) noexcept { return s == SurfaceStrip::lane || s == SurfaceStrip::parking || s == SurfaceStrip::cycle; }

// The pieces of a strip that no thing takes, from metre to metre.
[[nodiscard]] std::vector<std::array<double, 2>> free_parts(const Work& work, std::uint32_t a, const ArmStrip& strip, double from, double to) {
    std::vector<std::array<double, 2>> taken, out;
    for (const Stand& s : work.stands) {
        if (s.arm != a) continue;
        const double clear = work.in->things[s.thing].clear, side = s.across + clear, by = s.along + clear;
        if (s.sideways + side > strip.right && s.sideways - side < strip.left) taken.push_back({s.metre - by, s.metre + by});
    }
    std::sort(taken.begin(), taken.end());
    double at = from;
    for (const auto& [low, high] : taken) {
        if (low > at) out.push_back({at, std::min(low, to)});
        at = std::max(at, high);
        if (at >= to) break;
    }
    if (at < to) out.push_back({at, to});
    std::erase_if(out, [](const std::array<double, 2>& p) { return p[1] - p[0] < 0.05; });
    return out;
}

void lay_strip(const Work& work, std::uint32_t a, const ArmStrip& strip, double from, double to, Rings& out) {
    const ArmLine& line = work.arms[a];
    std::vector<double> metres{from};
    for (const double m : line.metre)
        if (m > from + 0.02 && m < to - 0.02) metres.push_back(m);
    metres.push_back(to);
    Ring right, left;
    for (const double m : metres) {
        V2 along;
        const V2 c = line.at(m, &along);
        const Near near = line.nearest(c);
        const double most = line.half_at(kLeft, near), least = -line.half_at(kRight, near);
        const auto edge = [&](double v) { return v > most - 0.1 ? most + kBehind : v < least + 0.1 ? least - kBehind : v; };
        const double r = edge(strip.right), l = edge(strip.left);
        if (l - r < 0.1) continue;
        right.push_back(to_pt(c + left_of(along) * r));
        left.push_back(to_pt(c + left_of(along) * l));
    }
    if (right.size() < 2) return;
    right.insert(right.end(), left.rbegin(), left.rend());
    out.push_back(std::move(right));
}

}  // namespace

double kerb_height(const Work& work, V2 p) {
    double sum = 0, height = 0;
    for (const ArmLine& line : work.arms) {
        const Near near = line.nearest(p);
        const double q = line.outside(near);
        if (q > 14.0) continue;
        const std::size_t side = near.sideways >= 0 ? kLeft : kRight;
        const double part = 1.0 / (std::max(q, 0.0) * std::max(q, 0.0) + 1e-4);
        sum += part;
        height += part * (q < -0.3 ? line.arm->kerb : line.kerb_at(side, near.metre));
    }
    return lowered(work, p, sum > 0 ? height / sum : 0.12);
}

double lowered(const Work& work, V2 p, double height) {
    for (const Crossing& c : work.in->crossings) {
        if (!usable(work, c)) continue;
        double off = 1e30;
        for (std::size_t i = 0; i + 1 < c.line.size(); ++i) {
            const V2 a = work.local(c.line[i]), b = work.local(c.line[i + 1]), d = unit(b - a);
            const double along = dot(p - a, d), beyond = std::max({0.0, -along, along - length(b - a)});
            off = std::min(off, std::max(std::fabs(cross(d, p - a)) - c.width * 0.5, beyond));
        }
        height += std::min(0.0, c.kerb - height) * std::clamp(1.0 - std::max(off, 0.0) / c.run, 0.0, 1.0);
    }
    return height;
}

bool mark_strips(Work& work) {
    const Junction& in = *work.in;
    std::vector<Marking> passages = std::move(work.markings);
    work.markings.clear();
    for (const Field& field : in.fields) {
        if ((field.use != FieldUse::parking && field.use != FieldUse::lane && field.use != FieldUse::cycle) || !usable(work, field)) continue;
        Marking m;
        m.strip = field.use == FieldUse::parking ? SurfaceStrip::parking : field.use == FieldUse::lane ? SurfaceStrip::lane : SurfaceStrip::cycle;
        if (!field_rings(work, field, m.rings)) return false;
        work.markings.push_back(std::move(m));
    }
    for (std::uint32_t a = 0; a < work.arms.size(); ++a) {
        const ArmLine& line = work.arms[a];
        for (std::uint32_t k = 0; k < line.arm->strips.size(); ++k) {
            const ArmStrip& strip = line.arm->strips[k];
            const double first = line.arm->points.front().metre - 0.001, last = line.arm->points.back().metre + 0.001;
            if (!names_road(strip.strip) || !(strip.from < strip.to) || !(strip.right < strip.left) || !(strip.from >= first) || !(strip.to <= last) || !std::isfinite(strip.right) || !std::isfinite(strip.left)) {
                work.fault(FaultKind::input, strip.id, "strips", "Strip " + strip.id + " of arm " + line.arm->id + " needs from before to on the arm, right before left, and to be a lane, parking or a cycle strip.",
                           line.centre.front(), static_cast<std::int32_t>(a));
                continue;
            }
            // the part of the strip in the area, half a metre longer where the arm goes on
            double low = -1e30, high = 1e30;
            for (const Cut& cut : work.cuts)
                if (cut.arm == a) (cut.to_end ? high : low) = line.metre[cut.index] + (cut.to_end ? 0.5 : -0.5);
            Marking m;
            m.strip = strip.strip;
            for (const auto& [from, to] : free_parts(work, a, strip, strip.from - line.first, strip.to - line.first)) {
                work.bays.push_back({a, k, from + line.first, to + line.first});
                if (std::min(to, high) - std::max(from, low) > 0.05) lay_strip(work, a, strip, std::max(from, low), std::min(to, high), m.rings);
            }
            if (!m.rings.empty()) work.markings.push_back(std::move(m));
        }
    }
    for (Marking& m : passages) work.markings.push_back(std::move(m));
    for (Marking& m : work.markings) {
        snap_points(m.rings, work.outline.road, 2.0);
        take_points(m.rings, work.outline.road, 1.6 * kStep);
        for (const Ring& ring : m.rings)
            for (std::size_t i = 0; i < ring.size(); ++i) {
                const Pt p = ring[i], q = ring[(i + 1) % ring.size()];
                if (!(p == q)) work.marks.push_back({p, q});
            }
    }
    for (const Field& field : in.fields) {
        if (field.use != FieldUse::deck || !usable(work, field)) continue;
        Rings rings;
        if (!field_rings(work, field, rings)) return false;
        for (const Ring& ring : rings)
            for (std::size_t i = 0; i < ring.size(); ++i) work.marks.push_back({ring[i], ring[(i + 1) % ring.size()]});
        work.decks.insert(work.decks.end(), rings.begin(), rings.end());
    }
    // kerbs change their height at a crossing's edge and at the end of its run
    for (const Crossing& c : in.crossings) {
        if (!usable(work, c)) continue;
        for (const double more : {0.0, c.run}) {
            Rings rings;
            if (!crossing_ring(work, c, more, rings)) return false;
            for (const Ring& ring : rings)
                for (std::size_t i = 0; i < ring.size(); ++i) work.marks.push_back({ring[i], ring[(i + 1) % ring.size()]});
        }
    }
    return true;
}

}  // namespace jage::roads::area
JAGE_FP_STRICT_END
