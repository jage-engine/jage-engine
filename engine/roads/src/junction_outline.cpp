// One outline for all arms, its rounded corners, and kerb and walks as bands around it.
#include <limits>
#include <numbers>

#include "junction_area.hpp"
#include "jage/core/detmath.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::area {
namespace dm = core::detmath;
namespace {

constexpr double kNeck = 0.45, kStarts = 10.0, kWalkCorner = 1.0, kLeastHole = 0.35;

// The ground between two chains of an arm, one closed path as long as no span of it folds.
void add_band(const std::vector<Pt>& right, const std::vector<Pt>& left, bool ring, Rings& out) {
    const std::size_t n = right.size(), spans = ring ? n : n - 1;
    std::vector<char> sound(spans);
    bool all = true;
    for (std::size_t i = 0; i < spans; ++i) {
        const std::size_t k = (i + 1) % n;
        const std::int64_t a = turn(right[i], right[k], left[k]), b = turn(right[i], left[k], left[i]);
        sound[i] = a >= 0 && b >= 0 && a + b > 0;
        all = all && sound[i];
    }
    if (ring && all) {
        out.push_back(right);
        out.emplace_back(left.rbegin(), left.rend());
        return;
    }
    for (std::size_t i = 0; i < spans;) {
        if (!sound[i]) {
            Ring quad = hull({right[i], right[(i + 1) % n], left[(i + 1) % n], left[i]});
            if (quad.size() >= 3) out.push_back(std::move(quad));
            ++i;
            continue;
        }
        std::size_t end = i;
        while (end < spans && sound[end]) ++end;
        Ring path;
        for (std::size_t k = i; k <= end; ++k) path.push_back(right[k % n]);
        for (std::size_t k = end + 1; k-- > i;) path.push_back(left[k % n]);
        out.push_back(std::move(path));
        i = end;
    }
}

struct Joint {
    std::uint32_t arm;
    bool end;
    double angle;
};

// Arms that end in one point leave a notch on the outer side of a bend: a fan from edge to edge fills it.
void add_fans(const Work& work, Rings& road, Rings& walks) {
    std::vector<Joint> joints;
    for (std::uint32_t a = 0; a < work.arms.size(); ++a) {
        const ArmLine& line = work.arms[a];
        if (line.ring) continue;
        for (const bool end : {false, true}) {
            if (line.open[end]) continue;
            const V2 d = end ? line.along.back() * -1.0 : line.along.front();
            joints.push_back({a, end, dm::atan2(d.y, d.x)});
        }
    }
    const auto place = [&](const Joint& j) { return j.end ? work.arms[j.arm].centre.back() : work.arms[j.arm].centre.front(); };
    std::vector<char> done(joints.size(), 0);
    for (std::size_t i = 0; i < joints.size(); ++i) {
        if (done[i]) continue;
        std::vector<Joint> here;
        for (std::size_t k = i; k < joints.size(); ++k)
            if (!done[k] && length(place(joints[k]) - place(joints[i])) < 0.02) done[k] = 1, here.push_back(joints[k]);
        if (here.size() < 2) continue;
        std::stable_sort(here.begin(), here.end(), [](const Joint& a, const Joint& b) { return a.angle < b.angle; });
        for (std::size_t k = 0; k < here.size(); ++k) {
            const Joint &a = here[k], &b = here[(k + 1) % here.size()];
            double gap = b.angle - a.angle;
            if (k + 1 == here.size()) gap += 2.0 * std::numbers::pi;
            if (gap < std::numbers::pi - 0.01) continue;
            const ArmLine &la = work.arms[a.arm], &lb = work.arms[b.arm];
            const std::size_t sa = a.end ? kRight : kLeft, sb = b.end ? kLeft : kRight, ia = a.end ? la.size() - 1 : 0, ib = b.end ? lb.size() - 1 : 0;
            const V2 centre = place(a), from = la.left[ia] * (sa == kLeft ? 1.0 : -1.0);
            const auto fan = [&](const std::vector<Pt>& ca, const std::vector<Pt>& cb, double ra, double rb, Rings& out) {
                std::vector<V2> points;
                arc(centre, from, ra, rb, std::max(0.0, gap - std::numbers::pi), points);
                Ring path{la.middle[ia], ca[ia]};
                for (std::size_t p = 1; p + 1 < points.size(); ++p) path.push_back(to_pt(points[p]));
                path.push_back(cb[ib]);
                path.push_back(lb.middle[ib]);
                path.erase(std::unique(path.begin(), path.end()), path.end());
                if (path.size() >= 3 && ring_area(path) > 0) out.push_back(std::move(path));
            };
            const double ra = la.half[sa][ia], rb = lb.half[sb][ib];
            fan(la.front[sa], lb.front[sb], ra, rb, road);
            if (la.walk_at[sa][ia] > 0 || lb.walk_at[sb][ib] > 0)
                fan(la.walk[sa], lb.walk[sb], ra + kKerbWidth + la.walk_at[sa][ia], rb + kKerbWidth + lb.walk_at[sb][ib], walks);
        }
    }
}

// An arm that starts beside the others leaves a notch behind its blunt start: its edge runs back to their edge.
void run_back(Work& work, Rings& road, Rings& walks) {
    for (std::uint32_t a = 0; a < work.arms.size(); ++a) {
        const ArmLine& line = work.arms[a];
        for (const bool end : {false, true}) {
            if (line.ring || line.open[end]) continue;
            const std::size_t i = end ? line.size() - 1 : 0;
            const V2 back = line.along[i] * (end ? 1.0 : -1.0);
            for (const std::uint32_t side : {std::uint32_t{kLeft}, std::uint32_t{kRight}}) {
                const auto on_road = [&](V2 p) {
                    for (std::uint32_t b = 0; b < work.arms.size(); ++b)
                        if (const Near near = work.arms[b].nearest(p); b != a && !near.beyond && work.arms[b].outside(near) <= 0) return true;
                    return false;
                };
                const V2 p = to_v(line.front[side][i]), wall = to_v(line.walk[side][i]);
                if (on_road(p)) continue;
                const double most = std::min(10.0, 2.0 * (line.half[kLeft][i] + line.half[kRight][i]));
                double far = 0.05;
                while (far <= most && !on_road(p + back * far)) far += 0.05;
                if (far > most) continue;
                const Pt meets = to_pt(p + back * far);
                Ring notch = hull({line.middle[i], line.front[side][i], meets});
                if (notch.size() < 3) continue;
                road.push_back(std::move(notch));
                work.vertices.try_emplace(pack(meets), ArmVertex{a, side, static_cast<std::uint32_t>(i)});
                if (line.walk_at[side][i] > 0) walks.push_back(hull({line.front[side][i], line.walk[side][i], to_pt(wall + back * far), meets}));
            }
        }
    }
}

// Which arm's edge a piece of the outline belongs to.
[[nodiscard]] ArmVertex edge_owner(const Work& work, Pt a, Pt b) {
    const auto at = [&](Pt p) {
        const auto it = work.vertices.find(pack(p));
        return it == work.vertices.end() ? ArmVertex{} : it->second;
    };
    const ArmVertex va = at(a), vb = at(b);
    const auto lies_on = [&](const ArmVertex& v, Pt other) {
        const ArmLine& line = work.arms[v.arm];
        const std::vector<Pt>& chain = line.front[v.side];
        const std::size_t n = chain.size();
        for (const std::size_t next : {(v.index + 1) % n, (v.index + n - 1) % n}) {
            if (!line.ring && (next > v.index ? next - v.index : v.index - next) != 1) continue;
            if (distance(to_v(other), to_v(chain[v.index]), to_v(chain[next])) < 2.0 * kStep) return true;
        }
        // an edge that was run back behind its arm's start
        const bool end = v.index + 1 == n;
        if (line.ring || (v.index != 0 && !end) || line.open[end]) return false;
        return distance(to_v(other), to_v(chain[v.index]), to_v(chain[v.index]) + line.along[v.index] * (end ? 12.0 : -12.0)) < 2.0 * kStep;
    };
    if (va.arm != kNone && lies_on(va, b)) return va;
    if (vb.arm != kNone && lies_on(vb, a)) return vb;
    for (std::uint32_t arm = 0; arm < work.arms.size(); ++arm)
        for (std::uint32_t side = 0; side < 2; ++side) {
            const std::vector<Pt>& chain = work.arms[arm].front[side];
            for (std::size_t i = 0; i < work.arms[arm].spans(); ++i) {
                const V2 p = to_v(chain[i]), q = to_v(chain[(i + 1) % chain.size()]);
                if (distance(to_v(a), p, q) < 2.0 * kStep && distance(to_v(b), p, q) < 2.0 * kStep) return {arm, side, static_cast<std::uint32_t>(i)};
            }
        }
    return {};
}

struct Chain {
    std::vector<V2> points;
    std::vector<std::size_t> edges;
};

// The outline from a corner on, one way or the other, for `reach` metres
[[nodiscard]] Chain chain_from(const Ring& ring, std::size_t at, bool forward, double reach) {
    Chain out;
    const std::size_t n = ring.size();
    out.points.push_back(to_v(ring[at]));
    double l = 0;
    for (std::size_t k = 0; k < n / 2 && l < reach; ++k) {
        const std::size_t next = forward ? (at + 1) % n : (at + n - 1) % n;
        out.edges.push_back(forward ? at : next);
        l += length(to_v(ring[next]) - to_v(ring[at]));
        out.points.push_back(to_v(ring[next]));
        at = next;
    }
    return out;
}

struct Touch {
    V2 centre, on_a, on_b;
    std::size_t edge_a = 0, edge_b = 0;
};

// The ball of radius r that lies in the corner and touches both chains
[[nodiscard]] bool fit_ball(const Chain& a, const Chain& b, double r, Touch& out) {
    const auto to_b = [&](V2 c, std::size_t& edge, double& t) {
        double best = std::numeric_limits<double>::max();
        for (std::size_t i = 0; i + 1 < b.points.size(); ++i) {
            double along = 0;
            const double d = distance(c, b.points[i], b.points[i + 1], &along);
            if (d < best) best = d, edge = i, t = along;
        }
        return best;
    };
    std::size_t edge = 0;
    double t = 0;
    V2 normal{};
    const auto take = [&](V2 on, V2 n, std::size_t k) {
        const V2 c = on + n * r;
        if (to_b(c, edge, t) < r - 0.002) return false;
        if (edge + 2 == b.points.size() && t >= 1) return false;
        for (std::size_t i = 0; i + 1 < a.points.size(); ++i)
            if (distance(c, a.points[i], a.points[i + 1]) < r - 0.02) return false;
        out = {c, on, b.points[edge] + (b.points[edge + 1] - b.points[edge]) * t, k, edge};
        return true;
    };
    for (std::size_t k = 0; k + 1 < a.points.size(); ++k) {
        const V2 p = a.points[k], q = a.points[k + 1], n = right_of(unit(q - p));
        if (k > 0 && to_b(p + n * r, edge, t) >= r) {
            // the ball turns round a point of the chain
            double lo = 0, hi = 1;
            for (int i = 0; i < 30; ++i) {
                const double m = (lo + hi) * 0.5;
                (to_b(p + unit(normal * (1.0 - m) + n * m) * r, edge, t) >= r ? hi : lo) = m;
            }
            return take(p, unit(normal * (1.0 - hi) + n * hi), k);
        }
        if (to_b(q + n * r, edge, t) >= r) {
            double lo = 0, hi = 1;
            for (int i = 0; i < 30; ++i) {
                const double m = (lo + hi) * 0.5;
                (to_b(p + (q - p) * m + n * r, edge, t) >= r ? hi : lo) = m;
            }
            return take(p + (q - p) * hi, n, k);
        }
        normal = n;
    }
    return false;
}

// Rounds every corner whose two edges are not one arm's own chain; `radius` answers for the arms on both sides.
template <typename F> [[nodiscard]] bool round_corners(Rings& rings, F&& radius, std::vector<Fillet>* fillets, bool by_owner, const Work& work) {
    struct Point {
        std::uint32_t ring;
        std::size_t edge;
        double along;
        Pt p;
    };
    struct Corner {
        std::size_t at;
        double turn;
        V2 before, after;
    };
    std::vector<Point> points;
    Rings pieces;
    for (std::uint32_t r = 0; r < rings.size(); ++r) {
        const Ring& ring = rings[r];
        const std::size_t n = ring.size();
        std::vector<Corner> corners;
        for (std::size_t i = 0; i < n; ++i) {
            const Pt p = ring[(i + n - 1) % n], v = ring[i], q = ring[(i + 1) % n];
            if (turn(p, v, q) >= 0) continue;
            const auto look = [&](bool forward) {
                const Chain c = chain_from(ring, i, forward, 0.3);
                return unit(c.points.back() - c.points.front());
            };
            const V2 after = look(true), before = look(false) * -1.0;
            const double by = -dm::atan2(cross(before, after), dot(before, after));
            if (by > 0.2 && by < 3.13) corners.push_back({i, by, before, after});
        }
        for (std::size_t c = 0; c < corners.size(); ++c) {
            const Corner& corner = corners[c];
            bool lesser = false;
            for (std::size_t o = 0; o < corners.size() && !lesser; ++o)
                if (o != c && length(to_v(ring[corners[o].at]) - to_v(ring[corner.at])) < 0.3) lesser = std::pair(corners[o].turn, c) > std::pair(corner.turn, o);
            if (lesser) continue;
            ArmVertex ahead, behind;
            if (by_owner) {
                ahead = edge_owner(work, ring[corner.at], ring[(corner.at + 1) % n]);
                behind = edge_owner(work, ring[(corner.at + n - 1) % n], ring[corner.at]);
                if (ahead.arm != kNone && ahead.arm == behind.arm && ahead.side == behind.side && work.vertices.contains(pack(ring[corner.at]))) continue;
            }
            const double half = dm::tan((std::numbers::pi - corner.turn) * 0.5);
            double want = std::max(kNeck, std::min(radius(behind.arm, ahead.arm, to_v(ring[corner.at])), kStarts * half));
            Touch touch;
            bool found = false;
            while (!found) {
                const double reach = std::min(3.0 * want / half + 4.0, kCornerRun);
                const Chain a = chain_from(ring, corner.at, true, reach), b = chain_from(ring, corner.at, false, reach);
                found = fit_ball(a, b, want, touch);
                if (found) {
                    const Pt on_a = to_pt(touch.on_a), on_b = to_pt(touch.on_b);
                    std::vector<V2> bow;
                    const V2 from = touch.on_b - touch.centre, to = touch.on_a - touch.centre;
                    arc(touch.centre, from, length(from), length(to), dm::atan2(cross(from, to), dot(from, to)), bow);
                    Fillet fillet;
                    fillet.points.push_back(on_b);
                    for (std::size_t k = 1; k + 1 < bow.size(); ++k) fillet.points.push_back(to_pt(bow[k]));
                    fillet.points.push_back(on_a);
                    Ring piece = fillet.points;
                    for (std::size_t k = touch.edge_a + 1; k-- > 0;) piece.push_back(to_pt(a.points[k]));
                    for (std::size_t k = 1; k <= touch.edge_b; ++k) piece.push_back(to_pt(b.points[k]));
                    piece.erase(std::unique(piece.begin(), piece.end()), piece.end());
                    Rings clean;
                    if (!clip(Op::unite, {piece}, {}, clean)) return false;
                    pieces.insert(pieces.end(), clean.begin(), clean.end());
                    points.push_back({r, a.edges[touch.edge_a], 0, on_a});
                    points.push_back({r, b.edges[touch.edge_b], 0, on_b});
                    fillet.arm = {behind.arm, ahead.arm};
                    fillet.side = {behind.side, ahead.side};
                    fillet.radius = want;
                    fillet.corner = to_v(ring[corner.at]);
                    for (std::size_t k = 0; k < 2; ++k)
                        if (fillet.arm[k] != kNone) fillet.metre[k] = work.arms[fillet.arm[k]].nearest(k == 0 ? touch.on_b : touch.on_a).metre;
                    if (fillets) fillets->push_back(std::move(fillet));
                } else if (want <= kNeck) {
                    break;
                } else {
                    want = std::max(kNeck, want * 0.75);
                }
            }
        }
    }
    if (pieces.empty()) return true;
    for (Point& p : points) {
        const Ring& ring = rings[p.ring];
        p.along = dot(to_v(p.p) - to_v(ring[p.edge]), to_v(ring[(p.edge + 1) % ring.size()]) - to_v(ring[p.edge]));
    }
    std::sort(points.begin(), points.end(), [](const Point& a, const Point& b) { return std::tie(a.ring, a.edge, a.along, a.p) < std::tie(b.ring, b.edge, b.along, b.p); });
    std::size_t at = 0;
    for (std::uint32_t r = 0; r < rings.size(); ++r) {
        Ring with;
        for (std::size_t i = 0; i < rings[r].size(); ++i) {
            with.push_back(rings[r][i]);
            for (; at < points.size() && points[at].ring == r && points[at].edge == i; ++at)
                if (with.back() != points[at].p && points[at].p != rings[r][(i + 1) % rings[r].size()]) with.push_back(points[at].p);
        }
        rings[r] = std::move(with);
    }
    return clip(Op::unite, rings, pieces, rings);
}

// A field's line as rings that turn left, its corners rounded.
// Cuts every island a crossing meets down to the carriageway; the pieces keep round ends.
[[nodiscard]] bool cut_islands(Work& work, const Crossing& crossing, Rings& road, Rings& holes) {
    Rings way;
    if (!crossing_ring(work, crossing, 0, way)) return false;
    // a thing keeps the ground it asks for
    Rings asked;
    for (std::size_t t = 0; t < work.feet.size(); ++t) {
        const Foot& foot = work.feet[t];
        if (!foot.sound()) continue;
        Ring ground = foot.outline(work.in->things[t].clear + 0.006);
        Rings left;
        if (!clip(Op::subtract, {ground}, way, left)) return false;
        double area = 0;
        for (const Ring& ring : left) area += ring_area(ring);
        if (ring_area(ground) - area < 0.001) continue;
        const std::string& thing = work.in->things[t].id;
        work.fault(FaultKind::too_close, crossing.id, "line", "Crossing " + crossing.id + " comes nearer to thing " + thing + " than the " + in_metres(work.in->things[t].clear) + " that asks for.", foot.at, -1, -1,
                   (ring_area(ground) - area));
        asked.push_back(std::move(ground));
    }
    if (!asked.empty() && !clip(Op::subtract, way, asked, way)) return false;
    Rings out{road[0]}, passage;
    for (std::size_t i = 1; i < road.size(); ++i) {
        const Ring& hole = road[i];
        const Ring island{hole.rbegin(), hole.rend()};
        Rings pieces, cut;
        if (!clip(Op::subtract, {island}, way, pieces)) return false;
        double left = 0;
        for (const Ring& ring : pieces) left += ring_area(ring);
        const double lost = ring_area(island) - left;
        if (lost < 0.001) {
            out.push_back(hole);
            continue;
        }
        if (std::any_of(work.dividers.begin(), work.dividers.end(), [&](const Ring& d) { return inside(island, d[0]) || inside(d, island[0]); })) {
            work.fault(FaultKind::step, crossing.id, "line", "Crossing " + crossing.id + " meets the wall between two arms of different height and does not cut it.", to_v(island[0]));
            out.push_back(hole);
            continue;
        }
        if (!clip(Op::subtract, {island}, pieces, cut)) return false;
        passage.insert(passage.end(), cut.begin(), cut.end());
        const double round = std::clamp(0.48 * lost / crossing.width, 0.1, 1.0);
        for (Ring& piece : pieces) {
            if (ring_area(piece) < 0) continue;
            Rings room;
            if (!grow({piece}, -kNeck, room)) return false;
            if (room.empty()) {
                if (ring_area(piece) > 0.02)
                    work.fault(FaultKind::cut_off, crossing.id, "line", "Beside crossing " + crossing.id + " a piece of an island narrower than " + in_metres(2.0 * kNeck) + " is left out.", to_v(piece[0]), -1, -1,
                               ring_area(piece), Level::warning);
                continue;
            }
            // only the corners at the cut are rounded, the island's own ends stay
            Rings core, soft, near, rest, whole;
            if (!grow({piece}, -round, core) || !grow(core, round, soft) || !crossing_ring(work, crossing, 1.5 * round, near) || !clip(Op::subtract, {piece}, near, rest)) return false;
            rest.insert(rest.end(), soft.begin(), soft.end());
            if (!clip(Op::unite, rest, {}, whole)) return false;
            keep_greatest(whole, nullptr);
            if (!whole.empty()) out.emplace_back(whole[0].rbegin(), whole[0].rend());
        }
    }
    if (passage.empty()) return true;
    if (!holes.empty() && !clip(Op::subtract, holes, way, holes)) return false;
    road = std::move(out);
    work.markings.push_back({std::move(passage), SurfaceStrip::passage});
    return true;
}

}  // namespace

bool field_rings(const Work& work, const Field& field, Rings& out) {
    Ring line;
    for (const XZ p : field.line) line.push_back(to_pt(work.local(p)));
    line.erase(std::unique(line.begin(), line.end()), line.end());
    if (line.size() < 3) return true;
    if (ring_area(line) < 0) std::reverse(line.begin(), line.end());
    if (!clip(Op::unite, {line}, {}, out)) return false;
    Rings less;
    if (field.round <= 0 || !grow(out, -field.round, less) || less.empty()) return true;
    return grow(less, field.round, out);
}

bool usable(const Work& work, const Field& field) {
    if (field.line.size() < 3 || field.line.size() > 20000 || !std::isfinite(field.round) || field.round < 0 || field.round > 100) return false;
    for (const XZ p : field.line)
        if (!std::isfinite(p.x) || !std::isfinite(p.z) || std::fabs(work.local(p).x) > 8000 || std::fabs(work.local(p).y) > 8000) return false;
    return true;
}

bool usable(const Work& work, const Crossing& c) {
    if (c.line.size() < 2 || c.line.size() > 1000 || !std::isfinite(c.width) || !std::isfinite(c.kerb) || !std::isfinite(c.run) || c.width < 0.5 || c.width > 50 || c.kerb < 0 || c.kerb > 0.3 || c.run < 0.05 ||
        c.run > 20)
        return false;
    for (std::size_t i = 0; i < c.line.size(); ++i) {
        const V2 p = work.local(c.line[i]);
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || std::fabs(p.x) > 8000 || std::fabs(p.y) > 8000 || (i > 0 && length(p - work.local(c.line[i - 1])) < 0.1)) return false;
    }
    return true;
}

bool crossing_ring(const Work& work, const Crossing& crossing, double more, Rings& out) {
    Rings parts;
    const double half = crossing.width * 0.5 + more;
    for (std::size_t i = 0; i + 1 < crossing.line.size(); ++i) {
        const V2 p = work.local(crossing.line[i]), q = work.local(crossing.line[i + 1]), side = left_of(unit(q - p)) * half;
        parts.push_back({to_pt(p - side), to_pt(q - side), to_pt(q + side), to_pt(p + side)});
        if (i > 0) parts.push_back(circle(p, half));
    }
    return clip(Op::unite, parts, {}, out);
}

double pair_radius(const Junction& in, std::uint32_t a, std::uint32_t b) {
    for (const CornerRadius& c : in.corners)
        if ((c.first == a && c.second == b) || (c.first == b && c.second == a)) return c.radius;
    return in.corner_radius;
}

bool draw_road(Work& work) {
    const Junction& in = *work.in;
    Rings road;
    for (std::uint32_t a = 0; a < work.arms.size(); ++a) {
        ArmLine& line = work.arms[a];
        const std::size_t n = line.size();
        for (std::size_t i = 0; i < n; ++i) {
            line.middle.push_back(to_pt(line.centre[i]));
            for (std::size_t side = 0; side < 2; ++side) {
                const V2 out = line.left[i] * (side == kLeft ? 1.0 : -1.0);
                const double e = line.half[side][i], w = line.walk_at[side][i];
                line.front[side].push_back(to_pt(line.centre[i] + out * e));
                line.back[side].push_back(to_pt(line.centre[i] + out * (e + kKerbWidth)));
                line.walk[side].push_back(w > 0 ? to_pt(line.centre[i] + out * (e + kKerbWidth + w)) : line.back[side].back());
            }
        }
        // The model's road and walk take the place of the row at its edge and of the one behind. A model without a kerb's top
        // gets one here, or the bands would pinch; the cut puts the real points in.
        for (const std::optional<Model>& m : line.model) {
            if (!m) continue;
            const std::size_t behind = m->row == 1 ? 0 : n - 1;
            const V2 by = line.centre[behind] - line.centre[m->row];
            for (const std::size_t side : {kLeft, kRight}) {
                std::array<Pt, 3> own{m->points[m->front[side]], m->points[m->back[side]], side == kLeft ? m->points.back() : m->points.front()};
                const V2 out = line.left[m->row] * (side == kLeft ? 1.0 : -1.0);
                if (std::fabs(m->kerb[side] - m->edge[side]) < 0.05) own[1] = to_pt(to_v(own[0]) + out * kKerbWidth);
                if (dot(to_v(own[2]) - to_v(own[1]), out) < 0.05) own[2] = own[1];
                line.front[side][m->row] = own[0], line.front[side][behind] = to_pt(to_v(own[0]) + by);
                line.back[side][m->row] = own[1], line.back[side][behind] = to_pt(to_v(own[1]) + by);
                line.walk[side][m->row] = own[2], line.walk[side][behind] = to_pt(to_v(own[2]) + by);
            }
        }
        for (std::size_t i = 0; i < n; ++i)
            for (std::size_t side = 0; side < 2; ++side) work.vertices.try_emplace(pack(line.front[side][i]), ArmVertex{a, static_cast<std::uint32_t>(side), static_cast<std::uint32_t>(i)});
        const std::size_t before = road.size();
        add_band(line.front[kRight], line.front[kLeft], line.ring, road);
        // the middle point of an end that lies inside is a corner of the fan beside it
        if (!line.ring && road.size() > before) {
            Ring& first = road[before];
            if (first.front() == line.front[kRight].front() && first.back() == line.front[kLeft].front()) first.push_back(line.middle.front());
            Ring& last = road.back();
            const auto end = std::find(last.begin(), last.end(), line.front[kLeft].back());
            if (end != last.begin() && end != last.end() && *(end - 1) == line.front[kRight].back()) last.insert(end, line.middle.back());
        }
    }
    Rings walks;
    add_fans(work, road, walks);
    run_back(work, road, walks);
    Rings less, holes;
    for (const Field& field : in.fields) {
        if (!usable(work, field)) {
            work.fault(FaultKind::input, field.id, "line", "Field " + field.id + " needs 3 to 20000 points near the area that are numbers, and a rounding of 0 to 100 m.", {});
            continue;
        }
        Rings rings;
        if (!field_rings(work, field, rings)) return false;
        if (field.use == FieldUse::road || field.use == FieldUse::parking) road.insert(road.end(), rings.begin(), rings.end());
        if (field.use == FieldUse::island || field.use == FieldUse::green || field.use == FieldUse::water) less.insert(less.end(), rings.begin(), rings.end());
        if (field.use == FieldUse::green || field.use == FieldUse::water) holes.insert(holes.end(), rings.begin(), rings.end());
    }
    if (!(work.dividers.empty() ? clip(Op::unite, road, {}, road) : clip(Op::subtract, road, work.dividers, road))) return false;
    // points where two arms cross split an arm's edge; the corner rule needs them on both
    Outline& outline = work.outline;
    const auto radius = [&](std::uint32_t a, std::uint32_t b, V2 at) {
        if (a == kNone || b == kNone) return 0.5;
        double most = pair_radius(in, a, b);
        for (const Parting& p : work.partings)
            if (std::minmax(p.a, p.b) == std::minmax(a, b) && length(p.corner - at) < 12.0) most = std::min(most, p.radius);
        return most;
    };
    if (!round_corners(road, radius, &outline.fillets, true, work)) return false;
    if (!close_narrow(road, kNeck, 0.02)) return false;
    for (const ArmLine& line : work.arms) {
        if (!line.ring) continue;
        Ring centre = line.front[kLeft];
        if (ring_area(centre) < 0) centre = {line.front[kRight].rbegin(), line.front[kRight].rend()};
        if (ring_area(centre) > std::numbers::pi) less.push_back(std::move(centre));
    }
    less.insert(less.end(), work.cut_out.begin(), work.cut_out.end());
    less.insert(less.end(), work.dividers.begin(), work.dividers.end());
    if (!less.empty() && !clip(Op::subtract, road, less, road)) return false;
    if (!open_narrow(road, kNeck, 0.08)) return false;
    drop_spikes(road);
    Rings cut;
    keep_greatest(road, &cut);
    for (const Ring& ring : cut)
        if (ring_area(ring) > 1.0)
            work.fault(FaultKind::cut_off, "", "ways", "A piece of the carriageway is cut off from the rest and left out.", to_v(ring[0]), -1, -1, ring_area(ring));
    if (road.empty()) return false;
    // an island needs room for two kerbs
    Rings kept{road[0]};
    for (std::size_t i = 1; i < road.size(); ++i) {
        const Ring& hole = road[i];
        bool keep = -ring_area(hole) > 60.0;
        for (const Ring& ring : less) keep = keep || inside(hole, ring[0]) || inside(ring, hole[0]);
        if (!keep) {
            Rings turned{{hole.rbegin(), hole.rend()}}, rest;
            if (!grow(turned, -kLeastHole, rest)) return false;
            keep = !rest.empty();
        }
        if (keep) kept.push_back(hole);
    }
    for (const Crossing& crossing : in.crossings) {
        if (!usable(work, crossing)) {
            work.fault(FaultKind::input, crossing.id, "line", "Crossing " + crossing.id + " needs a line of 2 to 1000 points, a width of 0.50 m to 50 m, a kerb of 0 to 0.30 m and a run of 0.05 m to 20 m.", {});
            continue;
        }
        if (crossing.cut && !cut_islands(work, crossing, kept, holes)) return false;
    }
    outline.road = std::move(kept);
    outline.all = std::move(walks);
    outline.holes = std::move(holes);
    return true;
}

bool draw_bands(Work& work) {
    const Junction& in = *work.in;
    Outline& outline = work.outline;
    Rings raw;
    const auto owner = [&](Pt p) {
        const auto it = work.vertices.find(pack(p));
        return it == work.vertices.end() ? ArmVertex{} : it->second;
    };
    const auto on_chain = [&](const ArmVertex& a, const ArmVertex& b) {
        if (a.arm == kNone || a.arm != b.arm || a.side != b.side) return false;
        const std::uint32_t d = a.index > b.index ? a.index - b.index : b.index - a.index;
        return d == 1 || (work.arms[a.arm].ring && d + 1 == work.arms[a.arm].size());
    };
    // Along an arm's own edge the kerb's back is the arm's own too, elsewhere it is the edge moved outward.
    for (const Ring& ring : outline.road) {
        const std::size_t n = ring.size();
        Ring path;
        std::vector<V2> fan;
        for (std::size_t i = 0; i < n; ++i) {
            const Pt p = ring[(i + n - 1) % n], v = ring[i], q = ring[(i + 1) % n];
            const ArmVertex a = owner(p), b = owner(v), c = owner(q);
            if (on_chain(a, b) && on_chain(b, c)) {
                path.push_back(work.arms[b.arm].back[b.side][b.index]);
                continue;
            }
            const V2 d0 = unit(to_v(v) - to_v(p)), d1 = unit(to_v(q) - to_v(v)), m0 = right_of(d0) * kKerbWidth, m1 = right_of(d1) * kKerbWidth;
            const double x = cross(d0, d1), y = dot(d0, d1), room = std::min(length(to_v(v) - to_v(p)), length(to_v(q) - to_v(v)));
            if (y > 0.965 && (x > 0 || kKerbWidth * -x < room)) {
                path.push_back(to_pt(to_v(v) + (m0 + m1) * (1.0 / (1.0 + y))));
            } else if (x > 0 || (x == 0 && y < 0)) {
                fan.clear();
                arc(to_v(v), m0, kKerbWidth, kKerbWidth, dm::atan2(x, y), fan);
                for (const V2 f : fan) path.push_back(to_pt(f));
            } else {
                path.push_back(to_pt(to_v(v) + m0));
                path.push_back(v);
                path.push_back(to_pt(to_v(v) + m1));
            }
        }
        raw.push_back(std::move(path));
    }
    if (!clip(Op::positive, raw, {}, outline.kerb)) return false;
    keep_greatest(outline.kerb, nullptr);
    Rings walks = std::move(outline.all);
    for (const ArmLine& line : work.arms) {
        if (line.has_walk(kLeft)) add_band(line.front[kLeft], line.walk[kLeft], line.ring, walks);
        if (line.has_walk(kRight)) add_band(line.walk[kRight], line.front[kRight], line.ring, walks);
    }
    // round a corner the walk runs evenly from one arm's width to the other's
    for (const Fillet& f : outline.fillets) {
        std::array<double, 2> width{};
        for (std::size_t k = 0; k < 2; ++k)
            if (f.arm[k] != kNone) width[k] = work.arms[f.arm[k]].walk_width[f.side[k]];
        if (width[0] <= 0 && width[1] <= 0) continue;
        const std::size_t spans = f.points.size() - 1;
        const auto at = [&](std::size_t i) {
            const double t = static_cast<double>(i) / static_cast<double>(spans), w = width[0] * (1.0 - t) + width[1] * t;
            return w > 0 ? std::min(kKerbWidth + w, f.radius * 0.95) : 0.0;
        };
        for (std::size_t i = 0; i < spans; ++i) {
            const V2 p = to_v(f.points[i]), q = to_v(f.points[i + 1]), n = right_of(unit(q - p));
            Ring quad = hull({f.points[i], f.points[i + 1], to_pt(q + n * at(i + 1)), to_pt(p + n * at(i))});
            if (quad.size() >= 3) walks.push_back(std::move(quad));
        }
    }
    walks.insert(walks.end(), work.dividers.begin(), work.dividers.end());
    // the island of a thing is paved whole; a greater one, as between two roads, keeps its ground
    for (std::size_t i = 1; i < outline.road.size(); ++i) {
        const Ring& hole = outline.road[i];
        double feet = 0;
        for (const Ring& foot : work.cut_out)
            if (inside(hole, foot[0])) feet += ring_area(foot);
        if (feet > 0 && -ring_area(hole) < 1.6 * feet + 2.0) walks.emplace_back(hole.rbegin(), hole.rend());
    }
    for (const Field& field : in.fields) {
        if ((field.use != FieldUse::island && field.use != FieldUse::pavement) || !usable(work, field)) continue;
        Rings rings;
        if (!field_rings(work, field, rings)) return false;
        walks.insert(walks.end(), rings.begin(), rings.end());
    }
    Rings all;
    if (!clip(Op::unite, outline.kerb, walks, all)) return false;
    const Rings no_owner;
    if (!round_corners(all, [](std::uint32_t, std::uint32_t, V2) { return kWalkCorner; }, nullptr, false, work)) return false;
    if (!close_narrow(all, 0.5, 0.02) || !open_narrow(all, 0.3, 0.05) || !close_narrow(all, 0.03, 0)) return false;
    // a hollow between a thing and its kerb is paved, a bed asked for stays
    std::erase_if(all, [](const Ring& ring) { return ring_area(ring) < 0 && ring_area(ring) > -2.0; });
    if (!outline.holes.empty() && !clip(Op::subtract, all, outline.holes, all)) return false;
    if (!clip(Op::unite, all, outline.kerb, all)) return false;
    keep_greatest(all, nullptr);
    std::erase_if(all, [](const Ring& ring) { return ring_area(ring) < 0 && ring_area(ring) > -0.5; });
    outline.all = std::move(all);
    snap_points(outline.all, outline.kerb, 2.0);
    drop_spikes(outline.all);
    take_points(outline.kerb, outline.all, 1.6 * kStep);
    take_points(outline.all, outline.kerb, 1.6 * kStep);
    return true;
}

bool cut_ends(Work& work) {
    Outline& outline = work.outline;
    const std::array<const Rings*, 3> bands{&outline.road, &outline.kerb, &outline.all};
    std::array<std::vector<Edge>, 3> edges;
    for (std::size_t b = 0; b < 3; ++b) edges[b] = sorted_edges(*bands[b]);
    Rings crossings;
    for (const Crossing& crossing : work.in->crossings) {
        Rings ring;
        if (!usable(work, crossing)) continue;
        if (!crossing_ring(work, crossing, crossing.run + 0.3, ring)) return false;
        crossings.insert(crossings.end(), ring.begin(), ring.end());
    }
    for (std::uint32_t a = 0; a < work.arms.size(); ++a) {
        const ArmLine& line = work.arms[a];
        if (line.ring) continue;
        const std::size_t n = line.size();
        std::size_t start = 0;
        const std::array<const std::array<std::vector<Pt>, 2>*, 3> chains{&line.front, &line.back, &line.walk};
        const auto alone = [&](std::size_t i) {
            for (std::size_t b = 0; b < 3; ++b)
                if (!has_edge(edges[b], (*chains[b])[kRight][i], (*chains[b])[kRight][i + 1]) || !has_edge(edges[b], (*chains[b])[kLeft][i + 1], (*chains[b])[kLeft][i])) return false;
            return true;
        };
        for (const bool to_end : {false, true}) {
            if (!line.open[to_end]) continue;
            // from this row on nothing but the arm's own edges is left; the kerb turns round the very last one
            const std::size_t last = to_end ? n - 2 : 1;
            std::size_t at = last;
            while (to_end ? at > 0 && alone(at - 1) : at + 1 < n && alone(at)) at = to_end ? at - 1 : at + 1;
            for (std::size_t r = 1; r < outline.road.size(); ++r)
                for (const Pt p : outline.road[r]) {
                    const Near near = line.nearest(to_v(p));
                    if (near.beyond || near.distance > line.half_at(near.sideways >= 0 ? kLeft : kRight, near)) continue;
                    at = to_end ? std::max(at, std::size_t{near.index} + 2) : std::min(at, std::size_t{near.index});
                }
            for (const Ring& ring : crossings)
                for (std::size_t i = 0; i < n; ++i)
                    if (inside(ring, line.walk[kRight][i]) || inside(ring, line.front[kRight][i]) || inside(ring, line.middle[i]) || inside(ring, line.front[kLeft][i]) || inside(ring, line.walk[kLeft][i]))
                        at = to_end ? std::max(at, i + 1) : std::min(at, i > 0 ? i - 1 : 0);
            if (const std::optional<Model>& m = line.model[to_end]) {
                work.cuts.push_back({a, static_cast<std::uint32_t>(m->row), to_end});
                continue;
            }
            // at least one span stays in the area, so the cut never lies on an arm's own cap
            at = to_end ? std::max<std::size_t>(at, 1) : std::min(at, n - 2);
            // an arm that is alone all along keeps a piece in its middle
            if (!to_end && line.open[1] && at == n - 2) at = (n - 1) / 2;
            if (to_end && line.open[0]) at = std::max(at, start + 1);
            start = at;
            if (to_end ? at >= last : at <= last) {
                work.fault(FaultKind::not_alone, line.arm->id, to_end ? "to" : "from",
                           "Arm " + line.arm->id + " is not alone at its " + (to_end ? "end" : "start") + "; the area needs more of it.", to_end ? line.centre.back() : line.centre.front(),
                           static_cast<std::int32_t>(a));
                continue;
            }
            work.cuts.push_back({a, static_cast<std::uint32_t>(at), to_end});
        }
    }
    std::array<Rings*, 3> rings{&outline.road, &outline.kerb, &outline.all};
    std::vector<Cut> done;
    for (const Cut& cut : work.cuts) {
        const ArmLine& line = work.arms[cut.arm];
        std::vector<Pt> row{line.walk[kRight][cut.index], line.back[kRight][cut.index], line.front[kRight][cut.index], line.middle[cut.index],
                            line.front[kLeft][cut.index],  line.back[kLeft][cut.index],  line.walk[kLeft][cut.index]};
        std::array<std::array<std::size_t, 2>, 3> bounds{{{2, 5}, {1, 6}, {0, 7}}};
        double width = 0;
        for (const std::size_t side : {kLeft, kRight}) width = std::max(width, kKerbWidth + line.walk_at[side][cut.index]);
        if (const std::optional<Model>& m = line.model[cut.to_end]; m && m->row == cut.index) {
            row = m->points;
            bounds = {{{m->front[kRight], m->front[kLeft] + 1}, {m->back[kRight], m->back[kLeft] + 1}, {0, row.size()}}};
            width = std::max({width, m->walk[kLeft] - m->edge[kLeft], m->edge[kRight] - m->walk[kRight]});
        }
        const std::array<Pt, 6> anchors{line.walk[kRight][cut.index], line.back[kRight][cut.index], line.front[kRight][cut.index], line.front[kLeft][cut.index], line.back[kLeft][cut.index], line.walk[kLeft][cut.index]};
        const double from_metre = line.metre[cut.index];
        std::array<Ring*, 3> at{};
        std::array<Ring, 3> kept;
        // what a cut drops has to be the arm's own ground, or another arm lies across its end
        bool own = true;
        for (std::size_t b = 0; b < 3 && own; ++b) {
            Ring part(row.begin() + static_cast<std::ptrdiff_t>(bounds[b][0]), row.begin() + static_cast<std::ptrdiff_t>(bounds[b][1]));
            if (!cut.to_end) std::reverse(part.begin(), part.end());
            part.erase(std::unique(part.begin(), part.end()), part.end());
            for (Ring& ring : *rings[b]) {
                const std::size_t n = ring.size();
                const auto from = std::find(ring.begin(), ring.end(), anchors[cut.to_end ? 2 - b : 3 + b]), to = std::find(ring.begin(), ring.end(), anchors[cut.to_end ? 3 + b : 2 - b]);
                if (from == ring.end() || to == ring.end()) continue;
                const auto first = static_cast<std::size_t>(from - ring.begin()), last = static_cast<std::size_t>(to - ring.begin());
                for (std::size_t i = (first + 1) % n; i != last && own; i = (i + 1) % n) {
                    const Near near = line.nearest(to_v(ring[i]));
                    // behind a model's edge the row counts, which may stand askew
                    if (line.model[cut.to_end]) {
                        const V2 d = to_v(ring[i]) - line.centre[cut.index];
                        const double side = dot(d, line.left[cut.index]);
                        own = std::fabs(side) - line.half[side >= 0 ? kLeft : kRight][cut.index] < width + 0.1 && (dot(d, line.along[cut.index]) > 0) == cut.to_end;
                        continue;
                    }
                    own = (cut.to_end ? near.metre > from_metre - 0.01 : near.metre < from_metre + 0.01) && line.outside(near) < width + 0.1;
                }
                kept[b] = part;
                for (std::size_t i = (last + 1) % n; i != first; i = (i + 1) % n) kept[b].push_back(ring[i]);
                at[b] = &ring;
                break;
            }
            own = own && at[b];
        }
        if (!own) {
            if (line.model[cut.to_end]) {
                work.fault(FaultKind::not_alone, line.arm->id, cut.to_end ? "edge_end" : "edge_start", "Other ground lies across the model's edge at arm " + line.arm->id + ".", line.centre[cut.index],
                           static_cast<std::int32_t>(cut.arm));
                continue;
            }
            work.fault(FaultKind::not_alone, line.arm->id, cut.to_end ? "to" : "from",
                       "Another arm lies across the " + std::string(cut.to_end ? "end" : "start") + " of arm " + line.arm->id + "; the area needs more of it.",
                       cut.to_end ? line.centre.back() : line.centre.front(), static_cast<std::int32_t>(cut.arm));
            continue;
        }
        for (std::size_t b = 0; b < 3; ++b) *at[b] = std::move(kept[b]);
        done.push_back(cut);
    }
    work.cuts = std::move(done);
    return true;
}

}  // namespace jage::roads::area
JAGE_FP_STRICT_END
