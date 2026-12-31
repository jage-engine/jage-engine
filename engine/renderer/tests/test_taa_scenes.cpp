// The temporal anti-aliasing's acceptance rows beyond `still` and `edge` at high (manual 15, "Temporal anti-aliasing scenes").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "refusal.hpp"

namespace rn = jage::renderer;
namespace ecs = jage::ecs;

namespace {

struct Gpu {
    std::unique_ptr<jage::rhi::Device> dev;
    bool start() {
        dev = jage::test::try_create_native_device("taa-scene-tests", true);
        if (!jage::test::require_graphics_device(dev, "temporal anti-aliasing")) return false;
        if (rn::refusal_test::skips(*dev, "aa.method")) return false;
        if (!jage::jobs::started()) jage::jobs::start();
        return true;
    }
    ~Gpu() { if (jage::jobs::started()) jage::jobs::stop(); }
};

bool measure(Gpu& g, const char* name, const rn::AaRun& run, rn::AaMeasure& m) {
    std::string error;
    const bool ok = rn::measure_aa_scene(*g.dev, run, m, error);
    JAGE_CHECK(ok);
    if (!ok) { std::printf("    %s: %s\n", name, error.c_str()); return false; }
    std::printf("    %s: E %.3f (none %.3f, msaa4 %.3f, fxaa %.3f), ripple %.3f / %.3f (floor %.3f / %.3f), pane %.3f (none %.3f), panel %.3f (none %.3f), G(1) %.3f, G(4) %.3f, band %.3f, pairs %.3f %.3f ripple %.3f\n", name, m.e_temporal,
                m.e_none, m.e_msaa4, m.e_fxaa, m.ripple_mean, m.ripple_percentile, m.floor_ripple_mean, m.floor_ripple_percentile, m.e_pane, m.e_pane_none, m.e_panel, m.e_panel_none, m.trail_1, m.trail_4, m.band_deviation, m.fade_distance[0],
                m.fade_distance[1], m.pair_ripple_percentile);
    if (m.acutance >= 0) std::printf("    %s: acutance %.3f with the sharpening, %.3f without it; E with it %.3f, on the panel %.3f\n", name, m.acutance, m.acutance_resolve, m.e_sharp, m.e_panel_sharp);
    return true;
}

// Moving content: E at most 1.05 times the same run's floor and at most `none_factor` of the frame without the method.
bool moving_holds(double e, double floor, double none, double none_factor = 0.95) { return floor >= 0 && e <= 1.05 * floor && e <= none_factor * none; }

bool ripple_holds(const rn::AaMeasure& m) { return m.ripple_mean <= 2.0 * m.floor_ripple_mean && m.ripple_percentile <= 2.0 * m.floor_ripple_percentile; }

}  // namespace

JAGE_TEST(taa_scenes, a_still_scene_holds_its_rows_at_low) {
    Gpu g;
    if (!g.start()) return;
    rn::AaRun run;
    run.quality = rn::AaTemporalQuality::Low;
    rn::AaMeasure m, dof;
    if (!measure(g, "still, low", run, m)) return;
    run.options.dof = true; run.compare_methods = false;
    if (!measure(g, "still --dof, low", run, dof)) return;
    JAGE_CHECK(m.e_temporal <= 0.70 * m.e_none && m.e_temporal <= 1.1 * m.e_msaa4 && m.e_temporal <= 0.85 * m.e_fxaa);
    JAGE_CHECK(ripple_holds(m) && m.e_pane <= 0.7 * m.e_pane_none);
    JAGE_CHECK(m.fade_distance[0] <= 8.0 && m.fade_distance[1] <= 8.0 && m.pair_ripple_percentile <= 6.0);
    JAGE_CHECK(dof.e_temporal <= 0.7 * dof.e_none && ripple_holds(dof) && dof.e_pane <= 0.7 * dof.e_pane_none);
    JAGE_CHECK(m.aa_bytes == 320ull * 180ull * 34ull);
    JAGE_CHECK(m.acutance >= 0.96 && m.acutance <= 1.04);
}

JAGE_TEST(taa_scenes, a_scaled_still_scene_holds_the_still_rows_at_its_render_size) {
    Gpu g;
    if (!g.start()) return;
    rn::AaRun run;
    run.scale = 0.75f;
    run.compare_methods = false;
    rn::AaMeasure m;
    if (!measure(g, "still --scale 0.75, high", run, m)) return;
    JAGE_CHECK(m.e_temporal <= 0.70 * m.e_none && ripple_holds(m) && m.e_pane <= 0.6 * m.e_pane_none);
    JAGE_CHECK(m.history_resets == 1 && m.aa_bytes == 240ull * 135ull * 42ull);
    // a still scaled frame writes zero motion under its jitter
    std::string error;
    rn::Renderer r(*g.dev);
    JAGE_CHECK(r.init(error));
    ecs::World world;
    rn::AaScene scene;
    JAGE_CHECK(rn::build_aa_scene(r, world, rn::AaSceneKind::Still, run.options, 320, 180, scene, error));
    rn::RenderSettings s = rn::aa_scene_settings(320, 180);
    s.aa_method = rn::AaMethod::Temporal;
    s.render_scale = 0.75f;
    s.render_scale_filter = rn::RenderScaleFilter::Bilinear;
    std::vector<float> px;
    double largest = 0;
    for (std::uint32_t f = 1; f <= 6; ++f) {
        if (f == 3) s.debug_view = rn::kMotionDebugView;
        rn::draw_aa_scene(r, scene);
        JAGE_CHECK(r.render_to_float(world, s, px, error));
        if (f >= 3) for (std::size_t i = 0; i < px.size(); i += 4) largest = std::max({largest, std::fabs(static_cast<double>(px[i]) - 0.5) * 16.0, std::fabs(static_cast<double>(px[i + 1]) - 0.5) * 16.0});
    }
    std::printf("    the largest motion of the still scaled frame over four phases: %.4f pixels\n", largest);
    JAGE_CHECK(largest < 0.02);
}

JAGE_TEST(taa_scenes, a_moving_edge_holds_its_rows_at_low) {
    Gpu g;
    if (!g.start()) return;
    rn::AaRun run;
    run.kind = rn::AaSceneKind::Edge;
    run.quality = rn::AaTemporalQuality::Low;
    rn::AaMeasure m, dof, blur;
    if (!measure(g, "edge, low", run, m)) return;
    run.options.dof = true;
    if (!measure(g, "edge --dof, low", run, dof)) return;
    run.options.dof = false; run.options.motion_blur = true;
    if (!measure(g, "edge --motion-blur, low", run, blur)) return;
    JAGE_CHECK(m.trail_1 <= 5.0 && m.trail_4 <= 1.5);
    JAGE_CHECK(dof.trail_4 <= 2.0);
    JAGE_CHECK(blur.band_deviation >= 0 && blur.band_deviation <= 1.5);
}

// The pan row at both qualities; the late panel writes its own vector, shown by debug view 23.
JAGE_TEST(taa_scenes, a_panned_edge_and_a_late_opaque_stay_within_their_bounds) {
    Gpu g;
    if (!g.start()) return;
    rn::AaRun run;
    run.kind = rn::AaSceneKind::Pan;
    rn::AaMeasure high, low, panel, panel_low;
    if (!measure(g, "pan, high", run, high)) return;
    run.quality = rn::AaTemporalQuality::Low;
    if (!measure(g, "pan, low", run, low)) return;
    run.options.late_opaque = true;
    if (!measure(g, "pan --late-opaque, low", run, panel_low)) return;
    run.quality = rn::AaTemporalQuality::High;
    if (!measure(g, "pan --late-opaque, high", run, panel)) return;
    std::printf("    pan E, floor, none: high %.3f %.3f %.3f, low %.3f %.3f %.3f; the panel: high %.3f %.3f %.3f, low %.3f %.3f %.3f\n", high.e_temporal, high.floor_e, high.e_none, low.e_temporal, low.floor_e, low.e_none, panel.e_panel,
                panel.floor_e_panel, panel.e_panel_none, panel_low.e_panel, panel_low.floor_e_panel, panel_low.e_panel_none);
    JAGE_CHECK(moving_holds(high.e_temporal, high.floor_e, high.e_none) && moving_holds(low.e_temporal, low.floor_e, low.e_none));
    // the panel's bars are wider than a pixel: the resolve alone is held to its floor alone
    JAGE_CHECK(panel.floor_e_panel >= 0 && panel.e_panel <= 1.05 * panel.floor_e_panel && panel_low.floor_e_panel >= 0 && panel_low.e_panel <= 1.05 * panel_low.floor_e_panel);
    // with the sharpening at its default: the pan's acutance; the panel's E with it is printed and has no bound
    std::printf("    with the sharpening at its default: the panel's E high %.3f, low %.3f against %.3f and %.3f of the resolve alone; the pan's acutance high %.3f, low %.3f (the resolve alone %.3f, %.3f)\n", panel.e_panel_sharp, panel_low.e_panel_sharp,
                panel.e_panel, panel_low.e_panel, high.acutance, low.acutance, high.acutance_resolve, low.acutance_resolve);
    JAGE_CHECK(panel.e_panel_sharp >= 0 && panel_low.e_panel_sharp >= 0 && high.acutance >= 0.80 && low.acutance >= 0.70);
    // the panel's vector under the pan: the camera's turn at its place, 4 pixels a frame and more off the middle
    std::string error;
    rn::Renderer r(*g.dev);
    JAGE_CHECK(r.init(error));
    ecs::World world;
    rn::AaScene scene;
    JAGE_CHECK(rn::build_aa_scene(r, world, rn::AaSceneKind::Pan, run.options, 320, 180, scene, error));
    rn::RenderSettings s = rn::aa_scene_settings(320, 180);
    s.aa_method = rn::AaMethod::Temporal;
    std::vector<float> px;
    for (std::uint32_t f = 60; f <= 64; ++f) {
        if (f == 64) s.debug_view = rn::kMotionDebugView;
        rn::step_aa_scene(world, scene, f);
        rn::draw_aa_scene(r, scene);
        JAGE_CHECK(r.render_to_float(world, s, px, error));
    }
    const rn::AaRect rc = scene.panel;
    // a turn of 4 pixels in the middle moves a point at x pixels from it by 4 (1 + x^2 / f^2), f the focal length in pixels
    const double focal = 0.5 * 180.0 / std::tan(0.5 * 60.0 * 3.14159265358979323846 / 180.0);
    double apart = 0, least = 1e9, most = 0;
    for (std::uint32_t y = rc.y0; y < rc.y1; ++y) for (std::uint32_t x = rc.x0; x < rc.x1; ++x) {
        const double right = (static_cast<double>(px[(static_cast<std::size_t>(y) * 320 + x) * 4]) - 0.5) * 16.0, from_middle = static_cast<double>(x) + 0.5 - 160.0;
        apart = std::max(apart, std::fabs(right - 4.0 * (1.0 + from_middle * from_middle / (focal * focal))));
        least = std::min(least, right); most = std::max(most, right);
    }
    std::printf("    the late panel's vector over its %u x %u pixels: %.2f to %.2f pixels to the right, at most %.3f from the turn's; the panel's E %.3f against %.3f without the method\n", rc.x1 - rc.x0, rc.y1 - rc.y0, least, most, apart,
                panel.e_panel, panel.e_panel_none);
    JAGE_CHECK(rc.x1 > rc.x0 && apart <= 0.2);
}

// A figure skinned on four bones walks 10 cm before a wall of its own colours: the velocity test, not the clip, keeps the wall clean behind it.
JAGE_TEST(taa_scenes, a_skinned_character_leaves_no_trail_on_the_wall_behind_it) {
    Gpu g;
    if (!g.start()) return;
    rn::AaRun run;
    run.kind = rn::AaSceneKind::Character;
    rn::AaMeasure high, low;
    if (!measure(g, "character, high", run, high)) return;
    run.quality = rn::AaTemporalQuality::Low;
    if (!measure(g, "character, low", run, low)) return;
    std::printf("    E inside the silhouette, floor, none: high %.3f %.3f %.3f, low %.3f %.3f %.3f\n", high.e_silhouette, high.floor_e_silhouette, high.e_silhouette_none, low.e_silhouette, low.floor_e_silhouette, low.e_silhouette_none);
    JAGE_CHECK(high.trail_1 <= 4.0 && high.trail_4 <= 1.0 && low.trail_1 <= 5.0 && low.trail_4 <= 1.5);
    JAGE_CHECK(moving_holds(high.e_silhouette, high.floor_e_silhouette, high.e_silhouette_none, 0.96) && moving_holds(low.e_silhouette, low.floor_e_silhouette, low.e_silhouette_none));
}

// A figure the camera runs beside and an uneven turn over grass and leaves: their hard edges keep the history, and the first frame after a cut shows them smoothed.
JAGE_TEST(taa_scenes, an_outline_and_an_uneven_turn_keep_their_history) {
    Gpu g;
    if (!g.start()) return;
    for (const rn::AaSceneKind kind : {rn::AaSceneKind::Run, rn::AaSceneKind::Turn}) for (const rn::AaTemporalQuality quality : {rn::AaTemporalQuality::High, rn::AaTemporalQuality::Low}) {
        rn::AaRun run;
        run.kind = kind; run.quality = quality;
        rn::AaMeasure m;
        std::string error;
        const bool ok = rn::measure_aa_scene(*g.dev, run, m, error);
        JAGE_CHECK(ok);
        if (!ok) { std::printf("    %s\n", error.c_str()); return; }
        std::printf("    %s, %s: E on the hard edges %.3f (none %.3f, four samples %.3f), after a cut", std::string(rn::aa_scene_kind_name(kind)).c_str(), quality == rn::AaTemporalQuality::High ? "high" : "low", m.e_edges, m.e_edges_none, m.e_edges_msaa4);
        for (int k = 0; k < 4; ++k) std::printf(" %.3f (%.3f, %.3f)", m.e_cut[k], m.e_cut_none[k], m.e_cut_msaa4[k]);
        std::printf("; history %.3f, dropped by velocity %.3f, by depth %.3f\n", m.kept, m.dropped_velocity, m.dropped_depth);
        const bool turn = kind == rn::AaSceneKind::Turn;
        JAGE_CHECK(m.dropped_velocity <= (turn ? 0.02 : 0.2) && m.kept >= (turn ? 0.55 : 0.6));
        JAGE_CHECK(m.e_edges > 0 && m.e_edges <= m.e_edges_none * (turn ? 0.8 : 0.62));
        // The first turn frame has one sample and no history to recover thin detail.
        JAGE_CHECK(m.e_cut[0] > 0 && m.e_cut[0] <= m.e_cut_none[0] * (turn ? 1.0 : 0.8));
    }
}

JAGE_TEST(taa_scenes, time_displaced_graph_cards_converge_at_both_temporal_qualities) {
    Gpu g;
    if (!g.start()) return;
    rn::AaRun run;
    run.kind = rn::AaSceneKind::GraphCard;
    run.compare_methods = false;
    run.sharpness = 0;
    rn::AaMeasure high, low;
    if (!measure(g, "graph-card, high", run, high)) return;
    run.quality = rn::AaTemporalQuality::Low;
    if (!measure(g, "graph-card, low", run, low)) return;
    std::printf("    graph-card: none %.3f, high %.3f (%.3f x), low %.3f (%.3f x)\n", high.e_none, high.e_temporal, high.e_temporal / high.e_none, low.e_temporal, low.e_temporal / low.e_none);
    JAGE_CHECK(high.e_none > 0 && high.e_temporal <= 0.95 * high.e_none);
    JAGE_CHECK(low.e_none > 0 && low.e_temporal <= 0.95 * low.e_none);
}

// One sprite per blend mode drifts over the wall; each writes a reactive value of 0.5 and keeps its contribution.
JAGE_TEST(taa_scenes, sprites_keep_their_contribution) {
    Gpu g;
    if (!g.start()) return;
    rn::AaRun run;
    run.kind = rn::AaSceneKind::Particles;
    for (const rn::AaTemporalQuality quality : {rn::AaTemporalQuality::High, rn::AaTemporalQuality::Low}) {
        run.quality = quality;
        rn::AaMeasure m;
        std::string error;
        JAGE_CHECK(rn::measure_aa_scene(*g.dev, run, m, error));
        if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        std::printf("    particles, %s: C alpha %.3f, premultiplied %.3f, additive %.3f, multiply %.3f; reactive values %.3f %.3f %.3f %.3f\n", quality == rn::AaTemporalQuality::High ? "high" : "low", m.contribution[0], m.contribution[1],
                    m.contribution[2], m.contribution[3], m.reactive[0], m.reactive[1], m.reactive[2], m.reactive[3]);
        for (int k = 0; k < 4; ++k) {
            JAGE_CHECK(std::fabs(m.reactive[k] - 0.5) <= 0.01);
            JAGE_CHECK(m.contribution[k] >= 0.90 && m.contribution[k] <= 1.10);
        }
    }
}

JAGE_TEST(taa_scenes, split_screen_cameras_match_their_own_views_with_a_skinned_figure_only_in_the_lower_one) {
    Gpu g;
    if (!g.start()) return;
    rn::AaRun run;
    run.kind = rn::AaSceneKind::Split;
    run.options.apart = true;
    run.compare_methods = false;
    rn::AaMeasure m;
    if (!measure(g, "split --apart", run, m)) return;
    double difference = 0;
    for (std::uint32_t y = 0; y < run.height; ++y) for (std::uint32_t x = 0; x < run.width / 2; ++x)
        for (std::size_t c = 0; c < 3; ++c) {
            const std::size_t left = (static_cast<std::size_t>(y) * run.width + x) * 4 + c;
            const std::size_t right = left + (run.width / 2) * 4;
            difference += std::fabs(rn::aa_level(static_cast<double>(m.frame_64[left])) - rn::aa_level(static_cast<double>(m.frame_64[right])));
        }
    difference /= static_cast<double>((run.width / 2) * run.height * 3);
    std::printf("    split: lower %.3f, frame %.3f levels from own reference; halves %.3f levels apart; %llu bytes of history\n", m.split_left_difference, m.split_right_difference, difference, static_cast<unsigned long long>(m.aa_bytes));
    JAGE_CHECK(m.split_left_difference <= 1.0 && m.split_right_difference <= 1.0);
    JAGE_CHECK(difference >= 5.0);
    JAGE_CHECK(m.aa_bytes == static_cast<std::uint64_t>(run.width) * run.height * 42);
}
