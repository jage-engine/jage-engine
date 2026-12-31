// The heights of the arms: all are lifted together, and where two cannot share one surface they part.
#include <limits>

#include "junction_area.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::roads::area {
namespace {

constexpr double kOwn = 0.01, kBend = 4.0, kJoin = 2.0;
constexpr double kDivider = 0.4, kWalkSlope = 0.25, kAgree = 0.05, kNose = 0.45;
// Below this width the wedge between two arms is closed again.
constexpr double kOpen = 2.0 * kDivider + 0.3;

constexpr double kFree = std::numeric_limits<double>::max();

[[nodiscard]] double kept(double v) noexcept { return std::isfinite(v) ? std::clamp(v, -1e5, 1e5) : 0.0; }

// One row of an arm beside another arm.
struct Beside {
    std::size_t k = 0;
    Near near;
    // Between the middle lines, and between the edges; and how far the corner between them joins their edges.
    double middle = 0, gap = 0, joined = 0;
    V2 between;
};

// Two arms on the way from the place where they are nearest.
struct Meeting {
    std::uint32_t a = 0, b = 0;
    int way = 1;
    std::vector<Beside> rows;
    // Rows from here on do not pull on each other.
    std::size_t apart = std::numeric_limits<std::size_t>::max();
    // Before this row their centre lines still cross, so no wall can tell one side from the other.
    std::size_t first = 1;
};

// The rows of arm a beside arm b from the first to the last of `span`, both ways from their nearest place between.
void meet_around(const Work& work, std::uint32_t a, std::uint32_t b, const std::vector<Near>& nears, const std::array<std::size_t, 3>& span, std::vector<Meeting>& out) {
    const auto [low, start, high] = span;
    const ArmLine &la = work.arms[a], &lb = work.arms[b];
    const double radius = pair_radius(*work.in, a, b);
    for (const int way : {1, -1}) {
        Meeting m{a, b, way, {}};
        for (std::size_t k = start;; k = way > 0 ? k + 1 : k - 1) {
            const Near& near = nears[k];
            const V2 foot = lb.at(near.metre), to = foot - la.centre[k];
            // an arm is as wide toward the other one as its row reaches in that direction
            const double turned = near.distance > 0.01 ? std::fabs(dot(to, la.left[k])) / near.distance : 1.0;
            const double half_a = std::max(0.05, turned * la.half[dot(to, la.left[k]) >= 0 ? kLeft : kRight][k]), half_b = lb.half_at(near.sideways >= 0 ? kLeft : kRight, near);
            const double gap = near.distance - half_a - half_b;
            if (gap > 12.0 || (near.beyond && k != start)) break;
            V2 along_b;
            (void)lb.at(near.metre, &along_b);
            double run = near.metre - nears[start].metre;
            if (lb.ring && std::fabs(run) > lb.length * 0.5) run = -run;
            const V2 da = la.along[k] * static_cast<double>(way), db = along_b * (run < 0 ? -1.0 : 1.0);
            const double open = std::fabs(cross(da, db)) / std::max(1e-6, 1.0 + dot(da, db));
            // the gap is the one at the row's edge point, which lies ahead of the centre when the arms are at an angle
            const V2 to_b = near.distance > 0.01 ? to * (1.0 / near.distance) : V2{};
            const V2 edge = la.left[k] * (dot(to, la.left[k]) >= 0 ? half_a / std::max(turned, 0.1) : -half_a / std::max(turned, 0.1));
            const V2 ahead = (edge - to_b * dot(edge, to_b)) * (std::clamp(1.0 + gap / (half_a + half_b), 0.0, 1.0) * std::clamp((turned - 0.5) / 0.3, 0.0, 1.0));
            Near beside = near;
            beside.metre += dot(ahead, along_b);
            beside.metre = lb.ring ? (beside.metre < 0 ? beside.metre + lb.length : beside.metre >= lb.length ? beside.metre - lb.length : beside.metre) : std::clamp(beside.metre, 0.0, lb.length);
            (void)lb.at(beside.metre, nullptr, &beside);
            m.rows.push_back({k, beside, near.distance, gap, 2.0 * std::max(kNose, std::min(radius, 10.0 * open)), la.centre[k] + to * (half_a / (half_a + half_b)) + ahead});
            if (k == (way > 0 ? high : low)) break;
        }
        for (std::size_t i = 2; i < m.rows.size(); ++i)
            if ((m.rows[i].near.sideways >= 0) != (m.rows[i - 1].near.sideways >= 0) && m.rows[i].gap < 0) m.first = i;
        if (m.rows.size() > 2) out.push_back(std::move(m));
    }
}

// Every place where two arms come close: a crescent meets the same road twice.
void meet(const Work& work, std::uint32_t a, std::uint32_t b, std::vector<Meeting>& out) {
    constexpr double back = 6.0;
    const ArmLine &la = work.arms[a], &lb = work.arms[b];
    std::vector<Near> nears;
    std::vector<double> gap;
    for (std::size_t k = 0; k < la.size(); ++k) {
        nears.push_back(lb.nearest(la.centre[k]));
        const bool left = dot(lb.at(nears[k].metre) - la.centre[k], la.left[k]) >= 0;
        gap.push_back(nears[k].distance - la.half[left ? kLeft : kRight][k] - lb.half_at(nears[k].sideways >= 0 ? kLeft : kRight, nears[k]));
    }
    std::vector<std::array<std::size_t, 2>> open;
    for (std::size_t k = 0; k < la.size(); ++k) {
        if (gap[k] > 12.0) continue;
        const std::size_t first = k;
        while (k + 1 < la.size() && gap[k + 1] <= 12.0) ++k;
        open.push_back({first, k});
    }
    while (!open.empty()) {
        const auto [first, last] = open.back();
        open.pop_back();
        std::size_t start = first, low = first, high = last;
        for (std::size_t k = first; k <= last; ++k)
            if (nears[k].distance < nears[start].distance) start = k;
        // where the centre lines come back to each other a second meeting begins at the widest row between
        for (std::size_t k = start, widest = start; k <= last && high == last; ++k) {
            if (nears[k].distance > nears[widest].distance) widest = k;
            if (nears[k].distance < nears[widest].distance - back && gap[k] < 1.0) high = widest;
        }
        for (std::size_t k = start, widest = start; low == first; --k) {
            if (nears[k].distance > nears[widest].distance) widest = k;
            if (nears[k].distance < nears[widest].distance - back && gap[k] < 1.0) low = widest;
            if (k == first) break;
        }
        if (high < last) open.push_back({high, last});
        if (low > first) open.push_back({first, low});
        meet_around(work, a, b, nears, {low, start, high}, out);
    }
}

[[nodiscard]] std::vector<Meeting> meetings(const Work& work) {
    // an arm that begins on another one asks that one, not the other way round
    const auto begins_on = [&](std::uint32_t a, std::uint32_t b) {
        const ArmLine &la = work.arms[a], &lb = work.arms[b];
        for (const bool end : {false, true}) {
            if (la.ring || la.open[end]) continue;
            const Near near = lb.nearest(end ? la.centre.back() : la.centre.front());
            if (near.metre > 0.5 && near.metre < lb.length - 0.5 && lb.outside(near) < 1.0) return true;
        }
        return false;
    };
    std::vector<Meeting> out;
    for (std::uint32_t a = 0; a < work.arms.size(); ++a)
        for (std::uint32_t b = a + 1; b < work.arms.size(); ++b) {
            const bool ring_a = work.arms[a].ring, ring_b = work.arms[b].ring;
            if (ring_a && ring_b) continue;
            if (ring_a || (!ring_b && begins_on(b, a) && !begins_on(a, b))) meet(work, b, a, out);
            else meet(work, a, b, out);
        }
    return out;
}

void lift(Work& work, const std::vector<Meeting>& meets) {
    std::vector<std::size_t> first;
    std::size_t n = 0;
    V2 centre{};
    double joints = 0;
    for (const ArmLine& line : work.arms) {
        first.push_back(n);
        n += line.size();
        if (line.ring || line.open[0] == line.open[1]) continue;
        centre = centre + (line.open[1] ? line.centre.front() : line.centre.back());
        joints += 1;
    }
    if (joints > 0) centre = centre * (1.0 / joints);
    // unknowns in the order of their distance from the middle keep the system narrow
    std::vector<std::pair<double, std::uint32_t>> order;
    for (const ArmLine& line : work.arms)
        for (const V2 c : line.centre) order.emplace_back(length(c - centre), static_cast<std::uint32_t>(order.size()));
    std::sort(order.begin(), order.end());
    std::vector<std::uint32_t> place(n);
    for (std::uint32_t i = 0; i < n; ++i) place[order[i].second] = i;
    int lowest = std::numeric_limits<int>::max();
    for (const ArmLine& line : work.arms) lowest = std::min(lowest, line.arm->rank);
    Envelope system(n);
    // fixed heights and the rows at open ends are no unknowns
    std::vector<double> given(n, kFree);
    const auto add = [&](std::span<const std::pair<std::uint32_t, double>> row, double right) {
        std::array<std::pair<std::uint32_t, double>, 3> open;
        std::size_t count = 0;
        for (const auto& [i, w] : row)
            if (given[i] == kFree) open[count++] = {i, w};
            else right -= w * given[i];
        if (count > 0) system.add_row({open.data(), count}, right);
    };
    std::vector<std::vector<WantedHeight>> wants;
    for (std::size_t a = 0; a < work.arms.size(); ++a) {
        const ArmLine& line = work.arms[a];
        const auto id = [&](std::size_t k) { return place[first[a] + k % line.size()]; };
        std::vector<WantedHeight> want;
        for (std::size_t k = 0; k < line.size(); ++k) {
            WantedHeight w = line.arm->height(line.first + line.metre[k]);
            w.height = kept(w.height);
            w.climb = std::clamp(kept(w.climb), -10.0, 10.0);
            want.push_back(w);
            if (w.fixed || (k == 0 && line.open[0]) || (k + 1 == line.size() && line.open[1])) given[id(k)] = w.height;
            for (const std::optional<Model>& m : line.model)
                if (m && (k == m->row || (m->row == 1 ? k == 0 : k + 1 == line.size()))) given[id(k)] = m->middle;
        }
        wants.push_back(std::move(want));
    }
    for (std::size_t a = 0; a < work.arms.size(); ++a) {
        const ArmLine& line = work.arms[a];
        const std::vector<WantedHeight>& want = wants[a];
        const auto id = [&](std::size_t k) { return place[first[a] + k % line.size()]; };
        const double weight = static_cast<double>(1 << (2 * std::clamp<std::int64_t>(std::int64_t{line.arm->rank} - lowest, 0, 4)));
        for (std::size_t k = 0; k < line.size(); ++k) {
            const std::array<std::pair<std::uint32_t, double>, 1> row{{{id(k), kOwn * weight}}};
            add(row, kOwn * weight * want[k].height);
        }
        for (std::size_t k = 0; k < line.spans(); ++k) {
            const std::size_t next = (k + 1) % line.size();
            const double span = (next == 0 ? line.length : line.metre[next]) - line.metre[k];
            const bool end = (k == 0 && line.open[0]) || (k + 1 == line.spans() && line.open[1]);
            const double w = weight * (end ? 8.0 : 1.0);
            const std::array<std::pair<std::uint32_t, double>, 2> row{{{id(k), -w}, {id(k + 1), w}}};
            add(row, w * 0.5 * (want[k].climb + want[next].climb) * span);
        }
        for (std::size_t k = 0; k + (line.ring ? 0 : 2) < line.size(); ++k) {
            const std::array<std::pair<std::uint32_t, double>, 3> row{{{id(k), kBend}, {id(k + 1), -2.0 * kBend}, {id(k + 2), kBend}}};
            add(row, 0.0);
        }
    }
    for (const Meeting& m : meets) {
        const ArmLine& lb = work.arms[m.b];
        for (std::size_t i = 0; i < std::min(m.rows.size(), m.apart); ++i) {
            const Beside& r = m.rows[i];
            // over a wide round corner the ground has room to differ
            const double apart = 1.0 + std::max(0.0, r.gap), w = kJoin * std::clamp(1.0 - (std::max(0.0, r.gap) - r.joined), 0.0, 1.0) / (apart * apart);
            if (w <= 0) continue;
            const std::size_t next = (r.near.index + 1) % lb.size();
            const std::array<std::pair<std::uint32_t, double>, 3> row{
                {{place[first[m.a] + r.k], w}, {place[first[m.b] + r.near.index], -w * (1.0 - r.near.part)}, {place[first[m.b] + next], -w * r.near.part}}};
            add(row, 0.0);
        }
    }
    for (std::uint32_t i = 0; i < n; ++i)
        if (given[i] != kFree) system.add(i, i, 1.0), system.add_right(i, given[i]);
    const std::vector<double> h = system.solve();
    work.heights.assign(work.arms.size(), {});
    work.climbs.assign(work.arms.size(), {});
    for (std::size_t a = 0; a < work.arms.size(); ++a) {
        const ArmLine& line = work.arms[a];
        for (std::size_t k = 0; k < line.size(); ++k) work.heights[a].push_back(h[place[first[a] + k]]);
        for (std::size_t k = 0; k < line.size(); ++k) {
            const std::size_t p = line.ring ? (k + line.size() - 1) % line.size() : k > 0 ? k - 1 : 0, q = line.ring ? (k + 1) % line.size() : std::min(k + 1, line.size() - 1);
            double span = line.metre[q] - line.metre[p];
            if (span <= 0) span += line.length;
            work.climbs[a].push_back((work.heights[a][q] - work.heights[a][p]) / span);
        }
    }
}

[[nodiscard]] double difference(const Work& work, const Meeting& m, const Beside& r) { return work.heights[m.a][r.k] - level_at(work, m.b, r.near); }

[[nodiscard]] bool free_of_others(const Work& work, const Meeting& m, V2 p) {
    for (std::uint32_t c = 0; c < work.arms.size(); ++c)
        if (c != m.a && c != m.b)
            if (const Near near = work.arms[c].nearest(p); !near.beyond && work.arms[c].outside(near) <= 0) return false;
    return true;
}

[[nodiscard]] std::size_t corner_of(const Meeting& m) {
    std::size_t corner = 0;
    while (corner < m.rows.size() && m.rows[corner].gap < 0) ++corner;
    return corner;
}

// The row at which the carriageway between two arms ends.
[[nodiscard]] std::size_t nose_of(const Work& work, const Meeting& m) {
    const ArmLine& line = work.arms[m.a];
    const std::size_t corner = corner_of(m), end = std::min(m.rows.size(), m.apart);
    std::size_t nose = std::min(corner, end);
    while (nose < end && m.rows[nose].gap < m.rows[nose].joined && line.apart(line.metre[m.rows[nose].k], line.metre[m.rows[corner].k]) < kCornerRun) ++nose;
    return nose;
}

}  // namespace

void Envelope::add_row(std::span<const std::pair<std::uint32_t, double>> row, double right) {
    for (std::size_t p = 0; p < row.size(); ++p) {
        add_right(row[p].first, row[p].second * right);
        for (std::size_t q = 0; q <= p; ++q) {
            const double v = row[p].second * row[q].second;
            add(row[p].first, row[q].first, p != q && row[p].first == row[q].first ? 2.0 * v : v);
        }
    }
}

std::vector<double> Envelope::solve() {
    const std::size_t n = right_.size();
    std::vector<std::size_t> first(n), start(n + 1, 0);
    for (std::size_t i = 0; i < n; ++i) first[i] = i;
    for (const Entry& e : entries_) first[e.i] = std::min(first[e.i], std::size_t{e.j});
    for (std::size_t i = 0; i < n; ++i) start[i + 1] = start[i] + (i - first[i] + 1);
    std::vector<double> a(start[n], 0.0), x = right_;
    for (const Entry& e : entries_) a[start[e.i] + (e.j - first[e.i])] += e.v;
    for (std::size_t i = 0; i < n; ++i) {
        double* const ri = a.data() + start[i];
        for (std::size_t j = first[i]; j <= i; ++j) {
            const double* const rj = a.data() + start[j];
            double sum = ri[j - first[i]];
            for (std::size_t k = std::max(first[i], first[j]); k < j; ++k) sum -= ri[k - first[i]] * rj[k - first[j]];
            ri[j - first[i]] = j == i ? std::sqrt(std::max(sum, 1e-12)) : sum / rj[j - first[j]];
        }
        double sum = x[i];
        for (std::size_t k = first[i]; k < i; ++k) sum -= ri[k - first[i]] * x[k];
        x[i] = sum / ri[i - first[i]];
    }
    for (std::size_t i = n; i-- > 0;) {
        const double* const ri = a.data() + start[i];
        x[i] /= ri[i - first[i]];
        for (std::size_t k = first[i]; k < i; ++k) x[k] -= ri[k - first[i]] * x[i];
    }
    return x;
}

double level_at(const Work& work, std::uint32_t arm, const Near& near, bool climb) noexcept {
    const std::vector<double>& v = climb ? work.climbs[arm] : work.heights[arm];
    return v[near.index] * (1.0 - near.part) + v[(near.index + 1) % v.size()] * near.part;
}

void shares(const Work& work, V2 p, std::vector<Share>& out) {
    constexpr double reach = 14.0;
    out.clear();
    std::vector<double> ratio;
    for (std::uint32_t a = 0; a < work.arms.size(); ++a) {
        const ArmLine& line = work.arms[a];
        const Near near = line.nearest(p);
        const double q = line.outside(near);
        if (q >= reach) continue;
        const double f = 1.0 - q / reach;
        out.push_back({a, f * f * f / (q * q + 0.25), near});
        ratio.push_back(near.distance / std::max(0.1, line.half_at(near.sideways >= 0 ? kLeft : kRight, near)));
    }
    for (const Parting& parting : work.partings) {
        std::size_t a = out.size(), b = out.size();
        for (std::size_t i = 0; i < out.size(); ++i) {
            if (out[i].arm == parting.a) a = i;
            if (out[i].arm == parting.b) b = i;
        }
        if (a == out.size() || b == out.size() || (out[a].near.metre - parting.metre_a) * parting.way < 0 || (out[a].near.metre - parting.metre_end) * parting.way > 0) continue;
        (ratio[a] <= ratio[b] ? out[b] : out[a]).part = 0;
    }
    double sum = 0;
    for (const Share& s : out) sum += s.part;
    if (sum <= 0) return out.clear();
    for (Share& s : out) s.part /= sum;
}

void level_arms(Work& work) {
    work.steepest = 0;
    for (const ArmLine& line : work.arms)
        for (const ArmPoint& p : line.arm->points) work.steepest = std::max(work.steepest, std::fabs(std::clamp(kept(line.arm->height(p.metre).climb), -10.0, 10.0)));
    work.limit = work.steepest <= 0.25 + 1e-9 ? std::min(0.25, work.steepest + 0.06) : work.steepest + 0.06;
    std::vector<Meeting> meets = meetings(work);
    lift(work, meets);
    // Two arms part at the first row from which the way across would be steeper than the area may be, and earlier
    // when one of them could not come back to its own height behind the corner.
    for (int round = 0; round < 24; ++round) {
        bool changed = false;
        for (Meeting& m : meets) {
            const std::size_t nose = nose_of(work, m);
            for (std::size_t i = 1; i <= nose && i < m.rows.size(); ++i) {
                const Beside& r = m.rows[i];
                const double wide = i < nose ? std::max(r.middle, 0.5) : std::max(r.gap, 2.0 * kDivider);
                const double across = std::fabs(difference(work, m, r)) / wide, climb = std::max(std::fabs(work.climbs[m.a][r.k]), std::fabs(level_at(work, m.b, r.near, true)));
                if (std::sqrt(across * across + climb * climb) <= (i < nose ? 0.85 : 1.0) * work.limit || !free_of_others(work, m, r.between)) continue;
                // back to where their heights agree
                std::size_t agree = i - 1;
                while (agree > m.first && std::fabs(difference(work, m, m.rows[agree])) > kAgree) --agree;
                agree = std::max(m.first, agree);
                changed = changed || agree < m.apart;
                m.apart = std::min(m.apart, agree);
                break;
            }
        }
        for (std::uint32_t a = 0; a < work.arms.size() && !changed; ++a) {
            const bool steep = std::any_of(work.climbs[a].begin(), work.climbs[a].end(), [&](double c) { return std::fabs(c) > 0.92 * work.limit; });
            if (!steep) continue;
            Meeting* longest = nullptr;
            std::size_t last = 0;
            double most = 3.0;
            for (Meeting& m : meets) {
                if (m.a != a && m.b != a) continue;
                std::size_t end = 0;
                while (end < std::min(m.rows.size(), m.apart) && m.rows[end].gap < m.rows[end].joined) ++end;
                const double reach = end > 1 ? work.arms[m.a].apart(work.arms[m.a].metre[m.rows[end - 1].k], work.arms[m.a].metre[m.rows[0].k]) : 0.0;
                if (reach > most && end > m.first && free_of_others(work, m, m.rows[end - 1].between)) most = reach, longest = &m, last = end;
            }
            if (!longest) continue;
            longest->apart = std::max(longest->first, last * 3 / 4);
            changed = true;
        }
        if (!changed) break;
        lift(work, meets);
    }
    for (const Meeting& m : meets) {
        const std::size_t corner = corner_of(m);
        const auto needs = [&](std::size_t i) {
            const Beside& r = m.rows[i];
            return i >= m.apart || std::fabs(difference(work, m, r)) > kWalkSlope * std::max(0.3, r.gap - 2.0 * kKerbWidth);
        };
        const std::size_t nose = nose_of(work, m);
        std::size_t from = nose;
        while (from < m.rows.size() && !needs(from)) ++from;
        if (from >= m.rows.size()) continue;
        std::size_t to = from;
        for (std::size_t i = from; i < m.rows.size() && free_of_others(work, m, m.rows[i].between); ++i)
            if (i < corner || needs(i)) to = i;
        const bool narrow = m.rows[from].gap < kOpen;
        if (to == from && !narrow) continue;
        if (std::none_of(m.rows.begin() + static_cast<std::ptrdiff_t>(from), m.rows.begin() + static_cast<std::ptrdiff_t>(to + 1), [&](const Beside& r) { return std::fabs(difference(work, m, r)) > kAgree; })) continue;
        const ArmLine& line = work.arms[m.a];
        Parting& parting = work.partings.emplace_back(m.a, m.b, line.metre[m.rows[from].k], line.metre[m.rows.back().k], m.way, m.rows[std::min(corner, m.rows.size() - 1)].between);
        if (from == nose && nose == m.apart) parting.radius = std::max(kNose, 0.5 * m.rows[from].gap);
        double most = 0;
        V2 at = m.rows[from].between;
        for (std::size_t i = from; i <= to; ++i)
            if (const double d = std::fabs(difference(work, m, m.rows[i])); d > most) most = d, at = m.rows[i].between;
        // the island between the two carriageways, from where the heights agree into the natural corner
        const auto divide = [&](std::size_t first, std::size_t last) {
            Ring right, left;
            V2 p, d;
            const auto put = [&] {
                right.push_back(to_pt(p + right_of(d) * kDivider));
                left.push_back(to_pt(p + left_of(d) * kDivider));
            };
            for (std::size_t i = first; i <= last; ++i) {
                d = unit(m.rows[std::min(i + 1, last)].between - m.rows[i > first ? i - 1 : i].between), p = m.rows[i].between;
                put();
            }
            // arms that end side by side stay divided to the end
            if (m.rows[last].gap < kOpen) p = p + d * 8.0, put();
            right.insert(right.end(), left.rbegin(), left.rend());
            Rings whole;
            if (clip(Op::unite, {right, circle(m.rows[first].between, kDivider)}, {}, whole)) work.dividers.insert(work.dividers.end(), whole.begin(), whole.end());
        };
        for (std::size_t i = from; i < m.rows.size();) {
            if (m.rows[i].gap >= kOpen) {
                ++i;
                continue;
            }
            // a thing may push the edges apart for a few metres; the island ends where they stay apart
            const std::size_t first = i;
            std::size_t last = i;
            bool tall = false;
            for (; i < m.rows.size() && m.rows[i].gap < kOpen + 2.0; ++i)
                if (m.rows[i].gap < kOpen) last = i, tall = tall || std::fabs(difference(work, m, m.rows[i])) > kAgree;
            last = std::min(last + 1, m.rows.size() - 1);
            if (tall) divide(first > from ? first - 1 : first, last);
        }
        std::vector<Pt> wall;
        for (std::size_t i = from; i <= std::min(to + 1, m.rows.size() - 1); ++i) wall.push_back(to_pt(m.rows[i].between));
        wall.erase(std::unique(wall.begin(), wall.end()), wall.end());
        work.walls.push_back(std::move(wall));
        // two meetings of one pair that end at the same row share their wall
        const auto other = std::find_if(work.partings.begin(), work.partings.end() - 1, [&](const Parting& p) { return p.a == m.a && p.b == m.b && p.metre_end == parting.metre_end; });
        if (other != work.partings.end() - 1) {
            const auto said = std::find_if(work.faults->begin(), work.faults->end(), [&](const Fault& f) {
                return f.kind == FaultKind::step && f.first == static_cast<std::int32_t>(m.a) && f.second == static_cast<std::int32_t>(m.b);
            });
            if (said != work.faults->end() && said->amount >= most) continue;
            if (said != work.faults->end()) work.faults->erase(said);
        }
        const std::string &a = line.arm->id, &b = work.arms[m.b].arm->id;
        work.fault(FaultKind::step, a, "points",
                   "Arms " + a + " and " + b + " differ by up to " + in_metres(most) + " in height where they part; a " + (most > 0.3 ? "wall" : "kerb") + " stands between them.", at, static_cast<std::int32_t>(m.a),
                   static_cast<std::int32_t>(m.b), most, Level::warning);
    }
}

}  // namespace jage::roads::area
JAGE_FP_STRICT_END
