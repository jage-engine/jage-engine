#include "jage/roads/junction.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <map>

#include "junction_ground.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads {
using namespace area;
namespace {

constexpr double kSpacing = 4.0, kFromLine = 1.2, kFromPoint = 2.2;

[[nodiscard]] double now_ms() noexcept { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// Points inside the surface, where the height needs them: along the middle lines, then on a 4 m grid.
void add_inner_points(const Work& work, Mesh& mesh) {
    Rings all = work.outline.road;
    all.insert(all.end(), work.outline.kerb.begin(), work.outline.kerb.end());
    all.insert(all.end(), work.outline.all.begin(), work.outline.all.end());
    for (const std::vector<Pt>& mark : work.marks) all.push_back(mark);
    const SegmentGrid lines(all);
    std::map<std::pair<std::int32_t, std::int32_t>, std::vector<Pt>> taken;
    const auto cell = [](Pt p) { return std::pair{p.x >> 12, p.y >> 12}; };
    const auto offer = [&](Pt p) {
        const V2 v = to_v(p);
        bool free = true;
        lines.near(v, kFromLine, [&](const SegmentGrid::Segment& s) { free = free && distance(v, to_v(s.a), to_v(s.b)) >= kFromLine; });
        const auto [cx, cy] = cell(p);
        for (std::int32_t y = cy - 1; free && y <= cy + 1; ++y)
            for (std::int32_t x = cx - 1; x <= cx + 1; ++x)
                if (const auto it = taken.find({x, y}); it != taken.end())
                    for (const Pt q : it->second) free = free && length(to_v(q) - v) >= kFromPoint;
        if (!free) return;
        const std::uint32_t t = mesh.locate(p);
        if (t == Mesh::kNo || mesh.triangles()[t].wind[2] <= 0) return;
        taken[cell(p)].push_back(p);
        (void)mesh.add_point(p);
    };
    for (const ArmLine& line : work.arms) {
        double last = -1e30;
        for (std::size_t i = 0; i < line.size(); ++i)
            if (line.metre[i] - last >= 3.0) last = line.metre[i], offer(line.middle[i]);
    }
    V2 low{1e30, 1e30}, high{-1e30, -1e30};
    for (const Pt p : work.outline.all.front()) {
        const V2 v = to_v(p);
        low = {std::min(low.x, v.x), std::min(low.y, v.y)};
        high = {std::max(high.x, v.x), std::max(high.y, v.y)};
    }
    for (double y = std::ceil(low.y / kSpacing) * kSpacing; y < high.y; y += kSpacing)
        for (double x = std::ceil(low.x / kSpacing) * kSpacing; x < high.x; x += kSpacing) offer(to_pt({x, y}));
}

[[nodiscard]] bool has_errors(const JunctionSurface& s) noexcept {
    for (const Fault& f : s.faults)
        if (f.problem.level == Level::error) return true;
    return false;
}

// Twice the area, in square steps, up to which a line that crosses itself by rounding counts for nothing: 100 square centimetres
constexpr std::int64_t kStrayArea = 20972;

// The strip of every triangle, kOutside where there is no surface; false when a ring runs round something twice.
[[nodiscard]] bool sort_strips(const Mesh& mesh, std::vector<std::uint8_t>& strip) {
    const std::vector<Mesh::Triangle>& triangles = mesh.triangles();
    strip.assign(triangles.size(), kOutside);
    bool sound = true;
    for (std::size_t t = 0; t < triangles.size(); ++t) {
        const Net& w = triangles[t].wind;
        for (std::size_t k = 0; k < 3; ++k) sound = sound && ((w[k] == 0 || w[k] == 1) || turn(mesh.points()[triangles[t].v[0]], mesh.points()[triangles[t].v[1]], mesh.points()[triangles[t].v[2]]) < kStrayArea);
        const SurfaceStrip s = w[0] > 0 ? SurfaceStrip::road : w[1] > 0 ? SurfaceStrip::kerb_top : SurfaceStrip::pavement;
        if (w[0] > 0 || w[1] > 0 || w[2] > 0) strip[t] = static_cast<std::uint8_t>(s);
    }
    std::vector<char> seen(triangles.size(), 0);
    std::vector<std::uint32_t> part;
    // holes below half a square metre are the raster's
    for (std::uint32_t s = 0; s < triangles.size(); ++s) {
        if (seen[s] || strip[s] != kOutside) continue;
        part.assign(1, s);
        seen[s] = 1;
        std::int64_t twice = 0;
        bool frame = false;
        for (std::size_t i = 0; i < part.size(); ++i) {
            const Mesh::Triangle& t = triangles[part[i]];
            for (const std::uint32_t v : t.v) frame = frame || v < Mesh::kFrame;
            if (!frame) twice += turn(mesh.points()[t.v[0]], mesh.points()[t.v[1]], mesh.points()[t.v[2]]);
            for (const std::uint32_t o : t.n)
                if (o != Mesh::kNo && strip[o] == kOutside && !seen[o]) seen[o] = 1, part.push_back(o);
        }
        if (frame || twice >= std::int64_t{kRasterPerMetre} * kRasterPerMetre) continue;
        for (const std::uint32_t t : part) strip[t] = static_cast<std::uint8_t>(SurfaceStrip::pavement);
    }
    // walks that the carriageway encloses are islands
    seen.assign(triangles.size(), 0);
    for (std::uint32_t s = 0; s < triangles.size(); ++s) {
        if (seen[s] || strip[s] == kOutside || strip[s] == 0) continue;
        part.assign(1, s);
        seen[s] = 1;
        bool enclosed = true;
        for (std::size_t i = 0; i < part.size(); ++i)
            for (const std::uint32_t o : triangles[part[i]].n) {
                if (o == Mesh::kNo || strip[o] == kOutside) enclosed = false;
                else if (strip[o] != 0 && !seen[o]) seen[o] = 1, part.push_back(o);
            }
        if (!enclosed) continue;
        for (const std::uint32_t t : part)
            if (strip[t] == static_cast<std::uint8_t>(SurfaceStrip::pavement)) strip[t] = static_cast<std::uint8_t>(SurfaceStrip::island);
    }
    return sound;
}

struct Front {
    std::uint32_t p, q;
    // The tops above both ends.
    std::uint32_t top_p, top_q;
    std::uint32_t triangle = 0;
};

void finish(const Mesh& mesh, const std::vector<std::uint8_t>& strip, const std::vector<std::uint8_t>& deck, const Ground& ground, JunctionSurface& out) {
    const std::vector<Mesh::Triangle>& triangles = mesh.triangles();
    const std::vector<Pt>& points = mesh.points();
    out.origin_y = ground.origin;
    std::vector<std::uint32_t> low(points.size(), kNone), high(ground.top.size(), kNone);
    const auto put = [&](std::uint32_t& id, std::uint32_t p, double y) {
        if (id == kNone) {
            id = static_cast<std::uint32_t>(out.vertices.size());
            out.vertices.push_back({points[p].x, -points[p].y, static_cast<float>(y)});
        }
        return id;
    };
    const auto road = [&](std::uint32_t p) { return put(low[p], p, ground.road[p]); };
    const auto top = [&](std::uint32_t t, std::uint32_t p) { return put(high[t], p, ground.top[t]); };
    // upright between the edge p to q on one side and q to p on the other
    const auto face = [&](std::uint32_t q, std::uint32_t p, std::uint32_t over_p, std::uint32_t over_q) {
        const bool at_p = out.vertices[p] != out.vertices[over_p], at_q = out.vertices[q] != out.vertices[over_q];
        if (at_p) out.triangles.insert(out.triangles.end(), {q, p, over_p});
        if (at_q) out.triangles.insert(out.triangles.end(), {q, at_p ? over_p : p, over_q});
    };
    const auto corner = [&](std::uint32_t t, std::uint32_t p) { return ground.top_of[t][triangles[t].v[0] == p ? 0 : triangles[t].v[1] == p ? 1 : 2]; };
    std::vector<std::uint32_t> source;
    const auto emitted = [&](std::uint32_t t) { source.resize(out.triangles.size() / 3, t); };
    std::vector<Front> fronts, steps;
    for (std::uint32_t t = 0; t < triangles.size(); ++t)
        for (std::size_t i = 0; strip[t] != kOutside && i < 3; ++i) {
            const std::uint32_t o = triangles[t].n[i], p = triangles[t].v[(i + 1) % 3], q = triangles[t].v[(i + 2) % 3];
            if (o == Mesh::kNo || !is_top(strip[o])) continue;
            if (is_road(strip[t])) fronts.push_back({p, q, corner(o, p), corner(o, q), t});
            else if (o > t && triangles[t].net[i][kWallLayer] != 0) steps.push_back({t, o, p, q, t});
        }
    std::sort(fronts.begin(), fronts.end(), [](const Front& a, const Front& b) { return std::pair(a.p, a.q) < std::pair(b.p, b.q); });
    const auto step_faces = [&](bool wall) {
        for (const Front& s : steps) {
            const std::uint32_t p = s.top_p, q = s.top_q, a = corner(s.p, p), b = corner(s.p, q), c = corner(s.q, p), d = corner(s.q, q);
            if (a == c && b == d) continue;
            const double most = std::max(std::fabs(ground.top[a] - ground.top[c]), std::fabs(ground.top[b] - ground.top[d]));
            if ((most > 0.3) != wall) continue;
            // braces number new vertices from left to right, a call's arguments have no order
            const std::array<std::uint32_t, 4> v{top(b, q), top(a, p), top(c, p), top(d, q)};
            face(v[0], v[1], v[2], v[3]);
            emitted(s.triangle);
        }
    };
    for (std::size_t s = 0; s < kStripCount; ++s) {
        StripRange& range = out.strips[s];
        range.first = static_cast<std::uint32_t>(out.triangles.size() / 3);
        if (static_cast<SurfaceStrip>(s) == SurfaceStrip::kerb_face) {
            for (const Front& f : fronts) {
                const std::array<std::uint32_t, 4> v{road(f.q), road(f.p), top(f.top_p, f.p), top(f.top_q, f.q)};
                face(v[0], v[1], v[2], v[3]);
                emitted(f.triangle);
            }
            step_faces(false);
        }
        if (static_cast<SurfaceStrip>(s) == SurfaceStrip::wall) step_faces(true);
        for (std::uint32_t t = 0; t < triangles.size(); ++t) {
            for (std::size_t i = 0; strip[t] == s && i < 3; ++i) out.triangles.push_back(is_road(strip[t]) ? road(triangles[t].v[i]) : top(ground.top_of[t][i], triangles[t].v[i]));
            emitted(t);
        }
        range.count = static_cast<std::uint32_t>(out.triangles.size() / 3) - range.first;
    }
    if (!deck.empty())
        for (const std::uint32_t t : source) out.deck.push_back(deck[t]);
    std::vector<char> used(fronts.size(), 0), entered(points.size(), 0);
    for (const Front& f : fronts) entered[f.q] = 1;
    for (const bool open : {true, false})
        for (std::size_t s = 0; s < fronts.size(); ++s) {
            if (used[s] || (open && entered[fronts[s].p])) continue;
            KerbLine line;
            line.closed = !open;
            for (std::size_t at = s;;) {
                used[at] = 1;
                const Front& f = fronts[at];
                line.low.push_back(road(f.p));
                line.high.push_back(top(f.top_p, f.p));
                const auto next = static_cast<std::size_t>(std::lower_bound(fronts.begin(), fronts.end(), f.q, [](const Front& a, std::uint32_t p) { return a.p < p; }) - fronts.begin());
                if (next == fronts.size() || fronts[next].p != f.q || used[next]) {
                    if (open) line.low.push_back(road(f.q)), line.high.push_back(top(f.top_q, f.q));
                    break;
                }
                at = next;
            }
            out.kerbs.push_back(std::move(line));
        }
}

// Gives the triangles of the carriageway the names of the strips they lie in.
void name_strips(const Work& work, const Mesh& mesh, std::vector<std::uint8_t>& strip, std::vector<std::uint8_t>& deck) {
    if (!work.decks.empty()) deck.assign(strip.size(), 0);
    if (work.markings.empty() && work.decks.empty()) return;
    for (std::size_t t = 0; t < strip.size(); ++t) {
        if (strip[t] == kOutside) continue;
        const std::array<std::uint32_t, 3>& v = mesh.triangles()[t].v;
        const Pt middle = to_pt((to_v(mesh.points()[v[0]]) + to_v(mesh.points()[v[1]]) + to_v(mesh.points()[v[2]])) * (1.0 / 3.0));
        if (!work.decks.empty()) deck[t] = inside(work.decks, middle);
        if (!is_road(strip[t])) continue;
        for (const Marking& m : work.markings)
            if (inside(m.rings, middle)) strip[t] = static_cast<std::uint8_t>(m.strip);
    }
}

// The border of the surface as the triangles have it; false when it is not the outline.
[[nodiscard]] bool take_border(const Work& work, const Mesh& mesh, const std::vector<std::uint8_t>& strip, JunctionSurface& out) {
    std::vector<Edge> edges;
    const std::vector<Mesh::Triangle>& triangles = mesh.triangles();
    for (std::size_t t = 0; t < triangles.size(); ++t)
        for (std::size_t i = 0; strip[t] != kOutside && i < 3; ++i)
            if (const std::uint32_t o = triangles[t].n[i]; o == Mesh::kNo || strip[o] == kOutside)
                edges.emplace_back(mesh.points()[triangles[t].v[(i + 1) % 3]], mesh.points()[triangles[t].v[(i + 2) % 3]]);
    const Rings rings = trace(std::move(edges));
    for (const Ring& ring : rings) {
        std::vector<std::array<std::int32_t, 2>> border;
        border.reserve(ring.size());
        for (const Pt p : ring) border.push_back({p.x, -p.y});
        out.border.push_back(std::move(border));
    }
    // lines that lie a step apart meet in the triangles, so the two may differ by the raster's rounding
    constexpr double most = 6.0 * kStep;
    return rings.size() == work.outline.all.size() && farthest(rings, work.outline.all, 1.0) <= most && farthest(work.outline.all, rings, 1.0) <= most;
}

[[nodiscard]] bool on_line(const std::vector<Pt>& line, Pt p) {
    for (std::size_t k = 0; k + 1 < line.size(); ++k)
        if (distance(to_v(p), to_v(line[k]), to_v(line[k + 1])) < 1.6 * kStep) return true;
    return false;
}

// Says of every edge of the border whose side it is and what goes on behind it.
[[nodiscard]] bool describe_border(const Work& work, const Mesh& mesh, const std::vector<std::uint8_t>& strip, const std::vector<std::uint8_t>& deck, JunctionSurface& out) {
    std::map<std::array<std::int32_t, 2>, std::uint32_t> upper;
    for (std::uint32_t v = 0; v < out.vertices.size(); ++v) {
        const auto [it, fresh] = upper.try_emplace({out.vertices[v].x, out.vertices[v].z}, v);
        if (!fresh && out.vertices[v].y > out.vertices[it->second].y) it->second = v;
    }
    std::map<Edge, bool> on_deck;
    for (std::size_t t = 0; !deck.empty() && t < strip.size(); ++t)
        for (std::size_t i = 0; strip[t] != kOutside && i < 3; ++i)
            if (const std::uint32_t o = mesh.triangles()[t].n[i]; o == Mesh::kNo || strip[o] == kOutside)
                on_deck[{mesh.points()[mesh.triangles()[t].v[(i + 1) % 3]], mesh.points()[mesh.triangles()[t].v[(i + 2) % 3]]}] = deck[t] != 0;
    struct Row {
        std::vector<Pt> line;
        BorderKind kind;
    };
    std::vector<Row> rows;
    for (const Cut& cut : work.cuts) {
        const ArmLine& line = work.arms[cut.arm];
        const std::size_t i = cut.index;
        if (line.model[cut.to_end]) rows.push_back({line.model[cut.to_end]->points, BorderKind::model});
        else rows.push_back({{line.walk[kRight][i], line.back[kRight][i], line.front[kRight][i], line.middle[i], line.front[kLeft][i], line.back[kLeft][i], line.walk[kLeft][i]}, BorderKind::seam});
    }
    std::vector<std::vector<Pt>> fields;
    for (const Field& field : work.in->fields) {
        if ((field.use != FieldUse::pavement && field.use != FieldUse::road && field.use != FieldUse::parking && field.use != FieldUse::green && field.use != FieldUse::water) || !usable(work, field)) continue;
        Rings rings;
        if (!field_rings(work, field, rings)) return false;
        for (Ring& ring : rings) ring.push_back(ring.front()), fields.push_back(std::move(ring));
    }
    // an end that lies on another arm is a joint, not a cap
    std::vector<std::array<bool, 2>> joined(work.arms.size());
    for (std::uint32_t a = 0; a < work.arms.size(); ++a)
        for (const bool end : {false, true})
            for (std::uint32_t b = 0; b < work.arms.size() && !work.arms[a].ring; ++b)
                if (b != a && work.arms[b].outside(work.arms[b].nearest(end ? work.arms[a].centre.back() : work.arms[a].centre.front())) < 0.1) joined[a][end] = true;
    for (const auto& ring : out.border) {
        std::vector<BorderEdge> edges;
        for (std::size_t i = 0; i < ring.size(); ++i) {
            const auto [px, pz] = ring[i];
            const auto [qx, qz] = ring[(i + 1) % ring.size()];
            const Pt p{px, -pz}, q{qx, -qz};
            const auto at = upper.find({px, pz});
            if (at == upper.end()) return false;
            BorderEdge edge{at->second, -1, false, BorderKind::side};
            const V2 middle = (to_v(p) + to_v(q)) * 0.5;
            if (std::none_of(fields.begin(), fields.end(), [&](const std::vector<Pt>& line) { return on_line(line, p) && on_line(line, q); })) {
                double least = 1e30;
                for (std::uint32_t a = 0; a < work.arms.size(); ++a) {
                    const ArmLine& line = work.arms[a];
                    const Near near = line.nearest(middle);
                    const double far = line.outside(near);
                    if (far >= least) continue;
                    least = far;
                    const bool cap = near.beyond && !joined[a][near.metre > line.length * 0.5];
                    edge.arm = cap ? -1 : static_cast<std::int32_t>(a);
                    edge.left = !cap && near.sideways >= 0;
                }
            }
            if (const auto it = on_deck.find({p, q}); it != on_deck.end() && it->second) edge.kind = BorderKind::deck;
            for (const Row& row : rows)
                if (on_line(row.line, p) && on_line(row.line, q)) edge.kind = row.kind;
            edges.push_back(edge);
        }
        out.border_edges.push_back(std::move(edges));
    }
    return true;
}

// The end rows and what the arm's sweep draws from there on.
void add_sweeps(const Work& work, const Ground& ground, JunctionSurface& out) {
    for (const Cut& cut : work.cuts) {
        const ArmLine& line = work.arms[cut.arm];
        if (line.model[cut.to_end]) continue;
        ArmSweep sweep{cut.arm, line.first + line.metre[cut.index], cut.to_end, {}, {}};
        const auto row = [&](std::size_t i) {
            const std::array<Pt, 7> p{line.walk[kRight][i], line.back[kRight][i], line.front[kRight][i], line.middle[i], line.front[kLeft][i], line.back[kLeft][i], line.walk[kLeft][i]};
            ArmRow r{line.first + line.metre[i], {}};
            const std::array<double, 7> y = section(work, cut.arm, i, ground.origin);
            for (std::size_t k = 0; k < 7; ++k) r.points[k] = {p[k].x, -p[k].y, static_cast<float>(y[k])};
            return r;
        };
        if (cut.to_end)
            for (std::size_t i = cut.index; i < line.size(); ++i) sweep.rows.push_back(row(i));
        else
            for (std::size_t i = cut.index + 1; i-- > 0;) sweep.rows.push_back(row(i));
        const std::array<SurfaceVertex, 7>& line7 = sweep.rows.front().points;
        std::vector<std::pair<double, SurfaceVertex>> seam;
        for (const SurfaceVertex& v : out.vertices) {
            const V2 p = to_v({v.x, -v.z});
            for (std::size_t k = 0; k + 1 < 7; ++k) {
                if (distance(p, to_v({line7[k].x, -line7[k].z}), to_v({line7[k + 1].x, -line7[k + 1].z})) > 1.6 * kStep) continue;
                seam.emplace_back(dot(p - line.centre[cut.index], line.left[cut.index]), v);
                break;
            }
        }
        // on the right side the kerb's top comes before its foot, on the left after it
        std::sort(seam.begin(), seam.end(), [](const auto& a, const auto& b) { return a.first != b.first ? a.first < b.first : (a.second.y > b.second.y) == (a.first < 0) && a.second.y != b.second.y; });
        for (const auto& [off, v] : seam) sweep.seam.push_back(v);
        out.sweeps.push_back(std::move(sweep));
    }
}

}  // namespace

std::string_view answer_name(RoadAnswer answer) noexcept {
    constexpr std::array<std::string_view, 7> names{"auto", "round", "island", "split", "narrow", "step-back", "stand"};
    return names[static_cast<std::size_t>(answer)];
}

std::string_view strip_name(SurfaceStrip strip) noexcept {
    constexpr std::array<std::string_view, kStripCount> names{"road", "passage", "lane", "parking", "cycle", "kerb top", "kerb face", "pavement", "island", "wall"};
    return names[static_cast<std::size_t>(strip)];
}

std::uint64_t JunctionSurface::held_bytes() const noexcept {
    std::uint64_t bytes = vertices.capacity() * sizeof(SurfaceVertex) + triangles.capacity() * sizeof(std::uint32_t) + deck.capacity();
    bytes += contacts.capacity() * sizeof(RoadContact);
    for (const KerbLine& k : kerbs) bytes += (k.low.capacity() + k.high.capacity()) * sizeof(std::uint32_t);
    for (const auto& ring : border) bytes += ring.capacity() * sizeof(ring[0]);
    for (const auto& ring : border_edges) bytes += ring.capacity() * sizeof(ring[0]);
    for (const ArmSweep& s : sweeps) bytes += s.rows.capacity() * sizeof(ArmRow) + s.seam.capacity() * sizeof(SurfaceVertex);
    return bytes;
}

std::uint64_t JunctionSurface::digest() const noexcept {
    std::uint64_t h = core::fnv1a64("junction");
    const auto add = [&](std::uint64_t v) {
        for (int i = 0; i < 8; ++i) h = (h ^ ((v >> (8 * i)) & 0xff)) * 0x100000001b3ull;
    };
    const auto vertex = [&](const SurfaceVertex& v) {
        add((std::uint64_t{static_cast<std::uint32_t>(v.x)} << 32) | static_cast<std::uint32_t>(v.z));
        add(std::bit_cast<std::uint32_t>(v.y));
    };
    add(static_cast<std::uint64_t>(origin_x));
    add(static_cast<std::uint64_t>(origin_y));
    add(static_cast<std::uint64_t>(origin_z));
    for (const SurfaceVertex& v : vertices) vertex(v);
    for (const std::uint32_t i : triangles) add(i);
    for (const StripRange& s : strips) add((std::uint64_t{s.first} << 32) | s.count);
    for (const std::uint8_t d : deck) add(d);
    for (const KerbLine& k : kerbs) {
        for (const std::uint32_t i : k.low) add(i);
        for (const std::uint32_t i : k.high) add(i);
    }
    for (const ThingAnswer& t : things) add(static_cast<std::uint64_t>(t.done)), add(std::bit_cast<std::uint64_t>(t.clear)), add(std::bit_cast<std::uint64_t>(t.lane));
    for (const ArmSweep& s : sweeps) {
        add((std::uint64_t{s.arm} << 1) | std::uint64_t{s.to_end});
        add(std::bit_cast<std::uint64_t>(s.metre));
        for (const ArmRow& row : s.rows) {
            add(std::bit_cast<std::uint64_t>(row.metre));
            for (const SurfaceVertex& v : row.points) vertex(v);
        }
        for (const SurfaceVertex& v : s.seam) vertex(v);
    }
    for (const auto& ring : border)
        for (const auto& p : ring) add((std::uint64_t{static_cast<std::uint32_t>(p[0])} << 32) | static_cast<std::uint32_t>(p[1]));
    for (const auto& ring : border_edges)
        for (const BorderEdge& e : ring) add((std::uint64_t{e.vertex} << 32) | (static_cast<std::uint64_t>(static_cast<std::uint32_t>(e.arm + 1)) << 8) | (static_cast<std::uint64_t>(e.kind) << 1) | std::uint64_t{e.left});
    for (const Bay& b : bays) add((std::uint64_t{b.arm} << 32) | b.strip), add(std::bit_cast<std::uint64_t>(b.from)), add(std::bit_cast<std::uint64_t>(b.to));
    for (const Fault& f : faults) add(core::fnv1a64(f.problem.sentence)), add(std::bit_cast<std::uint64_t>(f.at.x)), add(std::bit_cast<std::uint64_t>(f.at.z)), add(std::bit_cast<std::uint64_t>(f.amount));
    return h;
}

XZ JunctionSurface::world(std::uint32_t vertex) const noexcept {
    return {static_cast<double>(origin_x) + static_cast<double>(vertices[vertex].x) * kStep, static_cast<double>(origin_z) + static_cast<double>(vertices[vertex].z) * kStep};
}

double JunctionSurface::height(std::uint32_t vertex) const noexcept { return static_cast<double>(origin_y) + static_cast<double>(vertices[vertex].y); }

static JunctionSurface build_once(const Junction& junction, RoadAnswer round, std::size_t only, std::vector<std::uint32_t>* rounded) {
    JunctionSurface out;
    Work work;
    work.in = &junction;
    work.faults = &out.faults;
    work.answers = &out.things;
    out.things.resize(junction.things.size());
    const double t0 = now_ms();
    if (!lay_arms(work)) return out;
    out.origin_x = work.origin_x;
    out.origin_z = work.origin_z;
    ask_things(work,round,only);
    if (rounded) {
        for (const auto& s : work.stands)
            if (s.answer == RoadAnswer::Round && junction.things[s.thing].answer == RoadAnswer::Auto &&
                (rounded->empty() || rounded->back() != s.thing)) rounded->push_back(s.thing);
    }
    for (const auto& s : work.stands) {
        const double needed = 2 * (s.across + junction.things[s.thing].clear);
        out.contacts.push_back({s.thing,s.arm,work.arms[s.arm].first+s.metre,s.width,needed,s.answer,s.in_lane});
    }
    const double lifted = now_ms();
    fit_models(work);
    level_arms(work);
    out.times.heights_ms = now_ms() - lifted;
    const auto failed = [&] {
        if (!has_errors(out)) work.fault(FaultKind::failed, "", "", "The area has no surface: its outlines could not be joined.", {});
        return out;
    };
    if (!draw_road(work)) return failed();
    measure_things(work);
    if (!draw_bands(work) || !cut_ends(work) || !mark_strips(work)) return failed();
    out.bays = std::move(work.bays);
    const double t1 = now_ms();
    out.times.outline_ms = t1 - t0 - out.times.heights_ms;
    Mesh mesh(1 << 23);
    for (const Ring& ring : work.outline.all)
        if (!mesh.add_ring(ring, 2)) return failed();
    for (const Ring& ring : work.outline.kerb)
        if (!mesh.add_ring(ring, 1)) return failed();
    for (const Ring& ring : work.outline.road)
        if (!mesh.add_ring(ring, 0)) return failed();
    for (const std::vector<Pt>& wall : work.walls)
        if (!mesh.add_chain(wall, kWallLayer, false)) return failed();
    for (const std::vector<Pt>& mark : work.marks)
        if (!mesh.add_chain(mark, kMarkLayer, false)) return failed();
    mesh.wind();
    add_inner_points(work, mesh);
    std::vector<std::uint8_t> strip, deck;
    if (!sort_strips(mesh, strip)) return failed();
    name_strips(work, mesh, strip, deck);
    const double t2 = now_ms();
    out.times.triangles_ms = t2 - t1;
    const Ground ground = lay_ground(work, mesh, strip);
    name_steep(work, mesh, strip, ground);
    out.times.surface_ms = now_ms() - t2;
    out.times.heights_ms += out.times.surface_ms;
    if (!take_border(work, mesh, strip, out)) return failed();
    finish(mesh, strip, deck, ground, out);
    if (!describe_border(work, mesh, strip, deck, out)) return failed();
    add_sweeps(work, ground, out);
    return out;
}

JunctionSurface build_junction(const Junction& junction) {
    JAGE_PROFILE_ZONE("roads.junction", "roads");
    const auto all = junction.things.size();
    std::vector<std::uint32_t> rounded;
    auto first = build_once(junction,RoadAnswer::Round,all,&rounded);
    if (rounded.empty() || first.faults.empty() || first.faults.back().kind != FaultKind::failed) return first;
    // Keep every other kerb where a single change suffices. Bound the number of builds for long rows.
    for (auto answer : {RoadAnswer::Narrow,RoadAnswer::Island,RoadAnswer::Stand}) {
        if (rounded.size() > 1 && rounded.size() <= 8) for (const auto i : rounded) {
            auto next = build_once(junction,answer,i,nullptr);
            if (!next.triangles.empty() && !has_errors(next)) return next;
        }
        auto next = build_once(junction,answer,all,nullptr);
        if (!next.triangles.empty() && !has_errors(next)) return next;
    }
    return first;
}

}  // namespace jage::roads
JAGE_FP_STRICT_END
