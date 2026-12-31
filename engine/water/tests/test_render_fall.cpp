// water.render.fall, the drawn waterfalls (manual 37, "Waterfalls"): no gap from the river over the edge to the pool, the speed the
// simulation says, each part's switch, a river without a drop as before, what stands before a fall, a camera in its spray.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "at_rest.hpp"
#include "fall_capture.hpp"
#include "neighbours.hpp"
#include "ripple_map.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/water/render.hpp"

namespace wa = jage::water;
namespace wd = jage::water::detail;
namespace rn = jage::renderer;
namespace e = jage::ecs;
using jage::scene::Transform;

namespace {
struct Rig {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> r;
    ~Rig() { if (r) wa::detach_renderer(*r); }
};
bool rig(Rig& g) {
    g.dev = jage::test::create_native_device("water-fall-test", false, "waterfalls");
    if (!g.dev) return false;
    g.r = std::make_unique<rn::Renderer>(*g.dev);
    std::string error;
    const bool ready = g.r->init(error);
    if (!ready) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ready);
    if (!ready) return false;
    wa::attach_renderer(*g.r);
    // the spray's pictures come from a job: small frames of a fall until they are drawn
    e::World w;
    const wd::FallScene sc = wd::build_fall_scene(w, *g.r, {wd::FallSite::Lake, wa::OceanTier::Low, 20, 0.5f, false, false});
    for (const wd::FallEye& eye : wd::fall_eyes(20)) if (eye.name == "foot") wd::look_from(w, sc, eye);
    const rn::RenderSettings s = wd::fall_settings(64, 36, wa::OceanTier::Low);
    std::vector<std::uint8_t> px;
    for (int k = 0; k < 20000 && wa::render_stats(*g.r).fall_draws < 4; ++k) {
        jage::scene::TransformSystem transforms;
        (void)transforms.update(w);
        if (g.r->render_to_image(w, s, px, error)) continue;
        std::printf("    %s\n", error.c_str());
        break;
    }
    const bool drawn = wa::render_stats(*g.r).fall_draws == 4;
    JAGE_CHECK(drawn);
    wd::release_fall_scene(*g.r, sc);
    return drawn;
}
constexpr const char* kTier[4] = {"auto", "low", "medium", "high"};
constexpr wa::OceanTier kTiers[3] = {wa::OceanTier::Low, wa::OceanTier::Medium, wa::OceanTier::High};
wd::FallEye eye_of(const char* name, float height) {
    for (const wd::FallEye& eye : wd::fall_eyes(height)) if (eye.name == name) return eye;
    return {};
}
// the picture of one moment after a few frames of it
std::vector<std::uint8_t> picture(e::World& w, rn::Renderer& r, const rn::RenderSettings& s) {
    std::vector<std::uint8_t> px;
    std::string error;
    r.reset_history();
    for (int k = 0; k < 3; ++k) {
        jage::scene::TransformSystem transforms;
        (void)transforms.update(w);
        const bool ok = r.render_to_image(w, s, px, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok);
    }
    return px;
}
int apart(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, std::size_t pixel) {
    int most = 0;
    for (std::size_t c = 0; c < 3; ++c) most = std::max(most, std::abs(static_cast<int>(a[pixel * 4 + c]) - static_cast<int>(b[pixel * 4 + c])));
    return most;
}
std::size_t changed(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, int more_than = 2) {
    if (a.size() != b.size()) return 0;
    std::size_t n = 0;
    for (std::size_t p = 0; p < a.size() / 4; ++p) n += apart(a, b, p) > more_than ? 1u : 0u;
    return n;
}
}  // namespace

// Acceptance: no seam. A closed sheet over a ground of one colour shows it nowhere between the river, the fall and the pool, at each
// tier, into a lake, a river and a sea; one moment is one picture.
JAGE_TEST(fall, no_gap_from_the_river_over_the_edge_to_the_pool) {
    Rig g;
    if (!rig(g)) return;
    std::string error;
    for (std::size_t site = 0; site < wd::kFallSites.size(); ++site)
        for (const wa::OceanTier tier : kTiers) {
            e::World w;
            const wd::FallScene sc = wd::build_fall_scene(w, *g.r, {static_cast<wd::FallSite>(site), tier, 20, 0, true, false});
            const rn::RenderSettings s = wd::fall_settings(480, 270, tier);
            for (const char* name : {"front", "lip", "foot"}) {
                wd::FallJoin join;
                const bool ok = wd::check_fall_joins(w, *g.r, sc, eye_of(name, 20), s, 0.8, join, error);
                std::printf("    into the %s at %s, %s: %u pixels looked at, %u beside the outline, %u show the ground %s%s\n", wd::kFallSites[site], kTier[static_cast<std::size_t>(tier)], name, join.seen, join.outline, join.bare, join.where.c_str(), ok ? "" : error.c_str());
                JAGE_CHECK(ok && join.bare == 0 && join.outline < 4 && join.seen > 300);
                error.clear();
            }
            const std::vector<std::uint8_t> once = picture(w, *g.r, s), again = picture(w, *g.r, s);
            JAGE_CHECK(wa::render_stats(*g.r).falls == 1 && wa::render_stats(*g.r).fall_draws == 4);
            JAGE_CHECK(!once.empty() && once == again);
            wd::release_fall_scene(*g.r, sc);
        }
    JAGE_CHECK(jage::rhi::gpu_error_text(*g.dev).empty());
}

// Acceptance: a river without a drop is byte-equal to today: a WaterFall beside it changes no bit and draws nothing; switched off over a
// cliff the ribbon stays alone.
JAGE_TEST(fall, a_river_without_a_drop_keeps_its_picture) {
    Rig g;
    if (!rig(g)) return;
    for (const wa::OceanTier tier : kTiers) {
        e::World w;
        const wd::FallScene sc = wd::build_fall_scene(w, *g.r, {wd::FallSite::River, tier, 0.2f, 0.5f, false, false});
        wd::look_from(w, sc, {"over", {5, 4, -14}, {0, 0, 0}, 60});
        const rn::RenderSettings s = wd::fall_settings(320, 180, tier);
        const std::vector<std::uint8_t> with = picture(w, *g.r, s);
        JAGE_CHECK(wa::render_stats(*g.r).falls == 0 && wa::render_stats(*g.r).fall_draws == 0 && wa::render_stats(*g.r).surfaces == 1);
        w.remove(sc.river, e::type_id<wa::WaterFall>());
        JAGE_CHECK(!with.empty() && picture(w, *g.r, s) == with);
        wd::release_fall_scene(*g.r, sc);
        const wd::FallScene cliff = wd::build_fall_scene(w, *g.r, {wd::FallSite::River, tier, 20, 0.5f, false, false});
        w.destroy(sc.river);
        w.destroy(sc.camera);
        w.get<wa::WaterFall>(cliff.river)->falls = false;
        wd::look_from(w, cliff, eye_of("front", 20));
        const std::vector<std::uint8_t> ribbon = picture(w, *g.r, s);
        JAGE_CHECK(wa::render_stats(*g.r).falls == 0 && wa::render_stats(*g.r).fall_draws == 0);
        w.get<wa::WaterFall>(cliff.river)->falls = true;
        const std::vector<std::uint8_t> fall = picture(w, *g.r, s);
        JAGE_CHECK(wa::render_stats(*g.r).falls == 1 && changed(ribbon, fall) > 2000);
        wd::release_fall_scene(*g.r, cliff);
    }
}

// Acceptance: water flows at a believable speed: what a frame shows a second after the edge is, a fifteenth of a second later, a
// fifteenth further down the simulation's path; the water's clock alone moves it.
JAGE_TEST(fall, the_sheet_falls_as_fast_as_the_simulation_says) {
    Rig g;
    if (!rig(g)) return;
    for (const wa::OceanTier tier : {wa::OceanTier::Low, wa::OceanTier::High}) {
        e::World w;
        const wd::FallScene sc = wd::build_fall_scene(w, *g.r, {wd::FallSite::Lake, tier, 20, 0.5f, false, false});
        wa::WaterFall& f = *w.get<wa::WaterFall>(sc.river);
        f.foam = 1;
        f.spray = f.mist = f.wet = 0;
        const wd::FallEye eye{"ahead", {0, 11, 22}, {0, 11, 2}, 48};
        wd::look_from(w, sc, eye);
        rn::RenderSettings s = wd::fall_settings(512, 1024, tier);
        // white that clips and the line of a shadow stand still whatever the water does
        s.shadows = false;
        w.get<rn::Camera>(sc.camera)->ev100 = 18;
        constexpr double kStep = 1.0 / 15;
        wa::set_surface_time(w, 10);
        const std::vector<std::uint8_t> first = picture(w, *g.r, s), same = picture(w, *g.r, s);
        wa::set_surface_time(w, 10 + kStep);
        const std::vector<std::uint8_t> next = picture(w, *g.r, s);
        // the rock behind clear water stands still: what differs from the mean of other moments is the water. Each picture has moments of
        // its own, or what their mean has left of the water would stand in both
        constexpr int kMoments = 24;
        std::vector<double> still[2] = {std::vector<double>(first.size() / 4), std::vector<double>(first.size() / 4)};
        for (int m = 0; m < 2 * kMoments; ++m) {
            wa::set_surface_time(w, 12.7 + 1.37 * m);
            const std::vector<std::uint8_t> px = picture(w, *g.r, s);
            JAGE_CHECK(px.size() == first.size());
            if (px.size() != first.size()) return;
            for (std::size_t p = 0; p < px.size() / 4; ++p) still[m % 2][p] += (px[p * 4] + px[p * 4 + 1] + px[p * 4 + 2]) / static_cast<double>(kMoments);
        }
        const auto all = wa::falls_of(w, sc.river);
        JAGE_CHECK(all != nullptr && first == same && first.size() == next.size());
        if (all == nullptr || first.size() != next.size()) return;
        const wa::Fall& fall = all->falls[0];
        // the light of the water `at` seconds after the edge, u metres across
        const auto light = [&](const std::vector<std::uint8_t>& px, const std::vector<double>& mean, double u, double at) {
            std::size_t k = 0;
            while (k + 2 < fall.path.size() && fall.path[k + 1].seconds < at) ++k;
            const wa::FallStep &a = fall.path[k], &b = fall.path[k + 1];
            const double t = (at - a.seconds) / (b.seconds - a.seconds);
            double column = 0, row = 0;
            (void)wd::fall_pixel(eye, s, {a.position.x + (b.position.x - a.position.x) * t + a.across.x * u, a.position.y + (b.position.y - a.position.y) * t, a.position.z + (b.position.z - a.position.z) * t + a.across.z * u}, column, row);
            const double fx = std::floor(column), fy = std::floor(row), tx = column - fx, ty = row - fy;
            const auto value = [&](double x, double y) {
                const std::size_t p = (static_cast<std::size_t>(std::clamp(y, 0.0, s.height - 1.0)) * s.width + static_cast<std::size_t>(std::clamp(x, 0.0, s.width - 1.0))) * 4;
                return static_cast<double>(px[p]) + static_cast<double>(px[p + 1]) + static_cast<double>(px[p + 2]) - mean[p / 4];
            };
            return (1 - ty) * ((1 - tx) * value(fx, fy) + tx * value(fx + 1, fy)) + ty * ((1 - tx) * value(fx, fy + 1) + tx * value(fx + 1, fy + 1));
        };
        // the shift in seconds after which a second picture is most like the first
        const auto moved = [&](const std::vector<std::uint8_t>& after, double from, double& best) {
            double best_shift = 0;
            best = -2;
            for (int k = -12; k <= 48; ++k) {
                const double shift = k / 480.0;
                double aa = 0, bb = 0, ab = 0;
                for (double at = from; at < from + 0.4; at += 0.008) {
                    double ma = 0, mb = 0;
                    for (int c = -20; c <= 20; ++c) { ma += light(first, still[0], c * 0.11, at) / 41; mb += light(after, still[1], c * 0.11, at + shift) / 41; }
                    for (int c = -20; c <= 20; ++c) {
                        const double a = light(first, still[0], c * 0.11, at) - ma, b = light(after, still[1], c * 0.11, at + shift) - mb;
                        aa += a * a; bb += b * b; ab += a * b;
                    }
                }
                const double like = ab / std::sqrt(aa * bb + 1e-9);
                if (like > best) { best = like; best_shift = shift; }
            }
            return best_shift;
        };
        // high up and low down; one moment twice is water that stands
        for (const double from : {0.8, 1.3}) {
            double best = 0, stands = 0;
            const double best_shift = moved(next, from, best), stood = moved(same, from, stands);
            std::printf("    at %s, %.1f s after the edge: the water moved on by %.4f s of %.4f, likeness %.3f; one moment twice by %.4f, likeness %.3f\n", kTier[static_cast<std::size_t>(tier)], from, best_shift, kStep, best, stood, stands);
            JAGE_CHECK(std::fabs(best_shift - kStep) < 0.2 * kStep && best > 0.6);
            JAGE_CHECK(std::fabs(stood) < 0.2 * kStep && stands > 0.6);
        }
        wd::release_fall_scene(*g.r, sc);
    }
}

// Each part has its own switch: without it there is a draw less and the picture changes, without all of them the sheet is left.
JAGE_TEST(fall, foam_spray_mist_and_wet_rock_each_switch_off) {
    Rig g;
    if (!rig(g)) return;
    for (const wa::OceanTier tier : kTiers) {
        e::World w;
        const wd::FallScene sc = wd::build_fall_scene(w, *g.r, {wd::FallSite::Lake, tier, 20, 0.5f, false, false});
        wd::look_from(w, sc, eye_of("foot", 20));
        const rn::RenderSettings s = wd::fall_settings(320, 180, tier);
        const std::vector<std::uint8_t> all = picture(w, *g.r, s);
        JAGE_CHECK(wa::render_stats(*g.r).fall_draws == 4);
        const auto with = [&](float foam, float spray, float mist, float wet, std::uint32_t draws, const char* what) {
            wa::WaterFall& f = *w.get<wa::WaterFall>(sc.river);
            f.foam = foam; f.spray = spray; f.mist = mist; f.wet = wet;
            const std::vector<std::uint8_t> px = picture(w, *g.r, s);
            const std::size_t n = changed(all, px);
            std::printf("    at %s without %s: %u draws, %zu pixels change\n", kTier[static_cast<std::size_t>(tier)], what, wa::render_stats(*g.r).fall_draws, n);
            JAGE_CHECK(wa::render_stats(*g.r).fall_draws == draws && n > 200);
        };
        with(0, 1, 1, 1, 3, "foam");
        with(1, 0, 1, 1, 4, "spray");
        with(1, 1, 0, 1, 4, "mist");
        with(1, 0, 0, 1, 3, "spray and mist");
        with(1, 1, 1, 0, 3, "wet rock");
        with(0, 0, 0, 0, 1, "all of them");
        wd::release_fall_scene(*g.r, sc);
    }
}

// The stills show one part alone: each of the four is one draw, and the sheet alone is the picture without foam, spray, mist and wet rock.
JAGE_TEST(fall, each_part_is_drawn_alone_when_the_others_are_left_out) {
    Rig g;
    if (!rig(g)) return;
    e::World w;
    const wd::FallScene sc = wd::build_fall_scene(w, *g.r, {wd::FallSite::Lake, wa::OceanTier::High, 20, 0.5f, false, false});
    wd::look_from(w, sc, eye_of("foot", 20));
    const rn::RenderSettings s = wd::fall_settings(320, 180, wa::OceanTier::High);
    (void)picture(w, *g.r, s);
    JAGE_CHECK(wa::render_stats(*g.r).fall_draws == 4);
    std::vector<std::uint8_t> sheet;
    for (std::uint32_t part = 0; part < rn::kWaterFallParts; ++part) {
        wa::set_fall_parts(*g.r, 1u << part);
        std::vector<std::uint8_t> px = picture(w, *g.r, s);
        JAGE_CHECK(wa::render_stats(*g.r).fall_draws == 1);
        if (part == 0) sheet = std::move(px);
    }
    wa::set_fall_parts(*g.r, 0);
    (void)picture(w, *g.r, s);
    JAGE_CHECK(wa::render_stats(*g.r).fall_draws == 0);
    wa::set_fall_parts(*g.r, (1u << rn::kWaterFallParts) - 1);
    wa::WaterFall& f = *w.get<wa::WaterFall>(sc.river);
    f.foam = f.spray = f.mist = f.wet = 0;
    JAGE_CHECK(changed(sheet, picture(w, *g.r, s)) == 0);
    wd::release_fall_scene(*g.r, sc);
}

// What a wet rock's patterns hang on is the fall: a Flat world whose origin moves shows the same drops and stains where they were
JAGE_TEST(fall, wet_rock_keeps_its_stains_when_a_flat_worlds_origin_moves) {
    Rig g;
    if (!rig(g)) return;
    for (const wa::OceanTier tier : {wa::OceanTier::Low, wa::OceanTier::High}) {
        e::World w;
        const wd::FallScene sc = wd::build_fall_scene(w, *g.r, {wd::FallSite::Lake, tier, 20, 0.5f, false, false});
        const e::Entity origin = w.create<jage::scene::SceneOrigin>();
        w.get<jage::scene::SceneOrigin>(origin)->space = jage::scene::WorldSpace::Flat;
        wd::look_from(w, sc, eye_of("foot", 20));
        const rn::RenderSettings s = wd::fall_settings(320, 180, tier);
        // what the wet rock alone does to each channel
        const auto stains = [&] {
            wa::set_fall_parts(*g.r, 0);
            const std::vector<std::uint8_t> dry = picture(w, *g.r, s);
            wa::set_fall_parts(*g.r, 1u << static_cast<std::uint32_t>(rn::WaterFallPart::Wet));
            const std::vector<std::uint8_t> wet = picture(w, *g.r, s);
            JAGE_CHECK(wa::render_stats(*g.r).fall_draws == 1 && dry.size() == wet.size());
            std::vector<int> d(std::min(dry.size(), wet.size()));
            for (std::size_t k = 0; k < d.size(); ++k) d[k] = static_cast<int>(wet[k]) - static_cast<int>(dry[k]);
            return d;
        };
        const std::vector<int> was = stains();
        constexpr float kEast = 513.25f, kNorth = -200.5f;
        w.get<jage::scene::SceneOrigin>(origin)->ecef = {static_cast<double>(kEast), 0, static_cast<double>(kNorth)};
        e::Query(w, e::QueryDesc{{e::type_id<Transform>()}, {}, {}, {}, false}).each_chunk([&](e::ChunkView& v) {
            for (Transform& t : v.get<Transform>()) { t.position.x -= kEast; t.position.z -= kNorth; }
        });
        const std::vector<int> is = stains();
        JAGE_CHECK(!was.empty() && was.size() == is.size());
        std::size_t stained = 0, moved = 0;
        for (std::size_t p = 0; p + 3 < std::min(was.size(), is.size()); p += 4) {
            int most = 0, apart_by = 0;
            for (std::size_t c = 0; c < 3; ++c) { most = std::max(most, std::abs(was[p + c])); apart_by = std::max(apart_by, std::abs(was[p + c] - is[p + c])); }
            stained += most > 2 ? 1u : 0u;
            moved += apart_by > 4 ? 1u : 0u;
        }
        std::printf("    at %s: %zu pixels wet, %zu of them another shade after the move\n", kTier[static_cast<std::size_t>(tier)], stained, moved);
        JAGE_CHECK(stained > 200 && moved * 50 < stained);
        wa::set_fall_parts(*g.r, (1u << rn::kWaterFallParts) - 1);
        wd::release_fall_scene(*g.r, sc);
    }
}

// Acceptance (manual 37, "A body's own ripples"): a lake with ripples of its own meets the river as it is drawn, no ribbon down the cliff:
// 20 m high until z 40, over the edge in a metre, its bed on at 0 m under a lake that stands at 2 m
JAGE_TEST(fall, a_lake_under_a_fall_finds_no_ribbon_at_the_cliff) {
    wa::link_water_components();
    jage::spline::link_spline_components();
    e::World w;
    const e::Entity river = w.create<Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water, wa::WaterFall>(), lake = w.create<Transform, wa::Water>();
    const wa::Vec3 line[6] = {{0, 20, 0}, {0, 20, 20}, {0, 20, 40}, {0, 0, 41}, {0, 0, 61}, {0, 0, 81}};
    w.get<jage::spline::Spline>(river)->points.clear();
    for (const wa::Vec3& p : line) w.get<jage::spline::Spline>(river)->points.push_back(p);
    w.get<wa::Water>(river)->kind = wa::WaterKind::River;
    w.get<wa::Water>(river)->flow_speed = 2;
    w.get<Transform>(lake)->position = {0, 0, 55};
    w.get<wa::Water>(lake)->size = {40, 4, 40};
    w.get<wa::Water>(lake)->ripple_scale = 3;
    std::uint64_t key[2] = {0, 0};
    wd::RippleMapState state[2] = {wd::RippleMapState::Same, wd::RippleMapState::Same};
    for (int k = 0; k < 2; ++k) {
        w.get<wa::WaterFall>(river)->falls = k == 0;
        const wd::Neighbours all = wd::read_neighbours(w);
        const auto own = std::ranges::find(all.bodies, lake, &wd::Neighbours::Body::entity);
        JAGE_CHECK(own != all.bodies.end());
        if (own == all.bodies.end()) return;
        key[k] = all.beside_key(*own);
        const std::vector<wd::WaterRow> beside = all.beside(*own);
        JAGE_CHECK(std::ranges::any_of(beside, [](const wd::WaterRow& row) { return row.falls != nullptr; }) == (k == 0));
        std::uint64_t shape = 0;
        wd::RippleMap map;
        state[k] = wd::ripple_map(w, all.bodies, *own, 2, shape, map);
    }
    std::printf("    the lake's river map: %d with the fall, %d with the ribbon down the cliff (0 none, 2 made)\n", static_cast<int>(state[0]), static_cast<int>(state[1]));
    JAGE_CHECK(state[0] == wd::RippleMapState::None && state[1] == wd::RippleMapState::Made && key[0] != key[1]);
    jage::spline::release(w);
}

// A fall behind another water stays behind it: a lake between the camera and the fall looks as if there were none.
JAGE_TEST(fall, a_lake_before_a_fall_covers_it) {
    Rig g;
    if (!rig(g)) return;
    wa::set_screen_reflection(*g.r, false);
    for (const wa::OceanTier tier : kTiers) {
        e::World w;
        const wd::FallScene sc = wd::build_fall_scene(w, *g.r, {wd::FallSite::Lake, tier, 20, 0.5f, false, false});
        w.get<wa::WaterFall>(sc.river)->wet = 0;  // the rock is wet behind the water too
        const e::Entity over = w.create<Transform, wa::Water>();
        w.get<Transform>(over)->position = {0, 21, 50};
        w.get<wa::Water>(over)->size = {60, 2, 40};  // its surface at 22 m, from z 30 to 70
        wd::look_from(w, sc, {"over", {0, 24, 72}, {0, 4, 2}, 30});
        const rn::RenderSettings s = wd::fall_settings(320, 180, tier);
        const std::vector<std::uint8_t> with = picture(w, *g.r, s);
        std::vector<float> depth;
        std::uint32_t dw = 0, dh = 0;
        JAGE_CHECK(wa::render_stats(*g.r).falls == 1 && wa::read_front_depth(*g.r, depth, dw, dh) && dw > 0 && dh > 0);
        w.set_enabled(sc.river, false);
        const std::vector<std::uint8_t> without = picture(w, *g.r, s);
        w.set_enabled(over, false);
        const std::vector<std::uint8_t> open = picture(w, *g.r, s);
        w.set_enabled(sc.river, true);
        const std::vector<std::uint8_t> bare = picture(w, *g.r, s);
        std::uint32_t covered = 0, shows = 0, would = 0;
        for (std::uint32_t y = 0; y < s.height; ++y)
            for (std::uint32_t x = 0; x < s.width; ++x) {
                // the lake's pixels, away from its rim
                bool lake = true;
                for (const int o : {-2, 2}) {
                    const auto row = static_cast<std::uint32_t>(std::clamp(static_cast<int>(y) + o, 0, static_cast<int>(s.height) - 1)) * dh / s.height;
                    lake = lake && std::fabs(depth[std::size_t{row} * dw + x * dw / s.width]) < 45.0f;
                }
                if (!lake) continue;
                const std::size_t p = std::size_t{y} * s.width + x;
                ++covered;
                shows += apart(with, without, p) > 0 ? 1u : 0u;
                would += apart(bare, open, p) > 2 ? 1u : 0u;
            }
        std::printf("    at %s: %u pixels of the lake before the fall, %u show it, %u would without the lake\n", kTier[static_cast<std::size_t>(tier)], covered, shows, would);
        JAGE_CHECK(covered > 5000 && shows == 0 && would > 1000);
        wd::release_fall_scene(*g.r, sc);
    }
    wa::set_screen_reflection(*g.r, true);
}

// A camera over the pool, behind the falling sheet and under it, is in the air: the sheet is no water surface over it.
JAGE_TEST(fall, a_camera_behind_the_sheet_is_not_under_water) {
    Rig g;
    if (!rig(g)) return;
    for (const wa::OceanTier tier : kTiers) {
        e::World w;
        const wd::FallScene sc = wd::build_fall_scene(w, *g.r, {wd::FallSite::Lake, tier, 20, 0.5f, false, false});
        const auto all = wa::falls_of(w, sc.river);
        JAGE_CHECK(all != nullptr);
        if (all == nullptr) return;
        const wa::Fall& f = all->falls[0];
        const rn::RenderSettings s = wd::fall_settings(320, 180, tier);
        // between the rock and the landing, over the reach of the pool's own surface, looking out through the sheet and up along it
        const double over = 0.8;
        for (const double up : {0.0, 6.0}) {
            wd::look_from(w, sc, {"behind", {f.landing.x, f.landing.y + over, 0.5 * (f.edge.z + f.landing.z)}, {f.landing.x, f.landing.y + over + up, f.landing.z + 10}, 70});
            (void)picture(w, *g.r, s);
            const wa::RenderStats stats = wa::render_stats(*g.r);
            std::printf("    at %s, looking %.0f m up: %u falls, lens %d, %u draws of the view inside\n", kTier[static_cast<std::size_t>(tier)], up, stats.falls, static_cast<int>(stats.lens), stats.under_draws);
            JAGE_CHECK(stats.falls == 1 && stats.lens == rn::WaterLens::Air && stats.lens_height == 0 && stats.under_draws == 0);
        }
        // as far under the pool it is in the water
        wd::look_from(w, sc, {"under", {f.landing.x, f.landing.y - over, f.landing.z + 4}, {f.landing.x, f.landing.y - over, f.landing.z + 14}, 70});
        (void)picture(w, *g.r, s);
        JAGE_CHECK(wa::render_stats(*g.r).lens == rn::WaterLens::Under);
        wd::release_fall_scene(*g.r, sc);
    }
}

// A camera that stands in the spray still sees: no drop or mist fills its picture.
JAGE_TEST(fall, a_camera_in_the_spray_still_sees) {
    Rig g;
    if (!rig(g)) return;
    e::World w;
    const wd::FallScene sc = wd::build_fall_scene(w, *g.r, {wd::FallSite::Lake, wa::OceanTier::High, 20, 0.5f, false, false});
    const auto all = wa::falls_of(w, sc.river);
    JAGE_CHECK(all != nullptr);
    if (all == nullptr) return;
    const double z = all->falls[0].landing.z;
    rn::RenderSettings s = wd::fall_settings(320, 180, wa::OceanTier::High);
    double worst = 0, worst_white = 0;
    for (const double out : {0.5, 1.5, 3.0})
        for (int k = 0; k < 4; ++k) {
            // away from the fall, into the open
            wd::look_from(w, sc, {"in", {0.4, 1.7, z + out}, {0.4, 2.2, z + out + 10}, 70});
            wa::set_surface_time(w, 20 + 0.7 * k);
            wa::WaterFall& f = *w.get<wa::WaterFall>(sc.river);
            f.spray = f.mist = 1;
            const std::vector<std::uint8_t> in = picture(w, *g.r, s);
            f.spray = f.mist = 0;
            const std::vector<std::uint8_t> clear = picture(w, *g.r, s);
            double sum = 0;
            std::size_t white = 0;
            for (std::size_t p = 0; p < clear.size() / 4; ++p) { const int d = apart(in, clear, p); sum += d; white += d > 96 ? 1u : 0u; }
            worst = std::max(worst, sum / (static_cast<double>(clear.size()) / 4 * 255));
            worst_white = std::max(worst_white, static_cast<double>(white) / (static_cast<double>(clear.size()) / 4));
        }
    std::printf("    at most %.3f of the picture's range away from the clear one on average, %.3f of it hidden\n", worst, worst_white);
    JAGE_CHECK(worst < 0.25 && worst_white < 0.25);
    wd::release_fall_scene(*g.r, sc);
}

JAGE_TEST(fall, a_camera_looking_away_submits_no_fall) {
    Rig g;
    if (!rig(g)) return;
    e::World w;
    // seven stand over the lake, an eighth would fall beside it and have no pool
    const auto sc = wd::build_fall_scene(w, *g.r, {wd::FallSite::Lake, wa::OceanTier::High, 28, 0.5f, false, false, false, false, 7});
    const auto s = wd::fall_settings(320, 180, wa::OceanTier::High);
    const auto drawn = [&](const wd::FallEye& eye) {
        wd::look_from(w, sc, eye);
        (void)picture(w, *g.r, s);
        const auto stats = wa::render_stats(*g.r);
        std::printf("    %s: %u falls, %u draws\n", eye.name.c_str(), stats.falls, stats.fall_draws);
        return std::pair{stats.falls, stats.fall_draws};
    };
    // from beyond the foam their pools carry
    JAGE_CHECK((drawn({"away", {0, 14, 120}, {0, 14, 160}, 55}) == std::pair{0u, 0u}));
    JAGE_CHECK((drawn({"towards", {0, 14, 120}, {0, 14, 0}, 55}) == std::pair{7u, 28u}));
    wd::release_fall_scene(*g.r, sc);
}

// Bug: a fall's parts asked for their programs with the turn that showed them, so on a first start the river ended at the edge.
JAGE_TEST(fall, a_fall_out_of_view_has_its_programs_before_the_turn_that_shows_it) {
    namespace r = jage::rhi;
    const jage::jobs::ScopedStart own_jobs;
    for (const bool ahead : {false, true}) {
        Rig g;
        if (!rig(g)) return;
        e::World w;
        const auto sc = wd::build_fall_scene(w, *g.r, {wd::FallSite::Lake, wa::OceanTier::High, 20, 0.5f, false, false});
        const auto s = wd::fall_settings(96, 54, wa::OceanTier::High);
        std::vector<std::uint8_t> px;
        std::string error;
        const auto draw = [&] {
            jage::scene::TransformSystem transforms;
            (void)transforms.update(w);
            w.advance_tick();
            return g.r->render_to_image(w, s, px, error);
        };
        wd::look_from(w, sc, {"away", {0, 14, 120}, {0, 14, 160}, 55});
        g.r->set_world_programs_ahead(ahead);
        g.r->set_threaded_pipelines(true, 0, 0);
        g.r->start_is_over();
        JAGE_CHECK(wa::tests::draws_until_world_is_made(*g.r, draw) && wa::render_stats(*g.r).fall_draws == 0);
        r::note_objects(true);
        (void)r::take_noted_objects();
        wd::look_from(w, sc, {"towards", {0, 14, 120}, {0, 14, 0}, 55});
        JAGE_CHECK(draw());
        const std::uint32_t parts = wa::render_stats(*g.r).fall_draws;
        JAGE_CHECK(wa::tests::draws_until_world_is_made(*g.r, draw));
        std::size_t late = 0;
        for (const r::NotedObject& o : r::take_noted_objects()) late += o.kind == "pipeline" && o.name == "renderer-" + std::string(rn::kWaterFallShader) ? 1u : 0u;
        r::note_objects(false);
        std::printf("    %s: %u draws of the fall after the turn, which made %zu pipelines for them\n", ahead ? "with what the world holds" : "with what is in view alone", parts, late);
        JAGE_CHECK(parts != 0 && (late == 0) == ahead);
        g.r->set_threaded_pipelines(false);
        wd::release_fall_scene(*g.r, sc);
    }
}

namespace {
struct Layers { double samples = 0, pixels = 0, peak = 0; };
// The measurement pass adds one to alpha per fragment, with no depth test.
Layers layers_of(e::World& w, rn::Renderer& r, rn::RenderSettings s, std::uint32_t mask) {
    s.msaa = 1;
    s.scene_hdr = true;
    s.debug_view = rn::kOverdrawDebugView;
    s.procedural_overdraw = true;
    const auto read = [&](std::uint32_t parts) {
        wa::set_fall_parts(r, parts);
        std::vector<float> out;
        std::string error;
        const bool ok = r.render_to_float(w, s, out, error);
        if (!ok) std::printf("    overdraw: %s\n", error.c_str());
        JAGE_CHECK(ok && out.size() == std::size_t{s.width} * s.height * 4);
        return out;
    };
    const auto base = read(0), with = read(mask);
    wa::set_fall_parts(r, (1u << rn::kWaterFallParts) - 1);
    Layers seen;
    for (std::size_t p = 3; p < std::min(base.size(), with.size()); p += 4) {
        const double n = static_cast<double>(with[p]) - static_cast<double>(base[p]);
        if (n < 0.5) continue;
        seen.samples += n;
        ++seen.pixels;
        seen.peak = std::max(seen.peak, n);
    }
    std::printf("    parts %u: %.0f samples over %.0f pixels, %.2f mean, %.0f peak\n", mask, seen.samples, seen.pixels, seen.samples / std::max(seen.pixels, 1.0), seen.peak);
    return seen;
}
}  // namespace

JAGE_TEST(fall, a_small_fall_draws_one_sheet_and_a_handful_of_spray) {
    Rig g;
    if (!rig(g)) return;
    e::World w;
    const auto sc = wd::build_fall_scene(w, *g.r, {wd::FallSite::Lake, wa::OceanTier::High, 28});
    wd::look_from(w, sc, {"distant", {0, 14, 200}, {0, 14, 0}, 55});
    const auto s = wd::fall_settings(640, 360, wa::OceanTier::High);
    (void)picture(w, *g.r, s);
    const Layers sheet = layers_of(w, *g.r, s, 1u << static_cast<unsigned>(rn::WaterFallPart::Sheet));
    const Layers spray = layers_of(w, *g.r, s, 1u << static_cast<unsigned>(rn::WaterFallPart::Spray));
    JAGE_CHECK(sheet.pixels > 200 && sheet.samples < 1.1 * sheet.pixels);
    JAGE_CHECK(spray.pixels > 100 && spray.peak <= 31 && spray.samples < 6 * spray.pixels);
    const auto still = picture(w, *g.r, s);
    wd::look_from(w, sc, eye_of("foot", 28));
    (void)picture(w, *g.r, s);
    wd::look_from(w, sc, {"distant", {0, 14, 200}, {0, 14, 0}, 55});
    JAGE_CHECK(!still.empty() && picture(w, *g.r, s) == still);
    wd::release_fall_scene(*g.r, sc);
}

JAGE_TEST(fall, a_mountain_rejects_every_sample_of_the_fall) {
    Rig g;
    if (!rig(g)) return;
    e::World w;
    const auto sc = wd::build_fall_scene(w, *g.r, {wd::FallSite::Lake, wa::OceanTier::High, 28});
    wd::look_from(w, sc, {"blocked", {0, 14, 100}, {0, 14, 0}, 55});
    const auto s = wd::fall_settings(320, 180, wa::OceanTier::High);
    const auto wall = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(wall)->position = {0, 14, 65};
    w.get<Transform>(wall)->scale = {100, 100, 2};
    g.r->bind_mesh(58711, g.r->meshes().add_primitive("water-fall/rock", rn::make_cube(1)));
    w.get<rn::MeshRenderer>(wall)->mesh.id = 58711;
    w.get<rn::MeshRenderer>(wall)->material.id = sc.materials.front();
    const auto blocked = picture(w, *g.r, s);
    JAGE_CHECK(wa::render_stats(*g.r).fall_draws == 4);
    wa::set_fall_parts(*g.r, 0);
    const auto bare = picture(w, *g.r, s);
    const auto projected = layers_of(w, *g.r, s, (1u << static_cast<unsigned>(rn::WaterFallPart::Sheet)) | (1u << static_cast<unsigned>(rn::WaterFallPart::Spray)));
    const auto blended = changed(blocked, bare, 0);
    if (blended == 0) std::printf("    behind rock: %.0f rejected sheet and spray samples, no altered pixels\n", projected.samples);
    JAGE_CHECK(!blocked.empty() && blocked == bare && projected.samples > 500);
    w.set_enabled(wall, false);
    const auto open = picture(w, *g.r, s);
    wa::set_fall_parts(*g.r, 0);
    JAGE_CHECK(changed(open, picture(w, *g.r, s)) > 100);
    wd::release_fall_scene(*g.r, sc);
}
