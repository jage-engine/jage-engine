#include "junction_mesh.hpp"

#include <deque>

#include "jage/core/rng.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::area {
namespace {

struct Wide {
    std::uint64_t hi = 0, lo = 0;
    void add(std::uint64_t a, std::uint64_t b) noexcept {
        const core::Mul128 m = core::mul128(a, b);
        lo += m.lo;
        hi += m.hi + (lo < m.lo ? 1 : 0);
    }
};

[[nodiscard]] std::uint64_t magnitude(std::int64_t v) noexcept { return v < 0 ? std::uint64_t{0} - static_cast<std::uint64_t>(v) : static_cast<std::uint64_t>(v); }
[[nodiscard]] int next(int i) noexcept { return i == 2 ? 0 : i + 1; }
[[nodiscard]] int before(int i) noexcept { return i == 0 ? 2 : i - 1; }
[[nodiscard]] Net opposite(const Net& n) noexcept {
    Net out;
    for (std::size_t i = 0; i < kLayers; ++i) out[i] = static_cast<std::int8_t>(-n[i]);
    return out;
}
[[nodiscard]] std::size_t slot(int i) noexcept { return static_cast<std::size_t>(i); }

}  // namespace

int in_circle(Pt a, Pt b, Pt c, Pt d) noexcept {
    const std::int64_t ax = std::int64_t{a.x} - d.x, ay = std::int64_t{a.y} - d.y, bx = std::int64_t{b.x} - d.x, by = std::int64_t{b.y} - d.y, cx = std::int64_t{c.x} - d.x,
                       cy = std::int64_t{c.y} - d.y;
    const std::array<std::int64_t, 3> square{ax * ax + ay * ay, bx * bx + by * by, cx * cx + cy * cy}, area{bx * cy - by * cx, cx * ay - cy * ax, ax * by - ay * bx};
    double sum = 0, size = 0;
    for (std::size_t i = 0; i < 3; ++i) {
        const double p = static_cast<double>(square[i]) * static_cast<double>(area[i]);
        sum += p;
        size += std::fabs(p);
    }
    if (std::fabs(sum) > size * 1e-14) return sum > 0 ? 1 : -1;
    Wide plus, minus;
    for (std::size_t i = 0; i < 3; ++i) (area[i] >= 0 ? plus : minus).add(magnitude(square[i]), magnitude(area[i]));
    if (plus.hi != minus.hi) return plus.hi > minus.hi ? 1 : -1;
    return plus.lo == minus.lo ? 0 : plus.lo > minus.lo ? 1 : -1;
}

Mesh::Mesh(std::int32_t reach) {
    points_ = {{-reach, -reach}, {reach, -reach}, {reach, reach}, {-reach, reach}};
    at_.assign(4, 0);
    triangles_.resize(2);
    put(0, 0, 1, 2);
    put(1, 0, 2, 3);
    triangles_[0].n = {kNo, 1, kNo};
    triangles_[1].n = {kNo, kNo, 0};
}

int Mesh::corner_of(const Triangle& t, std::uint32_t v) const noexcept { return t.v[0] == v ? 0 : t.v[1] == v ? 1 : t.v[2] == v ? 2 : -1; }

void Mesh::put(std::uint32_t t, std::uint32_t a, std::uint32_t b, std::uint32_t c) {
    triangles_[t].v = {a, b, c};
    at_[a] = at_[b] = at_[c] = t;
}

void Mesh::link(std::uint32_t t, int edge, std::uint32_t other, const Net& net, bool fixed) {
    Triangle& tri = triangles_[t];
    tri.n[slot(edge)] = other;
    tri.net[slot(edge)] = net;
    tri.fixed[slot(edge)] = fixed;
    if (other == kNo) return;
    Triangle& o = triangles_[other];
    const std::uint32_t a = tri.v[slot(next(edge))], b = tri.v[slot(before(edge))];
    for (int i = 0; i < 3; ++i)
        if (o.v[slot(next(i))] == b && o.v[slot(before(i))] == a) o.n[slot(i)] = t, o.net[slot(i)] = opposite(net), o.fixed[slot(i)] = fixed;
}

std::uint32_t Mesh::locate(Pt p) const noexcept {
    std::uint32_t t = last_ < triangles_.size() ? last_ : 0;
    for (std::size_t step = 0; step < triangles_.size() * 2 + 16; ++step) {
        const Triangle& tri = triangles_[t];
        bool moved = false;
        for (int k = 0; k < 3; ++k) {
            const int i = (k + static_cast<int>(step % 3)) % 3;
            const std::uint32_t o = tri.n[slot(i)];
            if (o != kNo && turn(points_[tri.v[slot(next(i))]], points_[tri.v[slot(before(i))]], p) < 0) {
                t = o;
                moved = true;
                break;
            }
        }
        if (!moved) return last_ = t;
    }
    for (std::uint32_t k = 0; k < triangles_.size(); ++k) {
        const Triangle& tri = triangles_[k];
        const Pt a = points_[tri.v[0]], b = points_[tri.v[1]], c = points_[tri.v[2]];
        if (turn(a, b, p) >= 0 && turn(b, c, p) >= 0 && turn(c, a, p) >= 0) return last_ = k;
    }
    return kNo;
}

void Mesh::flip(std::uint32_t t, int edge) {
    const std::uint32_t o = triangles_[t].n[slot(edge)];
    const Triangle one = triangles_[t], two = triangles_[o];
    const std::uint32_t a = one.v[slot(edge)], b = one.v[slot(next(edge))], c = one.v[slot(before(edge))];
    int far = 0;
    while (two.v[slot(far)] == b || two.v[slot(far)] == c) ++far;
    const std::uint32_t d = two.v[slot(far)];
    // `one` was a, b, c and `two` d, c, b; they become a, b, d and a, d, c
    const int one_ab = before(edge), one_ca = next(edge), two_bd = next(far), two_dc = before(far);
    put(t, a, b, d);
    put(o, a, d, c);
    const Net none{};
    link(t, 2, one.n[slot(one_ab)], one.net[slot(one_ab)], one.fixed[slot(one_ab)]);
    link(t, 0, two.n[slot(two_bd)], two.net[slot(two_bd)], two.fixed[slot(two_bd)]);
    link(o, 1, one.n[slot(one_ca)], one.net[slot(one_ca)], one.fixed[slot(one_ca)]);
    link(o, 0, two.n[slot(two_dc)], two.net[slot(two_dc)], two.fixed[slot(two_dc)]);
    link(t, 1, o, none, false);
}

void Mesh::settle() {
    while (!open_.empty()) {
        const auto [a, b] = open_.back();
        open_.pop_back();
        int edge = 0;
        const std::uint32_t t = with_edge(a, b, edge);
        if (t == kNo || triangles_[t].fixed[slot(edge)]) continue;
        const std::uint32_t o = triangles_[t].n[slot(edge)];
        if (o == kNo) continue;
        const Triangle &one = triangles_[t], &two = triangles_[o];
        int far = 0;
        while (two.v[slot(far)] == a || two.v[slot(far)] == b) ++far;
        const std::uint32_t c = one.v[slot(edge)], d = two.v[slot(far)];
        if (in_circle(points_[one.v[0]], points_[one.v[1]], points_[one.v[2]], points_[d]) <= 0) continue;
        flip(t, edge);
        open_.insert(open_.end(), {{c, a}, {c, b}, {d, a}, {d, b}});
    }
}

std::uint32_t Mesh::add_point(Pt p) {
    const std::uint32_t t = locate(p);
    if (t == kNo) return kNo;
    const Triangle old = triangles_[t];
    for (const std::uint32_t v : old.v)
        if (points_[v] == p) return v;
    const auto v = static_cast<std::uint32_t>(points_.size());
    points_.push_back(p);
    at_.push_back(t);
    const Net none{};
    int on = -1;
    for (int i = 0; i < 3; ++i)
        if (turn(points_[old.v[slot(next(i))]], points_[old.v[slot(before(i))]], p) == 0) on = i;
    const std::uint32_t a = old.v[0], b = old.v[1], c = old.v[2];
    if (on < 0) {
        const auto t1 = static_cast<std::uint32_t>(triangles_.size()), t2 = t1 + 1;
        triangles_.resize(triangles_.size() + 2);
        triangles_[t1].wind = triangles_[t2].wind = old.wind;
        put(t, a, b, v);
        put(t1, b, c, v);
        put(t2, c, a, v);
        link(t, 2, old.n[2], old.net[2], old.fixed[2]);
        link(t1, 2, old.n[0], old.net[0], old.fixed[0]);
        link(t2, 2, old.n[1], old.net[1], old.fixed[1]);
        link(t, 0, t1, none, false);
        link(t1, 0, t2, none, false);
        link(t2, 0, t, none, false);
        open_.insert(open_.end(), {{a, b}, {b, c}, {c, a}});
    } else {
        const std::uint32_t top = old.v[slot(on)], from = old.v[slot(next(on))], to = old.v[slot(before(on))], o = old.n[slot(on)];
        const Net net = old.net[slot(on)];
        const bool fixed = old.fixed[slot(on)];
        const auto t1 = static_cast<std::uint32_t>(triangles_.size());
        triangles_.resize(triangles_.size() + (o == kNo ? 1 : 2));
        triangles_[t1].wind = old.wind;
        put(t, top, from, v);
        put(t1, top, v, to);
        link(t, 2, old.n[slot(before(on))], old.net[slot(before(on))], old.fixed[slot(before(on))]);
        link(t1, 1, old.n[slot(next(on))], old.net[slot(next(on))], old.fixed[slot(next(on))]);
        link(t, 1, t1, none, false);
        open_.insert(open_.end(), {{top, from}, {top, to}});
        if (o == kNo) {
            link(t, 0, kNo, net, fixed);
            link(t1, 0, kNo, net, fixed);
        } else {
            const Triangle two = triangles_[o];
            int far = 0;
            while (two.v[slot(far)] == from || two.v[slot(far)] == to) ++far;
            const std::uint32_t low = two.v[slot(far)], t2 = t1 + 1;
            triangles_[t2].wind = two.wind;
            // `two` was low, to, from
            put(o, low, to, v);
            put(t2, low, v, from);
            link(o, 2, two.n[slot(before(far))], two.net[slot(before(far))], two.fixed[slot(before(far))]);
            link(t2, 1, two.n[slot(next(far))], two.net[slot(next(far))], two.fixed[slot(next(far))]);
            link(o, 1, t2, none, false);
            link(t, 0, t2, net, fixed);
            link(t1, 0, o, net, fixed);
            open_.insert(open_.end(), {{low, from}, {low, to}});
        }
    }
    settle();
    return v;
}

std::uint32_t Mesh::with_edge(std::uint32_t a, std::uint32_t b, int& opposite_corner) const noexcept {
    // round `a` one way, and the other way when the frame stops the first
    for (const bool left : {true, false}) {
        const std::uint32_t start = at_[a];
        std::uint32_t t = start;
        do {
            const Triangle& tri = triangles_[t];
            const int i = corner_of(tri, a);
            if (i < 0) return kNo;
            if (tri.v[slot(next(i))] == b) return opposite_corner = before(i), t;
            if (tri.v[slot(before(i))] == b) return opposite_corner = next(i), t;
            t = tri.n[slot(left ? next(i) : before(i))];
        } while (t != kNo && t != start);
        if (t == start) break;
    }
    return kNo;
}

void Mesh::add_net(std::uint32_t t, int edge, const Net& net) {
    Net sum = triangles_[t].net[slot(edge)];
    for (std::size_t i = 0; i < kLayers; ++i) sum[i] = static_cast<std::int8_t>(sum[i] + net[i]);
    link(t, edge, triangles_[t].n[slot(edge)], sum, true);
}

bool Mesh::add_line(Line first) {
    std::vector<Line> open{first};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> fresh;
    std::deque<std::pair<std::uint32_t, std::uint32_t>> crossed;
    for (std::size_t rounds = 0; !open.empty(); ++rounds) {
        if (rounds > 4096) return false;
        const Line line = open.back();
        open.pop_back();
        if (line.a == line.b) continue;
        int edge = 0;
        if (const std::uint32_t t = with_edge(line.a, line.b, edge); t != kNo) {
            add_net(t, edge, triangles_[t].v[slot(next(edge))] == line.a ? line.net : opposite(line.net));
            continue;
        }
        const Pt a = points_[line.a], b = points_[line.b];
        // the triangle at a that the line enters, or a point it meets right away
        std::uint32_t t = at_[line.a], through = kNo;
        int enter = -1;
        for (const std::uint32_t start = t; t != kNo;) {
            const Triangle& tri = triangles_[t];
            const int i = corner_of(tri, line.a);
            const std::uint32_t p = tri.v[slot(next(i))], q = tri.v[slot(before(i))];
            const std::int64_t sp = turn(a, b, points_[p]), sq = turn(a, b, points_[q]);
            const auto ahead = [&](std::uint32_t v) { return (std::int64_t{points_[v].x} - a.x) * (std::int64_t{b.x} - a.x) + (std::int64_t{points_[v].y} - a.y) * (std::int64_t{b.y} - a.y) > 0; };
            if (sp == 0 && ahead(p)) through = p;
            else if (sq == 0 && ahead(q)) through = q;
            else if (sp < 0 && sq > 0) enter = i;
            if (through != kNo || enter >= 0) break;
            t = tri.n[slot(next(i))];
            if (t == start) break;
        }
        if (through != kNo) {
            open.push_back({through, line.b, line.net});
            open.push_back({line.a, through, line.net});
            continue;
        }
        if (enter < 0 || t == kNo) return false;
        crossed.clear();
        bool split = false;
        for (int i = enter;;) {
            const Triangle& tri = triangles_[t];
            const std::uint32_t p = tri.v[slot(next(i))], q = tri.v[slot(before(i))], o = tri.n[slot(i)];
            if (tri.fixed[slot(i)]) {
                const Pt pp = points_[p], pq = points_[q];
                const double sp = static_cast<double>(-turn(a, b, pp)), sq = static_cast<double>(turn(a, b, pq)), k = sp / (sp + sq);
                const Pt x{core::saturate_cast<std::int32_t>(std::floor(static_cast<double>(pp.x) + (static_cast<double>(pq.x) - pp.x) * k + 0.5)),
                           core::saturate_cast<std::int32_t>(std::floor(static_cast<double>(pp.y) + (static_cast<double>(pq.y) - pp.y) * k + 0.5))};
                const Net net = tri.net[slot(i)];
                if (x != pp && x != pq) {
                    // the edge gives way and both lines run through the common point
                    const std::uint32_t keep = t;
                    link(keep, i, o, Net{}, false);
                    const std::uint32_t v = add_point(x);
                    if (v == kNo) return false;
                    open.push_back({p, v, net});
                    open.push_back({v, q, net});
                    open.push_back({v, line.b, line.net});
                    open.push_back({line.a, v, line.net});
                } else {
                    const std::uint32_t v = x == pp ? p : q;
                    open.push_back({v, line.b, line.net});
                    open.push_back({line.a, v, line.net});
                }
                split = true;
                break;
            }
            crossed.emplace_back(p, q);
            const Triangle& far = triangles_[o];
            int k = 0;
            while (far.v[slot(k)] == p || far.v[slot(k)] == q) ++k;
            const std::uint32_t d = far.v[slot(k)];
            if (d == line.b) break;
            const std::int64_t sd = turn(a, b, points_[d]);
            if (sd == 0) {
                open.push_back({d, line.b, line.net});
                open.push_back({line.a, d, line.net});
                split = true;
                break;
            }
            // far is d, q, p: the line leaves over d-q when d lies right of it, over p-d when left
            i = sd < 0 ? (far.v[slot(next(k))] == p ? next(k) : before(k)) : (far.v[slot(next(k))] == q ? next(k) : before(k));
            t = o;
        }
        if (split) continue;
        fresh.clear();
        for (std::size_t turns = 0; !crossed.empty(); ++turns) {
            if (turns > 200000) return false;
            const auto [p, q] = crossed.front();
            crossed.pop_front();
            int e = 0;
            const std::uint32_t one = with_edge(p, q, e);
            if (one == kNo) return false;
            const Triangle& tri = triangles_[one];
            const Triangle& far = triangles_[tri.n[slot(e)]];
            int k = 0;
            while (far.v[slot(k)] == p || far.v[slot(k)] == q) ++k;
            const std::uint32_t c = tri.v[slot(e)], d = far.v[slot(k)], u = tri.v[slot(next(e))], w = tri.v[slot(before(e))];
            if (turn(points_[c], points_[u], points_[d]) <= 0 || turn(points_[d], points_[w], points_[c]) <= 0) {
                crossed.emplace_back(p, q);
                continue;
            }
            flip(one, e);
            const std::int64_t sc = turn(a, b, points_[c]), sd = turn(a, b, points_[d]);
            if (c != line.a && c != line.b && d != line.a && d != line.b && (sc < 0) != (sd < 0)) crossed.emplace_back(c, d);
            else fresh.emplace_back(c, d);
        }
        const std::uint32_t done = with_edge(line.a, line.b, edge);
        if (done == kNo) return false;
        add_net(done, edge, triangles_[done].v[slot(next(edge))] == line.a ? line.net : opposite(line.net));
        open_.insert(open_.end(), fresh.begin(), fresh.end());
        settle();
    }
    return true;
}

bool Mesh::add_chain(std::span<const Pt> chain, std::size_t layer, bool closed) {
    std::vector<std::uint32_t> ids;
    ids.reserve(chain.size());
    for (const Pt p : chain) {
        ids.push_back(add_point(p));
        if (ids.back() == kNo) return false;
    }
    Net net{};
    if (layer < kLayers) net[layer] = 1;
    for (std::size_t i = 0; i + (closed ? 0 : 1) < ids.size(); ++i)
        if (!add_line({ids[i], ids[(i + 1) % ids.size()], net})) return false;
    return true;
}

void Mesh::wind() {
    std::vector<char> seen(triangles_.size(), 0);
    std::vector<std::uint32_t> open{at_[0]};
    seen[at_[0]] = 1;
    triangles_[at_[0]].wind = {};
    while (!open.empty()) {
        const std::uint32_t t = open.back();
        open.pop_back();
        for (std::size_t i = 0; i < 3; ++i) {
            const Triangle& tri = triangles_[t];
            const std::uint32_t o = tri.n[i];
            if (o == kNo || seen[o]) continue;
            seen[o] = 1;
            for (std::size_t k = 0; k < kLayers; ++k) triangles_[o].wind[k] = static_cast<std::int8_t>(tri.wind[k] - tri.net[i][k]);
            open.push_back(o);
        }
    }
}

}  // namespace jage::roads::area
JAGE_FP_STRICT_END
