// Specular anti-aliasing (manual 15, "Specular anti-aliasing"): the roughness a lit surface gains from its normal's change over a pixel.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "scenes/glossy_figure_scene.hpp"
#include "scenes/specular_aa_scene.hpp"

namespace rn = jage::renderer;

namespace {
jage::rhi::Device* native() {
    static std::unique_ptr<jage::rhi::Device> device = jage::test::try_create_native_device("specular-aa-tests", true);
    if (device && !jage::jobs::started()) jage::jobs::start();
    return device.get();
}

// One frame of the field, with the filter or without.
bool field(bool flat, bool filter, std::uint32_t frame, std::vector<float>& px) {
    rn::Renderer renderer(*native());
    jage::ecs::World world;
    rn::SpecularAaScene scene;
    std::string error;
    const bool ok = renderer.init(error) && rn::build_specular_aa_scene(renderer, world, flat, 180, scene, error);
    if (ok) rn::step_specular_aa_scene(world, scene, frame);
    const bool drawn = ok && renderer.render_to_float(world, rn::specular_aa_settings(320, 180, filter), px, error);
    if (!drawn) std::printf("    %s\n", error.c_str());
    return drawn;
}

// The largest and the mean green of the columns x0 to x1.
void peak_and_mean(const std::vector<float>& px, std::uint32_t x0, std::uint32_t x1, double& peak, double& mean) {
    peak = mean = 0;
    for (std::uint32_t y = 0; y < 180; ++y)
        for (std::uint32_t x = x0; x < x1; ++x) {
            const double v = static_cast<double>(px[(static_cast<std::size_t>(y) * 320 + x) * 4 + 1]);
            peak = std::max(peak, v);
            mean += v / (180.0 * static_cast<double>(x1 - x0));
        }
}
}  // namespace

JAGE_TEST(specular_aa, flat_normals_keep_the_baseline_and_a_curve_does_not) {
    if (native() == nullptr) return;
    std::vector<float> flat_off, flat_on, curve_off, curve_on;
    JAGE_CHECK(field(true, false, 3, flat_off) && field(true, true, 3, flat_on));
    double peak = 0, mean = 0;
    peak_and_mean(flat_off, 0, 320, peak, mean);
    std::printf("    the cubes: mean green %.5f, peak %.4f\n", mean, peak);
    JAGE_CHECK(mean > 0.0 && flat_on == flat_off);
    JAGE_CHECK(field(false, false, 3, curve_off) && field(false, true, 3, curve_on));
    JAGE_CHECK(curve_on != curve_off);
}

JAGE_TEST(specular_aa, the_material_and_the_graph_keep_the_light_and_lose_the_peak) {
    if (native() == nullptr) return;
    std::vector<float> off, on;
    JAGE_CHECK(field(false, false, 1, off) && field(false, true, 1, on));
    for (int side = 0; side < 2; ++side) {
        const std::uint32_t x0 = side == 0 ? 0u : 160u, x1 = side == 0 ? 160u : 320u;
        double peak_off = 0, mean_off = 0, peak_on = 0, mean_on = 0;
        peak_and_mean(off, x0, x1, peak_off, mean_off);
        peak_and_mean(on, x0, x1, peak_on, mean_on);
        std::printf("    %s: peak %.4f without the filter, %.4f with it; mean %.6f and %.6f\n", side == 0 ? "material" : "graph", peak_off, peak_on, mean_off, mean_on);
        JAGE_CHECK(peak_off > 0.0 && peak_on < 0.5 * peak_off);
        JAGE_CHECK(mean_off > 0.0 && std::abs(mean_on / mean_off - 1.0) < 0.25);
    }
}

// a normal interpolated past its triangle, at a pixel whose centre the triangle does not cover, is a white dot on a glossy fold
JAGE_TEST(specular_aa, a_narrow_fold_has_no_bright_dots_past_its_edge_at_four_samples_and_a_flat_board_keeps_its_gloss) {
    if (native() == nullptr) return;
    for (const rn::GlossyWear wear : {rn::GlossyWear::Material, rn::GlossyWear::Graph, rn::GlossyWear::Skinned}) {
        rn::GlossyFigureRun run;
        run.poses = 2;
        run.wear = wear;
        run.folds = true;
        run.choices = {"msaa4"};
        std::vector<rn::GlossyFigureRow> rows;
        double truth_dots = 0;
        std::string error;
        const bool ok = rn::measure_glossy_figure(*native(), run, rows, truth_dots, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok && rows.size() == 1 && rows[0].refused.empty());
        if (rows.size() != 1) return;
        std::printf("    wear %u: %.1f dots, %.1f in the truth; %.3f levels from it, brightness %.4f, the flat board's peak %.4f\n", static_cast<unsigned>(wear), rows[0].dots, truth_dots, rows[0].error, rows[0].brightness, rows[0].board_peak);
        JAGE_CHECK(rows[0].dots < 100);  // 23 to 42 on Metal, 402 to 425 with the normal of the uncovered centre
        JAGE_CHECK(rows[0].board_peak > 0.97);
    }
}

JAGE_TEST(specular_aa, specular_aa_off_is_the_picture_before) {
    // off unless a project asks, and both the JSON key and the quality key switch it
    JAGE_CHECK(!rn::RenderSettings{}.specular_aa && !rn::test_scene_settings().specular_aa);
    rn::RenderSettings read;
    std::vector<std::string> issues;
    jage::core::json::Value on;
    jage::core::json::ParseError parse_error;
    JAGE_CHECK(jage::core::json::parse(R"({"specular_aa": true})", on, parse_error));
    rn::render_settings_from_json(on, read, issues);
    JAGE_CHECK(issues.empty() && read.specular_aa);
    const jage::core::json::Value written = rn::render_settings_to_json(read);
    JAGE_CHECK(written.find("specular_aa") != nullptr && written.find("specular_aa")->as_bool());
    const rn::RenderFeatureKey* key = rn::find_render_feature_key("aa.specular");
    JAGE_CHECK(key != nullptr && key->setting == "specular_aa" && rn::render_feature_key_of_setting("specular_aa") == key);
    if (native() == nullptr) return;
    // the test scene without the filter is the reference drawn before the filter was there; with it the glossy balls change
    const auto draw = [&](bool filter, std::vector<std::uint8_t>& img) {
        rn::Renderer renderer(*native());
        std::string error;
        jage::ecs::World world;
        rn::TestScene ts;
        rn::RenderSettings s = rn::test_scene_settings();
        s.specular_aa = filter;
        const bool ok = renderer.init(error) && rn::build_test_scene(renderer, world, ts, error) && renderer.render_to_image(world, s, img, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        return ok;
    };
    std::vector<std::uint8_t> before, with_filter, reference;
    JAGE_CHECK(draw(false, before) && draw(true, with_filter));
    if (jage::test::read_reference(std::string(JAGE_RENDERER_REFS) + "/test-scene" + std::string(jage::rhi::reference_suffix(native()->capabilities().backend)) + ".rgba", reference))
        JAGE_CHECK(jage::rhi::compare_reference(before, reference, 4) == 0);
    std::size_t differ = 0;
    for (std::size_t b = 0; b < std::min(before.size(), with_filter.size()); ++b) if (before[b] != with_filter[b]) ++differ;
    std::printf("    the test scene: %zu bytes differ with the filter\n", differ);
    JAGE_CHECK(differ > 0);
}
