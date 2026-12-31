// The surface for any set of road arms (manual 60, "Junctions"): random sets against exact counts.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numbers>
#include <string>

#include "junction_draw.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/rng.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/test/test.hpp"

#include "junction_sets.hpp"

namespace {
struct Totals {
    std::size_t sets = 0, vertices = 0, triangles = 0, things = 0, sweeps = 0;
    std::uint64_t bytes = 0;
    SurfaceCheck check;
    std::array<std::size_t, 9> kinds{};
    std::size_t without = 0, named = 0, ends = 0, wrong_ends = 0, wrong_heights = 0, over = 0, unnamed = 0;
    double outline = 0, mesh = 0, heights = 0, surface = 0, most = 0;
};

[[nodiscard]] Totals run_sets(std::uint64_t first, std::size_t count, bool speak, Climbs climbs = Climbs::steep) {
    Totals sum;
    const char* only = std::getenv("JAGE_ROADS_SET");
    const char* pictures = std::getenv("JAGE_ROADS_PICTURES");
    for (std::uint64_t seed = first; seed < first + count; ++seed) {
        if (only && std::strtoull(only, nullptr, 10) != seed) continue;
        const Junction in = random_set(seed, climbs);
        const JunctionSurface s = build_junction(in);
        const SurfaceCheck c = check_surface(s);
        ++sum.sets;
        if (std::getenv("JAGE_ROADS_SAY"))
            for (const Fault& f : s.faults) std::printf("%s %llu %.1f %.1f %s\n", climbs == Climbs::town ? "TOWN" : "SAY", static_cast<unsigned long long>(seed), f.at.x - static_cast<double>(s.origin_x), f.at.z - static_cast<double>(s.origin_z), f.problem.sentence.c_str());
        if (pictures && (only || !c.sound() || s.triangles.empty())) write_picture(s, in, std::string(pictures) + (climbs == Climbs::town ? "/town-" : "/set-") + std::to_string(seed) + ".svg");
        if (s.triangles.empty()) ++sum.without;
        if (speak && (!c.sound() || s.triangles.empty()))
            for (const Fault& f : s.faults) std::printf("      %s (%.1f %.1f)\n", f.problem.sentence.c_str(), f.at.x, f.at.z);
        if (speak && (!c.sound() || s.triangles.empty()))
            std::printf("    set %llu: arms %zu things %zu twice %u gaps %u flat %u kerbs %u faces %u\n", static_cast<unsigned long long>(seed), in.arms.size(), in.things.size(), c.twice, c.gaps, c.flat,
                        c.crossing_kerbs, c.open_faces);
        sum.named += !s.faults.empty();
        for (const Fault& f : s.faults) ++sum.kinds[static_cast<std::size_t>(f.kind)];
        for (const ArmSweep& w : s.sweeps) ++sum.ends, sum.wrong_ends += !own_section(in, s, w), sum.wrong_heights += !own_height(in, s, w);
        const Steepness steep = steepness(in, s);
        sum.over += steep.over;
        sum.unnamed += steep.unnamed;
        sum.check.twice += c.twice;
        sum.check.gaps += c.gaps;
        sum.check.flat += c.flat;
        sum.check.crossing_kerbs += c.crossing_kerbs;
        sum.check.open_faces += c.open_faces;
        sum.vertices += s.vertices.size();
        sum.triangles += s.triangles.size() / 3;
        sum.bytes += s.held_bytes();
        sum.things += in.things.size();
        sum.sweeps += s.sweeps.size();
        sum.outline += s.times.outline_ms;
        sum.mesh += s.times.triangles_ms;
        sum.heights += s.times.heights_ms;
        sum.surface += s.times.surface_ms;
        sum.most = std::max(sum.most, s.times.outline_ms + s.times.triangles_ms + s.times.heights_ms);
    }
    return sum;
}

void prove(Climbs climbs) {
    const char* more = std::getenv("JAGE_ROADS_SETS");
    const std::size_t count = more ? static_cast<std::size_t>(std::strtoull(more, nullptr, 10)) : climbs == Climbs::town ? 150 : 300;
    const auto start = std::chrono::steady_clock::now();
    const Totals t = run_sets(1, count, true, climbs);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), n = static_cast<double>(std::max<std::size_t>(t.sets, 1));
    std::printf("    %zu sets in %.2f s: per set %.0f vertices, %.0f triangles, %.0f KB; outline %.2f ms, triangles %.2f ms, heights %.2f ms (%.2f on the triangles), most %.1f ms\n", t.sets, seconds,
                static_cast<double>(t.vertices) / n, static_cast<double>(t.triangles) / n, static_cast<double>(t.bytes) / n / 1024, t.outline / n, t.mesh / n, t.heights / n, t.surface / n, t.most);
    std::printf("    without a surface %zu, with a named problem %zu, twice %u, gaps %u, flat %u, kerbs %u, faces %u\n", t.without, t.named, t.check.twice, t.check.gaps, t.check.flat,
                t.check.crossing_kerbs, t.check.open_faces);
    std::printf("    named: input %zu, not alone %zu, cut off %zu, no lane %zu, too close %zu, step %zu, steep %zu, failed %zu; ends %zu, not the arm's own %zu\n", t.kinds[0], t.kinds[1], t.kinds[2], t.kinds[3],
                t.kinds[4], t.kinds[5], t.kinds[6], t.kinds[7], t.ends, t.wrong_ends);
    std::printf("    above the bound %zu triangles, without a name %zu; ends not at the arm's own height %zu\n", t.over, t.unnamed, t.wrong_heights);
    JAGE_CHECK(t.without == 0);
    JAGE_CHECK(t.check.sound());
    JAGE_CHECK(t.wrong_ends == 0 && t.wrong_heights == 0);
    JAGE_CHECK(t.unnamed == 0);
    const auto named = [&](FaultKind kind) { return t.kinds[static_cast<std::size_t>(kind)]; };
    JAGE_CHECK(named(FaultKind::input) == 0 && named(FaultKind::failed) == 0 && named(FaultKind::cut_off) == 0 && named(FaultKind::too_close) == 0 && named(FaultKind::no_lane) == 0);
}

}  // namespace

JAGE_TEST(junction, a_row_at_two_overlapping_edges_names_the_kerb_that_cannot_join) {
    for (const auto climb : {Climbs::steep,Climbs::town}) {
        const auto in = random_set(120,climb);
        const auto surface = build_junction(in);
        JAGE_CHECK(!surface.triangles.empty() && check_surface(surface).sound());
        JAGE_CHECK(std::ranges::any_of(surface.faults, [](const Fault& f) {
            return f.kind == FaultKind::answer && f.first == 0 && !f.problem.item.empty() &&
                   f.problem.sentence.find("narrow") != std::string::npos;
        }));
    }
}

JAGE_TEST(junction, random_sets_have_one_surface) { prove(Climbs::steep); }

JAGE_TEST(junction, random_sets_with_a_towns_heights) { prove(Climbs::town); }

// The pin is the same on every platform, with one thread and with four.
JAGE_TEST(junction, the_same_sets_give_the_same_bytes) {
    const auto all = [](unsigned workers) {
        std::vector<std::uint64_t> each(300);
        const jage::jobs::ScopedStart pool(workers);
        jage::jobs::Counter done;
        jage::jobs::parallel_for({.name = "roads.junction", .subsystem = "roads", .count = each.size(), .batch = 5, .fn = [&](std::size_t begin, std::size_t end) {
            for (std::size_t i = begin; i < end; ++i) each[i] = build_junction(random_set(i + 1, i % 2 ? Climbs::town : Climbs::steep)).digest();
        }, .signal = &done});
        jage::jobs::wait(done);
        std::string bytes(each.size() * sizeof(each[0]), '\0');
        std::memcpy(bytes.data(), each.data(), bytes.size());
        return jage::core::fnv1a64(bytes);
    };
    const std::uint64_t one = all(1), four = all(4);
    std::printf("    digest %016llx\n", static_cast<unsigned long long>(one));
    JAGE_CHECK(one == four);
    JAGE_CHECK(one == 0xb0a8d920dde2b753ULL);
}

// The counts prove something: each planted fault turns its own one red.
JAGE_TEST(junction, the_check_finds_planted_faults) {
    const Junction in = random_set(4);
    const JunctionSurface whole = build_junction(in);
    JAGE_CHECK(!whole.triangles.empty() && check_surface(whole).sound());
    const auto drop = [](JunctionSurface& s, SurfaceStrip strip) {
        StripRange& r = s.strips[static_cast<std::size_t>(strip)];
        const auto from = s.triangles.begin() + static_cast<std::ptrdiff_t>(3 * r.first);
        s.triangles.erase(from, from + 3);
        --r.count;
        for (std::size_t k = static_cast<std::size_t>(strip) + 1; k < kStripCount; ++k) --s.strips[k].first;
    };
    JunctionSurface hole = whole;
    drop(hole, SurfaceStrip::road);
    JAGE_CHECK(check_surface(hole).gaps > 0);
    JunctionSurface open = whole;
    drop(open, SurfaceStrip::kerb_face);
    JAGE_CHECK(check_surface(open).open_faces > 0 && check_surface(open).gaps == 0);
    // one triangle laid a second time in the place of its neighbour
    JunctionSurface twice = whole;
    std::copy_n(twice.triangles.begin(), 3, twice.triangles.begin() + 3);
    JAGE_CHECK(check_surface(twice).twice == 3);
    // a kerb's point pushed 0.3 m into the road crosses its own back line or turns a triangle over
    JunctionSurface crossed = whole;
    const std::uint32_t v = crossed.kerbs.front().high[crossed.kerbs.front().high.size() / 2];
    crossed.vertices[v].x += 307;
    crossed.vertices[v].z += 307;
    const SurfaceCheck c = check_surface(crossed);
    JAGE_CHECK(c.crossing_kerbs > 0 && c.gaps > 0);
    // two roads laid over each other as two sweeps: every inner edge is sound, the borders cross
    JunctionSurface sweeps;
    for (const double angle : {0.0, 8.0}) {
        const Arm arm = arm_of("w", {0, 0, radians(angle), 0, 60, 7});
        std::vector<std::array<std::int32_t, 2>> left, right;
        const auto base = static_cast<std::uint32_t>(sweeps.vertices.size());
        for (const ArmPoint& p : arm.points)
            for (const double off : {-3.5, 3.5}) {
                const SurfaceVertex at{static_cast<std::int32_t>(std::floor((p.at.x + p.direction.z * off) * 1024 + 0.5)), static_cast<std::int32_t>(std::floor((p.at.z - p.direction.x * off) * 1024 + 0.5)), 0};
                sweeps.vertices.push_back(at);
                (off < 0 ? right : left).push_back({at.x, at.z});
            }
        for (std::uint32_t i = 0; i + 1 < arm.points.size(); ++i) {
            const std::uint32_t r = base + 2 * i;
            sweeps.triangles.insert(sweeps.triangles.end(), {r, r + 2, r + 3, r, r + 3, r + 1});
        }
        right.insert(right.end(), left.rbegin(), left.rend());
        sweeps.border.push_back(right);
    }
    sweeps.strips[0].count = static_cast<std::uint32_t>(sweeps.triangles.size() / 3);
    const SurfaceCheck red = check_surface(sweeps);
    JAGE_CHECK(red.twice == 0 && red.flat == 0 && red.gaps > 0);
    std::printf("    two sweeps at 8 degrees: %u places where their borders cross or are two; the same roads as one area: %u\n", red.gaps,
                check_surface(build_junction({{arm_of("a", {0, 0, 0, 0, 100, 7}), arm_of("b", {0, 0, radians(8), 0, 100, 7})}, {}, {}, {}, 6, {}})).gaps);
}

// Two arms at 5 degrees, one climbs by 5 %, one falls by 5 %: a wall parts them, no cliff.
JAGE_TEST(junction, arms_that_climb_apart_get_a_wall) {
    const auto roads = [](double climb) {
        Junction in{{arm_of("up", {0, 0, 0, 0, 200, 7}, {0, 0, climb}), arm_of("down", {0, 0, radians(5), 0, 200, 7}, {0, 0, -climb})}, {}, {}, {}, 6, {}};
        return in;
    };
    const Junction in = roads(0.05);
    const JunctionSurface s = build_junction(in);
    JAGE_CHECK(!s.triangles.empty() && check_surface(s).sound());
    const auto step = std::ranges::find_if(s.faults, [](const Fault& f) { return f.kind == FaultKind::step; });
    JAGE_CHECK(step != s.faults.end());
    if (step == s.faults.end()) return;
    JAGE_CHECK(step->first == 0 && step->second == 1 && step->amount > 1.0 && step->problem.sentence.find("up") != std::string::npos && step->problem.sentence.find("wall") != std::string::npos);
    JAGE_CHECK(s.strips[static_cast<std::size_t>(SurfaceStrip::wall)].count > 0);
    const Steepness steep = steepness(in, s);
    JAGE_CHECK(steep.over == 0);
    std::printf("    %s\n", step->problem.sentence.c_str());
    const JunctionSurface flat = build_junction(roads(0));
    JAGE_CHECK(flat.faults.empty() && flat.strips[static_cast<std::size_t>(SurfaceStrip::wall)].count == 0);
}
