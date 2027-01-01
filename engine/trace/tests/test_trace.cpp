#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/core/rng.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/test/test.hpp"
#include "jage/trace/scene.hpp"
#include "jage/trace/sky.hpp"

namespace t = jage::trace;
namespace dm = jage::core::detmath;

namespace {
constexpr double kPi = 3.141592653589793;
constexpr std::string_view kPinned = "ac7a4539e9c8f0fece1ec30aab37a50bc184e12328343e8874a03157f120451c";  // the same on every system
constexpr t::Light kSolid{0, 0, 0}, kHole{1, 1, 1};

std::array<float, 3> narrow(t::Vec3 p) { return {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)}; }

// A closed unit sphere, its front outside.
std::vector<t::Corners> sphere(int rows, int columns) {
    const auto at = [&](int r, int c) {
        const double a = kPi * r / rows, b = 2 * kPi * (c % columns) / columns;
        const double ring = r == 0 || r == rows ? 0 : dm::sin(a);
        return narrow({ring * dm::cos(b), dm::cos(a), ring * dm::sin(b)});
    };
    std::vector<t::Corners> out;
    for (int r = 0; r < rows; ++r) for (int c = 0; c < columns; ++c) {
        if (r > 0) out.push_back({at(r, c), at(r, c + 1), at(r + 1, c)});
        if (r + 1 < rows) out.push_back({at(r + 1, c), at(r, c + 1), at(r + 1, c + 1)});
    }
    return out;
}
// A cube from 0 to 1, its front outside.
std::vector<t::Corners> cube() {
    std::vector<t::Corners> out;
    for (std::size_t axis = 0; axis < 3; ++axis) for (const float side : {0.0f, 1.0f}) {
        const std::size_t u = (axis + 1) % 3, v = (axis + 2) % 3;
        const auto p = [&](float a, float b) { std::array<float, 3> q{}; q[axis] = side; q[u] = a; q[v] = b; return q; };
        t::Corners one{p(0, 0), p(1, 0), p(1, 1)}, two{p(0, 0), p(1, 1), p(0, 1)};
        if (side == 0) { std::swap(one[1], one[2]); std::swap(two[1], two[2]); }
        out.push_back(one);
        out.push_back(two);
    }
    return out;
}
std::shared_ptr<t::TriangleTree> tree_of(const std::vector<t::Corners>& triangles) {
    auto tree = std::make_shared<t::TriangleTree>();
    for (const t::Corners& c : triangles) tree->add(c);
    tree->build();
    return tree;
}
// `size` along the axes at `at`
t::Placed block(std::array<float, 3> at, std::array<float, 3> size) {
    const std::array<float, 16> m{size[0], 0, 0, 0, 0, size[1], 0, 0, 0, 0, size[2], 0, at[0], at[1], at[2], 1};
    return t::Placed(m.data());
}
t::Vec3 direction(jage::core::Rng& rng) {
    const double z = 2 * rng.uniform() - 1, a = 2 * kPi * rng.uniform(), r = std::sqrt(1 - z * z);
    return {r * dm::cos(a), r * dm::sin(a), z};
}

// A street corner: ground, two houses, one of them turned, a bush with holes and a pane of glass.
struct Corner {
    t::Scene scene;
    std::vector<t::Receiver> receivers;
    Corner() {
        const auto box = tree_of(cube());
        const auto ball = tree_of(sphere(24, 32));
        (void)scene.add(box, block({-20, -1, -20}, {40, 1, 40}));
        (void)scene.add(box, block({-8, 0, -6}, {5, 9, 7}));
        const float c = static_cast<float>(dm::cos(0.5)), s = static_cast<float>(dm::sin(0.5));
        const std::array<float, 16> turned{6 * c, 0, -6 * s, 0, 0, 7, 0, 0, 5 * s, 0, 5 * c, 0, 2, 0, -5, 1};
        (void)scene.add(box, t::Placed(turned.data()));
        const std::uint32_t bush = scene.add(ball, block({0, 1, 2}, {1, 1, 1}), true);
        (void)scene.add(box, block({-3, 0, 3}, {3, 2.5f, 0.02f}), true);
        scene.build([bush](const t::Crossing& x) -> t::Light {
            if (x.item == bush) return x.triangle % 3 == 0 ? kHole : kSolid;
            return x.front ? t::Light{0.5f, 0.75f, 0.25f} : kHole;
        });
        for (int i = 0; i < 20; ++i) for (int k = 0; k < 20; ++k) {
            const double x = -9.7 + i * 0.97, z = -9.3 + k * 0.97;
            receivers.push_back({{x, 0, z}, {0, 1, 0}});
            receivers.push_back({{x, 1.5, z}, {}});
        }
    }
};
std::string digest(const std::vector<t::SkyLight>& light) {
    jage::core::Sha256Stream h;
    for (const t::SkyLight& l : light)
        for (const float v : {l.open, l.toward[0], l.toward[1], l.toward[2], l.back}) {
            const auto bits = std::bit_cast<std::uint32_t>(v);
            const std::array<std::uint8_t, 4> bytes{static_cast<std::uint8_t>(bits), static_cast<std::uint8_t>(bits >> 8), static_cast<std::uint8_t>(bits >> 16), static_cast<std::uint8_t>(bits >> 24)};
            h.update(std::span<const std::uint8_t>(bytes));
        }
    return h.finish().hex();
}
}  // namespace

JAGE_TEST(tree, a_ray_meets_what_a_look_at_every_triangle_finds) {
    jage::core::Rng rng = jage::core::Rng::stream(7, "trace.tests");
    std::vector<t::Corners> soup;
    for (int i = 0; i < 3000; ++i) {
        const t::Vec3 at{rng.uniform() * 20 - 10, rng.uniform() * 4, rng.uniform() * 20 - 10};
        const double size = i % 50 == 0 ? 8 : 0.4;
        soup.push_back({narrow(at), narrow(at + direction(rng) * size), narrow(at + direction(rng) * size)});
    }
    soup.push_back(soup.front());  // twice the same: the lower number counts
    const auto tree = tree_of(soup);
    std::vector<t::TriangleTree> alone(soup.size());
    for (std::size_t i = 0; i < soup.size(); ++i) { alone[i].add(soup[i]); alone[i].build(); }
    int met = 0, wrong = 0;
    for (int k = 0; k < 400; ++k) {
        const t::Vec3 o{rng.uniform() * 24 - 12, rng.uniform() * 6 - 1, rng.uniform() * 24 - 12}, d = direction(rng) * (k % 3 == 0 ? 0.001 : 7.0);
        t::Met want, got;
        want.t = got.t = 1e9;
        bool any = false;
        for (std::uint32_t i = 0; i < alone.size(); ++i) if (alone[i].nearest(o, d, want)) { want.triangle = i; any = true; }
        const bool hit = tree->nearest(o, d, got);
        met += any ? 1 : 0;
        wrong += hit != any || (hit && (got.t != want.t || got.triangle != want.triangle || got.front != want.front)) ? 1 : 0;
        wrong += tree->any(o, d, 1e9) != any || (any && tree->any(o, d, want.t)) ? 1 : 0;
    }
    JAGE_CHECK(met > 100 && met < 400);
    JAGE_CHECK(wrong == 0);
}

JAGE_TEST(tree, triangles_that_moved_are_met_as_in_a_tree_built_anew) {
    jage::core::Rng rng = jage::core::Rng::stream(11, "trace.tests");
    std::vector<t::Corners> ball = sphere(24, 32);
    const auto tree = tree_of(ball);
    for (std::size_t i = 0; i < ball.size(); ++i) for (auto& p : ball[i]) { const float turn = p[1] * 2; p = {p[0] * 3 + turn, p[1] * 0.5f - 4, p[2] + turn}; }
    tree->refit([&](std::uint32_t number, t::Corners& c) { c = ball[number]; });
    const auto anew = tree_of(ball);
    int met = 0, wrong = 0;
    for (int k = 0; k < 2000; ++k) {
        const t::Vec3 o{rng.uniform() * 12 - 6, rng.uniform() * 4 - 6, rng.uniform() * 8 - 4}, d = direction(rng);
        t::Met want, got;
        want.t = got.t = 1e9;
        t::Vec3 normal;
        const bool any = anew->nearest(o, d, want), hit = tree->nearest(o, d, got, normal);
        met += any ? 1 : 0;
        const t::Corners& c = ball[want.triangle];
        const t::Vec3 plane = t::cross(t::wide(c[1]) - t::wide(c[0]), t::wide(c[2]) - t::wide(c[0]));
        wrong += hit != any || (hit && (got.t != want.t || got.triangle != want.triangle || normal.x != plane.x || normal.y != plane.y || normal.z != plane.z)) ? 1 : 0;
    }
    JAGE_CHECK(met > 200 && wrong == 0);
}

JAGE_TEST(tree, no_ray_slips_through_an_edge_or_a_corner) {
    const std::vector<t::Corners> ball = sphere(12, 16);
    const auto tree = tree_of(ball);
    int lost = 0, rays = 0;
    for (const t::Vec3 o : {t::Vec3{0, 0, 0}, t::Vec3{0.1, -0.2, 0.05}})
        for (const t::Corners& c : ball)
            for (const double share : {0.0, 0.25, 0.5, 1.0 / 3}) for (std::size_t e = 0; e < 3; ++e) {
                const t::Vec3 a = t::wide(c[e]), b = t::wide(c[(e + 1) % 3]);
                t::Met m;
                m.t = 1e9;
                ++rays;
                lost += tree->nearest(o, a + (b - a) * share - o, m) && !m.front && std::fabs(m.t - 1) < 1e-9 ? 0 : 1;
            }
    JAGE_CHECK(rays > 7000);
    JAGE_CHECK(lost == 0);
}

JAGE_TEST(tree, equal_triangles_and_empty_trees_build) {
    JAGE_CHECK(!tree_of({})->any({0, 0, 0}, {1, 0, 0}, 1e9));
    const auto tree = tree_of(std::vector<t::Corners>(5000, t::Corners{{{0, 0, 0}, {1, 0, 0}, {0, 1, 0}}}));
    t::Met m;
    m.t = 10;
    JAGE_CHECK(tree->nearest({0.2, 0.2, 3}, {0, 0, -1}, m) && m.t == 3 && m.triangle == 0 && m.front);
}

JAGE_TEST(scene, a_hit_over_turned_scaled_and_mirrored_meshes_says_where_and_which_side) {
    const auto box = tree_of(cube());
    t::Scene scene;
    // mirrored in x and stretched: it covers x from -4 to -2
    const std::array<float, 16> mirrored{-2, 0, 0, 0, 0, 3, 0, 0, 0, 0, 1, 0, -2, 0, 0, 1};
    const std::array<float, 16> quarter{0, 0, -1, 0, 0, 1, 0, 0, 1, 0, 0, 0, 5, 0, 1, 1};  // a quarter turn about y: x 5 to 6, z 0 to 1
    const std::array<float, 16> flat{1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    JAGE_CHECK(scene.add(box, t::Placed(mirrored.data())) == 0 && scene.add(box, t::Placed(quarter.data())) == 1 && scene.add(box, t::Placed(flat.data())) == 2);
    scene.build();
    JAGE_CHECK(scene.triangles() == 24);
    t::Hit hit;
    JAGE_CHECK(scene.nearest({0, 0.5, 0.4}, {-1, 0, 0}, 1e9, hit));
    JAGE_CHECK(hit.at.item == 0 && std::fabs(hit.t - 2) < 1e-6 && hit.at.front && hit.normal.x > 0);
    JAGE_CHECK(scene.nearest({0, 0.5, 0.4}, {2, 0, 0}, 1e9, hit));
    JAGE_CHECK(hit.at.item == 1 && std::fabs(hit.t - 2.5) < 1e-6 && hit.at.front && hit.normal.x < 0);
    for (const double x : {-3.0, 5.5}) JAGE_CHECK(scene.nearest({x, 0.5, 0.4}, {0.3, 0.1, 1}, 1e9, hit) && !hit.at.front);  // from inside
    JAGE_CHECK(!scene.nearest({0, 0.5, 0.4}, {-1, 0, 0}, 1.9, hit));
    JAGE_CHECK(scene.passes({0, 0.5, 0.4}, {-1, 0, 0}, 1.9) == kHole && scene.passes({0, 0.5, 0.4}, {-1, 0, 0}, 2.1) == kSolid);
}

JAGE_TEST(scene, a_hole_lets_a_ray_through_and_glass_tints_it) {
    const t::Corners sheet{{{0, 0, 0}, {4, 0, 0}, {0, 4, 0}}};
    const auto one = tree_of({sheet});
    t::Scene scene;
    for (const float z : {-1.0f, -2.0f, -3.0f, -4.0f}) (void)scene.add(one, block({0, 0, z}, {1, 1, 1}), z > -4);
    // 0: a hole where u is small; 1 and 2: glass; 3: solid
    scene.build([](const t::Crossing& x) -> t::Light {
        if (x.item == 0) return x.u < 0.25 ? kHole : kSolid;
        return x.item == 1 ? t::Light{0.5f, 1, 0.25f} : t::Light{0.5f, 0.5f, 1};
    });
    t::Hit hit;
    t::Light passed{};
    JAGE_CHECK(scene.nearest({2, 1, 0}, {0, 0, -1}, 9, hit) && hit.at.item == 0);
    JAGE_CHECK(scene.nearest({0.5, 1, 0}, {0, 0, -1}, 9, hit) && hit.at.item == 1 && hit.through == (t::Light{0.5f, 1, 0.25f}));
    JAGE_CHECK(scene.nearest_solid({0.5, 1, 0}, {0, 0, -1}, 9, hit, passed) && hit.at.item == 3 && passed == (t::Light{0.25f, 0.5f, 0.25f}));
    JAGE_CHECK(scene.passes({0.5, 1, 0}, {0, 0, -1}, 9) == kSolid && scene.passes({0.5, 1, 0}, {0, 0, -1}, 3.5) == (t::Light{0.25f, 0.5f, 0.25f}));
    JAGE_CHECK(scene.passes({2, 1, 0}, {0, 0, -1}, 3.5) == kSolid && scene.passes({0.5, 1, 0}, {0, 0, -1}, 1.5) == kHole);
    // three panes in one box, kept farthest first: the product is taken nearest first, which its last bit shows
    t::Scene panes;
    (void)panes.add(tree_of({{{{0, 0, -3}, {4, 0, 0}, {0, 4, 0}}}, {{{0, 0, -1.5f}, {4, 0, 0}, {0, 4, -3}}}, {{{0, 0, 0}, {4, 0, -3}, {0, 4, -3}}}}), block({0, 0, 0}, {1, 1, 1}), true);
    constexpr std::array<float, 3> kTints{0.9f, 0.7f, 0.3f};
    panes.build([&](const t::Crossing& x) { const float v = kTints[x.triangle]; return t::Light{v, v, v}; });
    const float nearest_first = kTints[2] * kTints[1] * kTints[0];
    JAGE_CHECK(nearest_first != kTints[0] * kTints[1] * kTints[2]);
    JAGE_CHECK(panes.passes({0.5, 0.5, 1}, {0, 0, -1}, 9)[0] == nearest_first);
}

JAGE_TEST(sky, a_place_sees_what_the_closed_form_says) {
    t::SkySettings settings;
    settings.rays = 4096;
    const t::SkyRays rays(settings.rays);
    t::Scene empty;
    empty.build();
    const t::SkyLight free = t::sky_at(empty, {{3, 1, 2}, {0, 1, 0}}, settings, rays), probe = t::sky_at(empty, {{3, 1, 2}, {}}, settings, rays);
    JAGE_CHECK(std::fabs(free.open - 1) < 1e-3f && std::fabs(free.toward[1] - 0.5f) < 1e-3f);
    JAGE_CHECK(probe.open == 1 && std::fabs(probe.toward[1]) < 1e-3f && probe.back == 0);
    // at the foot of an endless wall half the sky is left
    const auto box = tree_of(cube());
    t::Scene wall;
    (void)wall.add(box, block({-1, -1e5f, -1e5f}, {1, 2e5f, 2e5f}));
    wall.build();
    const t::SkyLight foot = t::sky_at(wall, {{1e-4, 0, 0}, {0, 1, 0}}, settings, rays);
    JAGE_CHECK(std::fabs(foot.open - 0.5f) < 2e-3f && foot.toward[0] > 0.4f);
    settings.reach = 5;  // what stands further off shades nothing
    JAGE_CHECK(t::sky_at(wall, {{6, 0, 0}, {0, 1, 0}}, settings, rays).open > 0.999f);
    // a probe inside a wall meets the backs of its faces
    const t::SkyLight inside = t::sky_at(wall, {{-0.5, 0, 0}, {}}, {}, rays), beside = t::sky_at(wall, {{0.5, 0, 0}, {}}, {}, rays);
    JAGE_CHECK(inside.open == 0 && inside.back == 1 && beside.back == 0 && std::fabs(beside.open - 0.5f) < 2e-3f);
}

JAGE_TEST(sky, one_and_eight_threads_give_the_pinned_bytes) {
    const Corner corner;
    t::SkySettings settings;
    settings.rays = 256;
    for (const unsigned workers : {2u, 9u}) {
        const jage::jobs::ScopedStart pool(workers);
        std::vector<t::SkyLight> out(corner.receivers.size());
        jage::jobs::Counter done;
        t::trace_sky(corner.scene, corner.receivers, settings, out, done);
        jage::jobs::wait(done);
        const std::string got = digest(out);
        if (got != kPinned) std::printf("digest %s\n", got.c_str());
        JAGE_CHECK(got == kPinned);
    }
}

JAGE_TEST(sky, the_caller_goes_on_while_the_light_is_traced) {
    const jage::jobs::ScopedStart pool(3);
    std::atomic<bool> open{false};
    t::Scene scene;
    (void)scene.add(tree_of(cube()), block({-5, 2, -5}, {10, 1, 10}), true);
    // held until the caller is back, for ten seconds at most: a caller that waits for the light ends as a red test
    scene.build([&open](const t::Crossing&) {
        for (int i = 0; i < 1000 && !open; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        open = true;
        return kSolid;
    });
    const std::array<t::Receiver, 2> receivers{{{{0, 0, 0}, {0, 1, 0}}, {{1, 0, 0}, {0, 1, 0}}}};
    std::array<t::SkyLight, 2> out{};
    jage::jobs::Counter done;
    t::trace_sky(scene, receivers, {}, out, done);
    JAGE_CHECK(!open.exchange(true) && !done.done());
    jage::jobs::wait(done);
    JAGE_CHECK(out[0].open > 0 && out[0].open < 0.2f);
}
