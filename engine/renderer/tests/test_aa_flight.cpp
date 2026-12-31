// The fly-through's metrics on made pictures and its bounds on the device.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/renderer/aa_flight.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "refusal.hpp"

namespace rn = jage::renderer;

namespace {
constexpr std::uint32_t kW = 40, kH = 24;
// a step from 40 to 200 levels at x = `place`, each pixel its covered share
std::vector<float> step(double place) {
    std::vector<float> v(kW * kH);
    for (std::uint32_t y = 0; y < kH; ++y) for (std::uint32_t x = 0; x < kW; ++x)
        v[static_cast<std::size_t>(y) * kW + x] = static_cast<float>(40.0 + 160.0 * std::clamp(static_cast<double>(x) + 1.0 - place, 0.0, 1.0));
    return v;
}
double largest(const std::vector<float>& v) { return v.empty() ? -1 : static_cast<double>(*std::max_element(v.begin(), v.end())); }

bool trail_holds(const jage::rhi::Capabilities& caps, double mean, double p95) {
    // The street's anisotropic filter on lavapipe has its own p95 (manual 15, "The fly-through").
    const bool lavapipe = caps.backend == jage::rhi::Backend::Vulkan && caps.software && caps.device_name.starts_with("llvmpipe (");
    return mean < 2.5 && p95 < (lavapipe ? 8.6 : 8.0);
}
}  // namespace

JAGE_TEST(aa_flight, the_metrics_read_the_offset_of_an_edge_and_the_share_of_a_line) {
    const std::vector<float> truth = step(20.5);
    std::vector<float> same, moved, blurred;
    rn::aa_edge_offsets(truth, truth, kW, kH, same);
    rn::aa_edge_offsets(step(20.75), truth, kW, kH, moved);
    // three taps along x soften the edge and leave it where it is
    std::vector<float> soft = truth;
    for (std::uint32_t y = 0; y < kH; ++y) for (std::uint32_t x = 1; x + 1 < kW; ++x) {
        const std::size_t k = static_cast<std::size_t>(y) * kW + x;
        soft[k] = 0.25f * truth[k - 1] + 0.5f * truth[k] + 0.25f * truth[k + 1];
    }
    rn::aa_edge_offsets(soft, truth, kW, kH, blurred);
    std::printf("    edge pixels %zu; offsets: the same %.4f, a quarter pixel on %.4f, softened %.4f\n", same.size(), largest(same), largest(moved), largest(blurred));
    JAGE_CHECK(same.size() == kH - 6 && moved.size() == same.size());
    JAGE_CHECK(largest(same) == 0.0 && std::fabs(largest(moved) - 0.25) < 1e-3 && largest(blurred) < 1e-3);

    // a wire of 30 levels under a ground of 200, a gap in it, and a frame that shows it at half its strength
    std::vector<float> wire(kW * kH, 200.0f), gap, half;
    for (std::uint32_t x = 0; x < kW; ++x) wire[12u * kW + x] = 170.0f;
    gap = half = wire;
    for (std::uint32_t x = 10; x < 20; ++x) gap[12u * kW + x] = 200.0f;
    for (std::uint32_t x = 0; x < kW; ++x) half[12u * kW + x] = 185.0f;
    std::vector<float> whole, broken, faint;
    rn::aa_line_contrast(wire, wire, kW, kH, 0, 12.5, kW, 12.5, whole);
    rn::aa_line_contrast(gap, wire, kW, kH, 0, 12.5, kW, 12.5, broken);
    rn::aa_line_contrast(half, wire, kW, kH, 0, 12.5, kW, 12.5, faint);
    const auto lost = std::count_if(broken.begin(), broken.end(), [](float c) { return c < 0.5f; });
    JAGE_CHECK(whole.size() == kW && largest(whole) == 1.0 && broken.size() == kW && lost == 10);
    JAGE_CHECK(faint.size() == kW && std::fabs(largest(faint) - 0.5) < 1e-6);
}

JAGE_TEST(aa_flight, a_choice_is_a_name_with_fields) {
    rn::AaFlightMethod m;
    std::string error;
    JAGE_CHECK(rn::parse_aa_flight_method("temporal:sharpness=0.15:scale=0.75:bias=-0.5:filter=bilinear", m, error));
    JAGE_CHECK(m.settings.aa_method == rn::AaMethod::Temporal && m.settings.aa_sharpness == 0.15f && m.settings.render_scale == 0.75f && m.settings.mip_bias == -0.5f && m.settings.render_scale_filter == rn::RenderScaleFilter::Bilinear);
    JAGE_CHECK(rn::parse_aa_flight_method("msaa4", m, error) && m.settings.msaa == 4 && m.settings.aa_method == rn::AaMethod::None && m.settings.mip_bias == rn::kMipBiasAuto);
    JAGE_CHECK(rn::parse_aa_flight_method("fsr-quality", m, error) && m.settings.upscaler == rn::UpscalerBackend::Fsr && m.settings.upscaler_mode == rn::UpscalerMode::Quality);
    JAGE_CHECK(rn::parse_aa_flight_method("tier-low", m, error) && m.settings.render_scale == 0.75f);
    for (const char* refused : {"", "taa", "tier-none", "fsr-best", "temporal:sharpness", "temporal:sharpness=2", "none:scale=0.4", "none:bias=1", "none:colour=1"})
        JAGE_CHECK(!rn::parse_aa_flight_method(refused, m, error) && !error.empty());
}

JAGE_TEST(aa_flight, only_lavapipe_uses_the_software_vulkan_trail_percentile) {
    jage::rhi::Capabilities caps;
    caps.backend = jage::rhi::Backend::Vulkan;
    caps.software = true;
    caps.device_name = "llvmpipe (LLVM 20.1.2, 256 bits)";
    JAGE_CHECK(trail_holds(caps, 2.284059, 8.526291));
    JAGE_CHECK(!trail_holds(caps, 2.5, 7.0) && !trail_holds(caps, 2.0, 8.6));
    caps.backend = jage::rhi::Backend::Gles;
    JAGE_CHECK(!trail_holds(caps, 2.0, 8.0));
    caps.backend = jage::rhi::Backend::Vulkan;
    caps.software = false;
    JAGE_CHECK(!trail_holds(caps, 2.0, 8.0));
    caps.software = true;
    caps.device_name = "other";
    JAGE_CHECK(!trail_holds(caps, 2.0, 8.0));
}

// Along vegetation and houses no edge crawls and nothing trails behind the figure.
JAGE_TEST(aa_flight, the_defaults_hold_their_bounds_along_vegetation_and_houses) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("aa-flight-tests", true);
    if (!jage::test::require_graphics_device(dev, "the anti-aliasing flight") || rn::refusal_test::skips(*dev, "aa.method")) return;
    const jage::jobs::ScopedStart pool;
    rn::AaFlightRun run;
    run.width = 640; run.height = 360;
    std::string error;
    for (const char* name : {"none", "fxaa", "msaa4", "temporal-low", "temporal", "temporal:scale=0.75"}) {
        rn::AaFlightMethod m;
        JAGE_CHECK(rn::parse_aa_flight_method(name, m, error));
        run.methods.push_back(std::move(m));
    }
    std::vector<rn::AaFlightRow> rows;
    const bool ok = rn::measure_aa_flight(*dev, run, rows, error);
    if (!ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok && rows.size() == run.methods.size());
    if (!ok) return;
    for (const rn::AaFlightRow& r : rows)
        std::printf("    %-20s bias %.2f: edge %.3f / %.3f (rest %.3f), lines %.2f broken %.3f (rest %.3f), trail %.2f / %.2f, flicker %.2f (rest %.3f), sharp %.2f %.2f (rest %.2f %.2f)\n", r.name.c_str(), static_cast<double>(r.mip_bias), r.edge_mean, r.edge_p95,
                    r.edge_rest_p95, r.line_p5, r.line_broken, r.line_rest_broken, r.trail_mean, r.trail_p95, r.flicker_foliage, r.flicker_rest, r.sharp_foliage, r.sharp_solid, r.sharp_rest_foliage, r.sharp_rest_solid);
    const rn::AaFlightRow &none = rows[0], &msaa = rows[2], &high = rows[4];
    std::printf("    E on the moving outline: %.3f (none %.3f, four samples %.3f)\n", high.figure_edge, none.figure_edge, msaa.figure_edge);
    JAGE_CHECK(high.figure_edge > 0 && none.figure_edge > 0 && msaa.figure_edge > 0);
    JAGE_CHECK(none.edges > 500 && none.line_points > 100 && none.trail_pixels > 100);
    JAGE_CHECK(msaa.edge_mean < 0.6 * none.edge_mean && high.edge_mean < 0.75 * none.edge_mean);
    JAGE_CHECK(msaa.edge_p95 < 0.75 * none.edge_p95 && high.edge_p95 < 0.9 * none.edge_p95);
    JAGE_CHECK(high.line_rest_broken < 0.45 && high.line_broken < 0.5);
    JAGE_CHECK(trail_holds(dev->capabilities(), high.trail_mean, high.trail_p95));
    JAGE_CHECK(high.flicker_rest < 0.5 && high.flicker_foliage < 0.7 * none.flicker_foliage);
}
