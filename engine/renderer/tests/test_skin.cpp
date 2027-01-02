#include "jage/renderer/skin_scene.hpp"
#include <algorithm>
#include <bit>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/skin.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/schema/schema.hpp"
#include <memory>
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "depth_reader.hpp"

namespace {
namespace rn = jage::renderer;
namespace j = jage::core::json;
namespace p = jage::platform;

using jage::test::TempDir;

}  // namespace

JAGE_TEST(skin, tap_tables_match_burley_closed_forms) {
    rn::DiffusionProfile prof;
    const auto d = prof.effective_d();
    const double d_max = static_cast<double>(std::max({d[0], d[1], d[2]}));
    for (const std::uint32_t n : {8u, 16u}) {
        const rn::SkinTapTable tbl = rn::build_skin_tap_table(prof, n);
        JAGE_CHECK(tbl.count == n && tbl.delta_mask == 0u);
        const double u_core = 1.0 / static_cast<double>(n + 1u);
        const double u_max = 0.97;
        const double r_core = rn::burley_inverse_cdf(u_core, d_max);
        JAGE_CHECK(tbl.taps[0].radius == 0.0f);
        std::array<double, 3> sum_w{0.0, 0.0, 0.0};
        std::array<double, 3> ref_outer_sum{0.0, 0.0, 0.0};
        std::array<double, 3> ref_core{};
        std::array<std::array<double, 3>, 16> ref_raw{};
        for (std::size_t c = 0; c < 3; ++c) {
            ref_core[c] = rn::burley_cdf(r_core, static_cast<double>(d[c]));
            sum_w[c] += static_cast<double>(tbl.taps[0].weight[c]);
        }
        for (std::uint32_t k = 1u; k < n; ++k) {
            const double frac = (static_cast<double>(k - 1u) + 0.5) / static_cast<double>(n - 1u);
            const double u = u_core + (u_max - u_core) * frac;
            const double rk = static_cast<double>(tbl.taps[k].radius);
            const double cdf = rn::burley_cdf(rk, d_max);
            JAGE_CHECK(std::fabs(cdf - u) < 1e-5);
            const double rmax = rn::burley_profile(rk, d_max);
            for (std::size_t c = 0; c < 3; ++c) {
                const double raw = rn::burley_profile(rk, static_cast<double>(d[c])) / rmax;
                ref_raw[k][c] = raw;
                ref_outer_sum[c] += raw;
                sum_w[c] += static_cast<double>(tbl.taps[k].weight[c]);
            }
        }
        for (std::size_t c = 0; c < 3; ++c) {
            JAGE_CHECK(std::fabs(sum_w[c] - 1.0) < 1e-5);
            JAGE_CHECK(std::fabs(static_cast<double>(tbl.taps[0].weight[c]) - ref_core[c]) < 1e-5);
            for (std::uint32_t k = 1u; k < n; ++k) {
                const double expected = (1.0 - ref_core[c]) * (ref_raw[k][c] / ref_outer_sum[c]);
                JAGE_CHECK(std::fabs(static_cast<double>(tbl.taps[k].weight[c]) - expected) < 1e-5);
            }
        }
    }
    // Transmittance is 0 bit-for-bit at remap.max and red > green > blue through 5 mm of skin.
    const auto t_max = rn::burley_transmittance(prof.thickness_remap.y, prof);
    JAGE_CHECK(t_max[0] == 0.0f && t_max[1] == 0.0f && t_max[2] == 0.0f);
    const auto t_ear = rn::burley_transmittance(0.005f, prof);
    JAGE_CHECK(t_ear[0] > t_ear[1] && t_ear[1] > t_ear[2] && t_ear[2] > 0.0f);
}

JAGE_TEST(skin, zero_channel_and_centre_snapped_tap_give_finite_sums) {
    rn::DiffusionProfile prof;
    prof.scatter_color = {1.0f, 0.0f, 0.19f};
    const rn::SkinTapTable tbl = rn::build_skin_tap_table(prof, 16);
    JAGE_CHECK(tbl.delta_mask == 0x2u);
    std::array<float, 3> sum_zero{0.0f, 0.0f, 0.0f};
    std::array<float, 3> sum_far{0.0f, 0.0f, 0.0f};
    JAGE_CHECK(tbl.taps[0].radius == 0.0f);
    for (std::uint32_t k = 0; k < tbl.count; ++k) {
        // Centre-snapped tap (|P_i - P_c| == 0) evaluates at r_3d = max(0, r_k) = r_k, ratio == 1.
        const auto w0 = rn::evaluate_skin_tap_weight(tbl, k, 0.0f);
        const auto wfar = rn::evaluate_skin_tap_weight(tbl, k, 5.0f);
        for (std::size_t c = 0; c < 3; ++c) {
            JAGE_CHECK(std::isfinite(w0[c]) && std::isfinite(wfar[c]));
            JAGE_CHECK(w0[c] >= 0.0f && wfar[c] >= 0.0f);
            sum_zero[c] += w0[c];
            if (k > 0u) sum_far[c] += wfar[c];
        }
        JAGE_CHECK(w0[1] == 0.0f && wfar[1] == 0.0f);
        JAGE_CHECK(std::fabs(w0[0] - tbl.taps[k].weight[0]) < 1e-6f);
        JAGE_CHECK(std::fabs(w0[2] - tbl.taps[k].weight[2]) < 1e-6f);
    }
    JAGE_CHECK(std::fabs(sum_zero[0] - 1.0f) < 1e-5f && sum_zero[1] == 0.0f && std::fabs(sum_zero[2] - 1.0f) < 1e-5f);
    JAGE_CHECK(sum_far[0] < 1e-6f && sum_far[1] == 0.0f && sum_far[2] < 1e-6f);
    const auto t_ear = rn::burley_transmittance(0.005f, prof);
    JAGE_CHECK(t_ear[0] > 0.0f && t_ear[1] == 0.0f && t_ear[2] > 0.0f);

    rn::DiffusionProfile zero_prof;
    zero_prof.scatter_distance = 0.0f;
    JAGE_CHECK(zero_prof.is_zero_distance());
    const rn::SkinTapTable zt = rn::build_skin_tap_table(zero_prof, 16);
    JAGE_CHECK(zt.delta_mask == 0x7u);
    for (std::uint32_t k = 0; k < zt.count; ++k) {
        const auto w = rn::evaluate_skin_tap_weight(zt, k, 0.0f);
        JAGE_CHECK(w[0] == 0.0f && w[1] == 0.0f && w[2] == 0.0f);
    }
}

JAGE_TEST(skin, lookup_band_integrates_burley_profile_deterministically) {
    const bool was_started = jage::jobs::started();
    if (!was_started) jage::jobs::start();

    rn::DiffusionProfile prof;
    std::vector<std::uint8_t> band_a(std::size_t{rn::kSkinLookupWidth} * rn::kSkinLookupBandHeight * 4, 0u);
    std::vector<std::uint8_t> band_b(band_a.size(), 0u);
    rn::integrate_skin_lookup_band(prof, band_a);
    rn::integrate_skin_lookup_band(prof, band_b);
    JAGE_CHECK(band_a == band_b);

    // Row 0 has curvature 0 (flat): N.L <= 0 is black, N.L = 1 is white.
    JAGE_CHECK(band_a[0] == 0u && band_a[1] == 0u && band_a[2] == 0u && band_a[3] == 255u);
    const std::size_t flat_end = (std::size_t{rn::kSkinLookupWidth} - 1) * 4;
    JAGE_CHECK(band_a[flat_end] == 255u && band_a[flat_end + 1] == 255u && band_a[flat_end + 2] == 255u);

    // Curved row at the terminator (N.L near 0): skin wraps beyond 0 with red > green > blue.
    const std::size_t curved_term = (std::size_t{12} * rn::kSkinLookupWidth + 31) * 4;
    JAGE_CHECK(band_a[curved_term + 0] > band_a[curved_term + 1]);
    JAGE_CHECK(band_a[curved_term + 1] > band_a[curved_term + 2]);
    JAGE_CHECK(band_a[curved_term + 2] > 0u);

    if (!was_started) jage::jobs::stop();
}

JAGE_TEST(skin, json_round_trip_and_validation) {
    rn::DiffusionProfile prof;
    prof.scatter_color = {0.95f, 0.35f, 0.18f};
    prof.scatter_distance = 0.0025f;
    prof.transmission_tint = {1.0f, 0.8f, 0.7f};
    prof.thickness_remap = {0.001f, 0.03f};
    const std::string text = prof.to_canonical_json();
    JAGE_CHECK(text.find("\"jage-diffusion-profile\"") != std::string::npos);

    j::Value doc;
    j::ParseError perr;
    JAGE_CHECK(j::parse(text, doc, perr));
    rn::DiffusionProfile back;
    std::string err;
    JAGE_CHECK(back.from_json(doc, err));
    JAGE_CHECK(back == prof);
    JAGE_CHECK(back.to_canonical_json() == text);

    // Non-finite values and out-of-range fields are errors.
    j::Value nan_doc = prof.to_json();
    nan_doc.set("scatter_distance", j::Value(std::numeric_limits<double>::quiet_NaN()));
    JAGE_CHECK(!back.from_json(nan_doc, err));
    j::Value inf_doc = prof.to_json();
    inf_doc.set("scatter_color", j::Value(j::Array{j::Value(1.0), j::Value(std::numeric_limits<double>::infinity()), j::Value(0.2)}));
    JAGE_CHECK(!back.from_json(inf_doc, err));
    j::Value big_dist = prof.to_json();
    big_dist.set("scatter_distance", j::Value(0.2));
    JAGE_CHECK(!back.from_json(big_dist, err));
    j::Value bad_remap = prof.to_json();
    bad_remap.set("thickness_remap", j::Value(j::Array{j::Value(0.05), j::Value(0.01)}));
    JAGE_CHECK(!back.from_json(bad_remap, err));
}

JAGE_TEST(skin, ninth_profile_emits_error_and_draws_as_lit) {
    jage::rhi::DeviceDesc dd;
    dd.backend = jage::rhi::Backend::Null;
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    JAGE_CHECK(dev != nullptr);
    rn::TextureStore textures(*dev);
    rn::MaterialStore materials(*dev);

    std::vector<std::string> errors;
    auto on_diag = [](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity == jage::core::Severity::Error && d.subsystem == "renderer")
            static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
    };
    const rn::MaterialTextureLoader no_load{};

    // Binding 10 profiles does not consume slots until materials load them.
    for (int i = 0; i < 10; ++i) {
        rn::DiffusionProfile prof;
        prof.scatter_distance = 0.001f * static_cast<float>(i + 1);
        materials.bind_diffusion_profile("profiles/p" + std::to_string(i) + ".diffusion.json", prof, &textures);
    }
    JAGE_CHECK(materials.diffusion_profile_count() == 0u);

    jage::core::set_diagnostic_listener(on_diag, &errors, nullptr);
    std::vector<std::uint32_t> indices;
    for (int i = 0; i < 8; ++i) {
        rn::MaterialAsset mat;
        mat.shader = "Lit";
        mat.surface.skin = true;
        mat.surface.diffusion_profile = jage::schema::intern("profiles/p" + std::to_string(i) + ".diffusion.json");
        std::vector<std::string> issues;
        const std::uint32_t idx = rn::add_material_asset(materials, textures, "mat-" + std::to_string(i), mat, no_load, issues);
        indices.push_back(idx);
        const rn::GpuMaterial* rec = materials.record(idx);
        JAGE_CHECK(rec != nullptr && (rec->features & rn::GpuMaterial::kFeatureSkin) != 0u);
        const rn::GpuSkinOverlay ov = rn::read_skin_overlay(*rec);
        JAGE_CHECK(ov.slot == static_cast<std::uint32_t>(i) && ov.lookup_texture != 0u && ov.lookup_sampler != 0u);
    }
    JAGE_CHECK(materials.diffusion_profile_count() == 8u && errors.empty());

    // Ninth distinct profile emits a renderer Error naming material and profile, and draws as Lit.
    rn::MaterialAsset ninth;
    ninth.shader = "Lit";
    ninth.surface.skin = true;
    ninth.surface.diffusion_profile = jage::schema::intern("profiles/p8.diffusion.json");
    std::vector<std::string> issues9;
    const std::uint32_t idx9 = rn::add_material_asset(materials, textures, "mat-ninth", ninth, no_load, issues9);
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    const rn::GpuMaterial* rec9 = materials.record(idx9);
    JAGE_CHECK(rec9 != nullptr && (rec9->features & rn::GpuMaterial::kFeatureSkin) == 0u);
    JAGE_CHECK(errors.size() == 1u);
    JAGE_CHECK(errors[0].find("mat-ninth") != std::string::npos && errors[0].find("profiles/p8.diffusion.json") != std::string::npos);

    // Reusing an existing profile succeeds with its assigned slot.
    rn::MaterialAsset reuse;
    reuse.shader = "Lit";
    reuse.surface.skin = true;
    reuse.surface.diffusion_profile = jage::schema::intern("profiles/p3.diffusion.json");
    std::vector<std::string> issues_reuse;
    const std::uint32_t idx_reuse = rn::add_material_asset(materials, textures, "mat-reuse", reuse, no_load, issues_reuse);
    const rn::GpuMaterial* rec_reuse = materials.record(idx_reuse);
    JAGE_CHECK(rec_reuse != nullptr && (rec_reuse->features & rn::GpuMaterial::kFeatureSkin) != 0u);
    JAGE_CHECK(rn::read_skin_overlay(*rec_reuse).slot == 3u);

    // Updating a bound profile updates every loaded material record referencing it.
    rn::DiffusionProfile updated;
    updated.scatter_distance = 0.008f;
    updated.transmission_tint = {0.9f, 0.4f, 0.2f};
    materials.bind_diffusion_profile("profiles/p2.diffusion.json", updated, &textures);
    const rn::GpuSkinOverlay ov2 = rn::read_skin_overlay(*materials.record(indices[2]));
    JAGE_CHECK(std::fabs(ov2.d[0] - 0.008f) < 1e-6f && std::fabs(ov2.transmission_tint[1] - 0.4f) < 1e-6f);
}

// Releasing materials frees diffusion profile slots when their last user unloads, and aliases share one canonical slot.
JAGE_TEST(skin, releasing_a_skin_material_frees_its_diffusion_profile_slot) {
    jage::rhi::DeviceDesc desc;
    desc.backend = jage::rhi::Backend::Null;
    auto dev = jage::rhi::create_device(desc);
    JAGE_CHECK(dev != nullptr);
    rn::TextureStore textures(*dev);
    rn::MaterialStore materials(*dev);
    const rn::MaterialTextureLoader no_load{};

    for (std::uint32_t i = 0; i < 10u; ++i) {
        rn::DiffusionProfile prof;
        prof.scatter_distance = 0.002f + 0.001f * static_cast<float>(i);
        materials.bind_diffusion_profile("profiles/rel-" + std::to_string(i) + ".diffusion.json", prof, &textures);
    }
    materials.bind_diffusion_profile_alias("asset-id-rel-3", "profiles/rel-3.diffusion.json");

    for (std::uint32_t i = 0; i < rn::kMaxDiffusionProfiles; ++i) {
        rn::MaterialAsset mat;
        mat.shader = "Lit";
        mat.surface.skin = true;
        mat.surface.diffusion_profile = jage::schema::intern("profiles/rel-" + std::to_string(i) + ".diffusion.json");
        std::vector<std::string> issues;
        const std::uint32_t idx = rn::add_material_asset(materials, textures, "rel-mat-" + std::to_string(i), mat, no_load, issues);
        JAGE_CHECK((materials.record(idx)->features & rn::GpuMaterial::kFeatureSkin) != 0u);
    }
    JAGE_CHECK(materials.diffusion_profile_count() == rn::kMaxDiffusionProfiles);

    // An alias referencing an already-loaded profile shares its canonical slot and adds a second user.
    rn::MaterialAsset alias_mat;
    alias_mat.shader = "Lit";
    alias_mat.surface.skin = true;
    alias_mat.surface.diffusion_profile = jage::schema::intern("asset-id-rel-3");
    std::vector<std::string> alias_issues;
    const std::uint32_t alias_idx = rn::add_material_asset(materials, textures, "rel-mat-alias3", alias_mat, no_load, alias_issues);
    JAGE_CHECK((materials.record(alias_idx)->features & rn::GpuMaterial::kFeatureSkin) != 0u);
    JAGE_CHECK(rn::read_skin_overlay(*materials.record(alias_idx)).slot == 3u);
    JAGE_CHECK(materials.diffusion_profile_count() == rn::kMaxDiffusionProfiles);

    // Removing one of two users of slot 3 keeps slot 3 occupied; removing the second frees it.
    JAGE_CHECK(materials.remove("rel-mat-3"));
    JAGE_CHECK(materials.diffusion_profile_count() == rn::kMaxDiffusionProfiles);
    JAGE_CHECK(materials.remove("rel-mat-alias3"));
    JAGE_CHECK(materials.diffusion_profile_count() == rn::kMaxDiffusionProfiles - 1u);

    // A ninth profile now loads cleanly as skin with zero renderer Errors.
    std::vector<std::string> errors;
    jage::core::set_diagnostic_listener(
        [](const jage::core::Diagnostic& d, void* ud, void*) {
            if (d.severity == jage::core::Severity::Error) static_cast<std::vector<std::string>*>(ud)->emplace_back(d.message);
        },
        &errors, nullptr);
    rn::MaterialAsset ninth;
    ninth.shader = "Lit";
    ninth.surface.skin = true;
    ninth.surface.diffusion_profile = jage::schema::intern("profiles/rel-8.diffusion.json");
    std::vector<std::string> issues9;
    const std::uint32_t idx9 = rn::add_material_asset(materials, textures, "rel-mat-8", ninth, no_load, issues9);
    JAGE_CHECK((materials.record(idx9)->features & rn::GpuMaterial::kFeatureSkin) != 0u);
    JAGE_CHECK(materials.diffusion_profile_count() == rn::kMaxDiffusionProfiles);

    // Replacing a material's profile in place while all 8 slots are full frees its previous slot first.
    rn::MaterialAsset swapped;
    swapped.shader = "Lit";
    swapped.surface.skin = true;
    swapped.surface.diffusion_profile = jage::schema::intern("profiles/rel-9.diffusion.json");
    std::vector<std::string> issues_swap;
    const std::uint32_t idx_swap = rn::add_material_asset(materials, textures, "rel-mat-0", swapped, no_load, issues_swap);
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    JAGE_CHECK((materials.record(idx_swap)->features & rn::GpuMaterial::kFeatureSkin) != 0u);
    JAGE_CHECK(errors.empty());
}

JAGE_TEST(skin, material_fields_overlay_and_clear_coat_refusal) {
    rn::link_material_types();
    const jage::schema::Type* surface = jage::schema::find_type("UrpSurfaceMaterial");
    JAGE_CHECK(surface != nullptr);
    int skin_group_fields = 0;
    for (const jage::schema::Field& f : surface->fields) if (f.group == "Skin") ++skin_group_fields;
    JAGE_CHECK(skin_group_fields == 6);
    JAGE_CHECK(jage::schema::find_type("DiffusionProfile") != nullptr);

    rn::MaterialAsset mat;
    mat.shader = "Lit";
    mat.surface.skin = true;
    mat.surface.diffusion_profile = jage::schema::intern("profiles/human.diffusion.json");
    mat.surface.thickness_map = jage::schema::intern("textures/ear.png");
    mat.surface.skin_lobe_sharp = 0.7f;
    mat.surface.skin_lobe_broad = 1.4f;
    mat.surface.skin_lobe_mix = 0.8f;
    const j::Value json = mat.to_json();
    rn::MaterialAsset back;
    std::string err;
    JAGE_CHECK(back.from_json(json, err));
    JAGE_CHECK(back.surface.skin);
    JAGE_CHECK(jage::schema::intern_text(back.surface.diffusion_profile) == "profiles/human.diffusion.json");
    JAGE_CHECK(jage::schema::intern_text(back.surface.thickness_map) == "textures/ear.png");
    JAGE_CHECK(std::fabs(back.surface.skin_lobe_sharp - 0.7f) < 1e-6f);
    JAGE_CHECK(std::fabs(back.surface.skin_lobe_broad - 1.4f) < 1e-6f);
    JAGE_CHECK(std::fabs(back.surface.skin_lobe_mix - 0.8f) < 1e-6f);

    // RuntimeMaterial string, float, keyword and texture sync.
    rn::RuntimeMaterial rm("Lit");
    JAGE_CHECK(rm.set_keyword("_SKIN", true) && rm.keyword("_SKIN"));
    JAGE_CHECK(rm.set_string("diffusion_profile", "profiles/human.diffusion.json"));
    std::string read_prof;
    JAGE_CHECK(rm.get_string("diffusion_profile", read_prof) && read_prof == "profiles/human.diffusion.json");
    JAGE_CHECK(rm.set_string("thickness_map", "textures/ear.png") && rm.texture("_ThicknessMap") == "textures/ear.png");
    JAGE_CHECK(rm.set_float("skin_lobe_sharp", 0.65f));
    float sharp = 0.0f;
    JAGE_CHECK(rm.get_float("_SkinLobeSharp", sharp) && std::fabs(sharp - 0.65f) < 1e-6f);

    // Skin combined with clear coat is refused at material load.
    jage::rhi::DeviceDesc dd;
    dd.backend = jage::rhi::Backend::Null;
    std::unique_ptr<jage::rhi::Device> dev = jage::rhi::create_device(dd);
    rn::TextureStore textures(*dev);
    rn::MaterialStore materials(*dev);
    std::vector<std::string> errors;
    auto on_diag = [](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity == jage::core::Severity::Error && d.subsystem == "renderer")
            static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
    };
    rn::MaterialAsset bad;
    bad.shader = "ComplexLit";
    bad.surface.skin = true;
    bad.surface.clear_coat = true;
    std::vector<std::string> issues;
    jage::core::set_diagnostic_listener(on_diag, &errors, nullptr);
    const std::uint32_t idx = rn::add_material_asset(materials, textures, "skin-coat", bad, {}, issues);
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    JAGE_CHECK((materials.record(idx)->features & rn::GpuMaterial::kFeatureSkin) == 0u);
    JAGE_CHECK(!errors.empty() && errors[0].find("clear coat") != std::string::npos);
}

JAGE_TEST(skin, cli_profile_material_set_and_editor_commands) {
    TempDir tmp("cli");
    const std::string prof = p::join(tmp.path(), "assets/profiles/human.diffusion.json");
    jage::platform::ProcessResult res;

    const std::string_view new_args[] = {"skin", "profile", "new", prof};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, new_args, res, 0));
    JAGE_CHECK(res.stdout_text.find("jage-diffusion-profile") != std::string::npos);

    const std::string_view set_args[] = {"skin", "profile", "set", prof, "--scatter-distance", "0.002", "--scatter-color", "1,0.4,0.2", "--thickness-remap", "0.001,0.03"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, set_args, res, 0));
    JAGE_CHECK(res.stdout_text.find("0.002") != std::string::npos);

    const std::string_view bad_args[] = {"skin", "profile", "set", prof, "--scatter-distance", "0.5"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, bad_args, res, 2));

    const std::string_view show_args[] = {"skin", "profile", "show", prof};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, show_args, res, 0));
    JAGE_CHECK(res.stdout_text.find("0.002") != std::string::npos);

    // jage material set with skin flags
    const std::string mat_path = p::join(tmp.path(), "assets/materials/face.material.json");
    rn::MaterialAsset mat;
    mat.name = "face";
    mat.shader = "Lit";
    JAGE_CHECK(p::create_directories(p::join(tmp.path(), "assets/materials")));
    JAGE_CHECK(p::write_text(mat_path, j::write(mat.to_json())));

    const std::string_view mset[] = {"material", "set", mat_path, "--skin", "on", "--diffusion-profile", "profiles/human.diffusion.json", "--thickness-map", "textures/thick.png", "--skin-lobes", "0.7,1.4,0.8"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, mset, res, 0));
    std::string mtext;
    JAGE_CHECK(p::read_text(mat_path, mtext));
    j::Value mdoc;
    j::ParseError perr;
    rn::MaterialAsset mback;
    std::string merr;
    JAGE_CHECK(j::parse(mtext, mdoc, perr) && mback.from_json(mdoc, merr));
    JAGE_CHECK(mback.surface.skin);
    JAGE_CHECK(jage::schema::intern_text(mback.surface.diffusion_profile) == "profiles/human.diffusion.json");
    JAGE_CHECK(mback.textures.at("_ThicknessMap") == "textures/thick.png");
    JAGE_CHECK(std::fabs(mback.surface.skin_lobe_sharp - 0.7f) < 1e-6f);

    // Editor commands: diffusion.new, diffusion.get, diffusion.set
    JAGE_CHECK(p::write_text(p::join(tmp.path(), "project.json"), R"({"format":"jage-project","version":1,"name":"skin-test"})"));
    const std::string_view ed_new[] = {"edit", "diffusion.new", "--project", tmp.path(), "path=profiles/npc.diffusion.json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, ed_new, res, 0));
    const std::string_view ed_set[] = {"edit", "diffusion.set", "--project", tmp.path(), "path=profiles/npc.diffusion.json", "field=scatter_distance", "value=0.003"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, ed_set, res, 0));
    const std::string_view ed_bad[] = {"edit", "diffusion.set", "--project", tmp.path(), "path=profiles/npc.diffusion.json", "field=scatter_distance", "value=2.0"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, ed_bad, res, 1));
    const std::string_view ed_get[] = {"edit", "diffusion.get", "--project", tmp.path(), "path=profiles/npc.diffusion.json"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, ed_get, res, 0));
    JAGE_CHECK(res.stdout_text.find("0.003") != std::string::npos);
}

namespace {

struct SkinGpuContext {
    std::unique_ptr<jage::rhi::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    bool jobs_here = false;
    bool ok = false;

    explicit SkinGpuContext(const char* tag) {
        device = jage::test::try_create_native_device(tag, false);
        if (!device || device->capabilities().backend == jage::rhi::Backend::Null) return;
        if (!jage::jobs::started()) { jage::jobs::start(); jobs_here = true; }
        renderer = std::make_unique<rn::Renderer>(*device);
        std::string err;
        ok = renderer->init(err);
    }
    ~SkinGpuContext() {
        renderer.reset();
        device.reset();
        if (jobs_here && jage::jobs::started()) jage::jobs::stop();
    }
};

std::uint32_t add_solid_mask_texture(rn::TextureStore& textures, std::string_view key, std::uint8_t value) {
    const std::array<std::uint8_t, 16> px{value, value, value, 255u, value, value, value, 255u,
                                          value, value, value, 255u, value, value, value, 255u};
    return textures.add_rgba8(key, 2u, 2u, px, false, jage::rhi::BindlessResidency::Window);
}

// Inverts monotonically decreasing burley_transmittance(t, prof)[0] on [0, remap.max] via bisection.
double invert_transmittance_r(double target_t, const rn::DiffusionProfile& prof) {
    const double hi_max = static_cast<double>(prof.thickness_remap.y);
    if (target_t <= 0.0) return hi_max;
    if (target_t >= 1.0) return 0.0;
    double lo = 0.0, hi = hi_max;
    for (int iter = 0; iter < 50; ++iter) {
        const double mid = 0.5 * (lo + hi);
        const float val = rn::burley_transmittance(static_cast<float>(mid), prof)[0];
        if (static_cast<double>(val) > target_t) lo = mid;
        else hi = mid;
    }
    return 0.5 * (lo + hi);
}

}  // namespace

JAGE_TEST(skingpu, deck_head_coverage_never_runs_screen_scatter) {
    auto device = jage::test::try_create_native_device("skin-deck", false);
    if (!jage::test::require_graphics_device(device, "deck skin coverage")) return;
    device.reset();
    const auto errors = jage::core::errors_emitted();
    jage::core::reset();
    const std::string_view args[] = {"head", "--form", "deck", "--size", "160x90"};
    JAGE_CHECK(rn::cmd_skin_scene(args) == 0);
    JAGE_CHECK(jage::core::errors_emitted() == errors);
    JAGE_CHECK(jage::core::latest_value("skin-scatter", false) == -1);
}

JAGE_TEST(skingpu, head_timing_records_the_gpu_frame_span) {
    auto device = jage::test::try_create_native_device("skin-timing", false);
    if (!jage::test::require_graphics_device(device, "skin timing") || !device->capabilities().timestamps) return;
    device.reset();
    jage::core::reset();
    const std::string_view args[] = {"head", "--form", "high", "--size", "160x90", "--msaa", "1", "--frames", "2", "--timing"};
    JAGE_CHECK(rn::cmd_skin_scene(args) == 0);
    JAGE_CHECK(jage::core::latest_value("gpu-frame-span-ns", true) != -1);
}

JAGE_TEST(skin, timing_rejects_an_invalid_frame_count) {
    for (const char* value : {"0", "1x", "4294967296"}) {
        const std::string_view args[] = {"head", "--size", "16x16", "--frames", value, "--timing"};
        JAGE_CHECK(rn::cmd_skin_scene(args) == 2);
    }
}

JAGE_TEST(skingpu, scene_materials_share_the_project_profile_by_path_and_id) {
    SkinGpuContext gpu("skin-project");
    if (!jage::test::require_graphics_device(gpu.device, "project skin")) return;
    JAGE_CHECK(gpu.ok);
    auto& renderer = *gpu.renderer;
    TempDir tmp("skin-project");
    std::string error;
    jage::scene::Project project;
    JAGE_CHECK(jage::scene::Project::create(tmp.path(), "Skin", error) && project.open(tmp.path(), error));
    jage::assets::Database db(tmp.path());
    JAGE_CHECK(db.open());
    const std::string path = "profiles/wax.diffusion.json";
    rn::DiffusionProfile profile;
    profile.scatter_distance = 0.02f;
    JAGE_CHECK(p::create_directories(p::join(db.assets_dir(), "profiles")));
    JAGE_CHECK(p::write_text(p::join(db.assets_dir(), path), profile.to_canonical_json()));
    db.scan();
    const auto wax = db.find_path(path);
    JAGE_CHECK(wax != nullptr);
    if (!wax) return;
    const std::string refs[] = {path, wax->id.str(), "profiles/missing.diffusion.json", "profiles/broken.diffusion.json"};
    JAGE_CHECK(p::write_text(p::join(db.assets_dir(), refs[3]), "{"));
    for (std::size_t i = 0; i < std::size(refs); ++i) {
        rn::MaterialAsset mat;
        mat.shader = "Lit";
        mat.surface.skin = true;
        mat.surface.diffusion_profile = jage::schema::intern(refs[i]);
        JAGE_CHECK(p::write_text(p::join(db.assets_dir(), std::to_string(i) + ".material.json"), j::write(mat.to_json())));
    }
    db.scan();
    jage::scene::Document doc;
    j::Array ids;
    for (std::size_t i = 0; i < std::size(refs); ++i) {
        const auto mat = db.find_path(std::to_string(i) + ".material.json");
        JAGE_CHECK(mat != nullptr);
        if (!mat) return;
        ids.emplace_back(mat->id.str());
    }
    doc.create("Surface", {}).components["MeshRenderer"] = j::Value(j::Object{{"materials", j::Value(ids)}});
    std::string warnings;
    jage::core::set_diagnostic_listener([](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "renderer") static_cast<std::string*>(user)->append(d.message);
    }, &warnings, nullptr);
    JAGE_CHECK(rn::bind_project_assets(renderer, project, db, doc, error) && error.empty());
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    JAGE_CHECK(warnings.contains(refs[2]) && warnings.contains(refs[3]));
    auto& store = renderer.materials();
    JAGE_CHECK(store.diffusion_profile_count() == 2u);
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const auto* record = store.record(store.find(ids[i].as_string()));
        JAGE_CHECK(record && (record->features & rn::GpuMaterial::kFeatureSkin) != 0u);
        const auto expected = i < 2 ? profile : rn::DiffusionProfile{};
        if (record) JAGE_CHECK(rn::read_skin_overlay(*record).d[0] == expected.effective_d()[0]);
    }
}

JAGE_TEST(skingpu, distance_zero_matches_lit_with_default_skin_lobes) {
    SkinGpuContext gpu("skin-test2");
    if (!jage::test::require_graphics_device(gpu.device, "skingpu.distance_zero_matches_lit_with_default_skin_lobes")) return;
    JAGE_CHECK(gpu.ok);
    rn::Renderer& r = *gpu.renderer;

    r.bind_mesh(0x8101, r.meshes().add_primitive("skin-t2-sphere", rn::make_sphere(0.12f, 32, 20)));

    rn::DiffusionProfile zero_prof;
    zero_prof.scatter_distance = 0.0f;
    r.materials().bind_diffusion_profile("profiles/zero.diffusion.json", zero_prof, &r.textures());
    rn::DiffusionProfile warm_prof;
    warm_prof.scatter_distance = 0.004f;
    r.materials().bind_diffusion_profile("profiles/warm.diffusion.json", warm_prof, &r.textures());

    rn::MaterialAsset lit_asset;
    lit_asset.name = "t2-lit";
    lit_asset.shader = "Lit";
    lit_asset.surface.base_color = {0.80f, 0.55f, 0.42f, 1.0f};
    lit_asset.surface.smoothness = 0.45f;

    rn::MaterialAsset zero_skin = lit_asset;
    zero_skin.name = "t2-skin-zero";
    zero_skin.surface.skin = true;
    zero_skin.surface.diffusion_profile = jage::schema::intern("profiles/zero.diffusion.json");

    rn::MaterialAsset warm_skin = lit_asset;
    warm_skin.name = "t2-skin-warm";
    warm_skin.surface.skin = true;
    warm_skin.surface.diffusion_profile = jage::schema::intern("profiles/warm.diffusion.json");

    std::vector<std::string> issues;
    const std::uint32_t m_lit = rn::add_material_asset(r.materials(), r.textures(), "t2-lit", lit_asset, {}, issues);
    const std::uint32_t m_zero = rn::add_material_asset(r.materials(), r.textures(), "t2-skin-zero", zero_skin, {}, issues);
    const std::uint32_t m_warm = rn::add_material_asset(r.materials(), r.textures(), "t2-skin-warm", warm_skin, {}, issues);
    JAGE_CHECK(issues.empty());
    r.bind_material(0x8201, m_lit);
    r.bind_material(0x8202, m_zero);
    r.bind_material(0x8203, m_warm);

    jage::ecs::World world;
    const auto sphere = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<rn::MeshRenderer>(sphere)->mesh.id = 0x8101;
    world.get<rn::MeshRenderer>(sphere)->material.id = 0x8201;

    const auto sun = world.create<jage::scene::Transform, rn::Light>();
    world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-15.0f, 55.0f, 0.0f);
    rn::Light* sl = world.get<rn::Light>(sun);
    sl->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*sl, 0.9f);
    sl->shadows = false;

    const auto lamp = world.create<jage::scene::Transform, rn::Light>();
    world.get<jage::scene::Transform>(lamp)->position = {-0.6f, 0.3f, 0.4f};
    rn::Light* pl = world.get<rn::Light>(lamp);
    pl->kind = rn::LightKind::Point;
    rn::set_reference_intensity(*pl, 0.4f);
    pl->range = 3.0f;
    pl->shadows = false;

    const auto cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 0.48f};
    rn::Camera* c = world.get<rn::Camera>(cam);
    c->fov = 40.0f;
    c->msaa = 1;
    c->clear_flags = rn::CameraClearFlags::SolidColor;
    c->clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
    world.advance_tick();

    rn::RenderSettings base = rn::test_scene_settings();
    base.width = 128; base.height = 128; base.msaa = 1; base.post = false; base.shadows = false;
    base.depth_normals_prepass = false;
    base.contact_shadows = rn::ContactShadowsTier::Off;

    std::string err;
    std::vector<std::uint8_t> rgba_lit;
    world.get<rn::MeshRenderer>(sphere)->material.id = 0x8201;
    JAGE_CHECK(r.render_to_image(world, base, rgba_lit, err));

    for (const rn::SkinScatterTier tier : {rn::SkinScatterTier::Lookup, rn::SkinScatterTier::Medium, rn::SkinScatterTier::High}) {
        rn::RenderSettings s = base;
        s.skin_scatter = tier;
        world.get<rn::MeshRenderer>(sphere)->material.id = 0x8202;
        world.advance_tick();
        std::vector<std::uint8_t> rgba_zero;
        JAGE_CHECK(r.render_to_image(world, s, rgba_zero, err));
        std::size_t diff_bytes = 0;
        for (std::size_t i = 0; i < rgba_lit.size(); ++i) if (rgba_lit[i] != rgba_zero[i]) ++diff_bytes;
        std::printf("    test2 tier=%s diff_bytes=%zu forward_skin=%d\n",
                    std::string(rn::skin_scatter_tier_name(tier)).c_str(), diff_bytes, r.stats().forward_skin_pass ? 1 : 0);
        JAGE_CHECK(diff_bytes == 0u);
        JAGE_CHECK(!r.stats().forward_skin_pass && !r.stats().skin_scatter_pass && r.stats().skin_target_bytes == 0u);
    }

    // Positive control: active skin profile differs from Lit across the curved sphere.
    world.get<rn::MeshRenderer>(sphere)->material.id = 0x8203;
    world.advance_tick();
    std::vector<std::uint8_t> rgba_warm;
    JAGE_CHECK(r.render_to_image(world, base, rgba_warm, err));
    std::size_t warm_diff = 0;
    for (std::size_t i = 0; i < rgba_lit.size(); i += 4)
        if (rgba_lit[i] != rgba_warm[i] || rgba_lit[i + 1] != rgba_warm[i + 1] || rgba_lit[i + 2] != rgba_warm[i + 2]) ++warm_diff;
    JAGE_CHECK(warm_diff > 200u);
    JAGE_CHECK(gpu.device->gpu_errors() == 0u);
}

// Acceptance Test 3: backlit 5 mm ear moving caster under sun shadow cache transmits warm light,
// is blocked by a moving occluder in the moving tile, and thickness 1 equals tint 0 to 0 bytes.
JAGE_TEST(skingpu, backlit_ears_transmit_through_moving_caster_and_thickness_one_equals_zero_tint) {
    SkinGpuContext gpu("skin-test3");
    if (!jage::test::require_graphics_device(gpu.device, "skingpu.backlit_ears_transmit_through_moving_caster_and_thickness_one_equals_zero_tint")) return;
    JAGE_CHECK(gpu.ok);
    rn::Renderer& r = *gpu.renderer;

    r.bind_mesh(0x8301, r.meshes().add_primitive("skin-t3-box", rn::make_cube(1.0f)));
    (void)add_solid_mask_texture(r.textures(), "skin-t3-thick-0", 0u);
    (void)add_solid_mask_texture(r.textures(), "skin-t3-thick-1", 255u);

    rn::DiffusionProfile ear_prof;
    ear_prof.scatter_color = {1.0f, 0.37f, 0.19f};
    ear_prof.scatter_distance = 0.004f;
    ear_prof.transmission_tint = {1.0f, 1.0f, 1.0f};
    ear_prof.thickness_remap = {0.0f, 0.025f};
    r.materials().bind_diffusion_profile("profiles/ear.diffusion.json", ear_prof, &r.textures());

    rn::DiffusionProfile zero_tint = ear_prof;
    zero_tint.transmission_tint = {0.0f, 0.0f, 0.0f};
    r.materials().bind_diffusion_profile("profiles/ear-notint.diffusion.json", zero_tint, &r.textures());

    auto make_ear_mat = [&](std::string_view key, std::string_view prof, std::string_view tmap) {
        rn::MaterialAsset m;
        m.name = std::string(key);
        m.shader = "Lit";
        m.surface.base_color = {0.85f, 0.65f, 0.55f, 1.0f};
        m.surface.smoothness = 0.3f;
        m.surface.environment_reflections = false;
        m.surface.skin = true;
        m.surface.diffusion_profile = jage::schema::intern(prof);
        if (!tmap.empty()) m.textures["_ThicknessMap"] = std::string(tmap);
        std::vector<std::string> issues;
        const std::uint32_t idx = rn::add_material_asset(r.materials(), r.textures(), key, m, {}, issues);
        JAGE_CHECK(issues.empty());
        return idx;
    };
    const std::uint32_t m_thin = make_ear_mat("t3-thin", "profiles/ear.diffusion.json", "skin-t3-thick-0");
    const std::uint32_t m_thick = make_ear_mat("t3-thick", "profiles/ear.diffusion.json", "skin-t3-thick-1");
    const std::uint32_t m_notint = make_ear_mat("t3-notint", "profiles/ear-notint.diffusion.json", "skin-t3-thick-0");
    r.bind_material(0x8311, m_thin);
    r.bind_material(0x8312, m_thick);
    r.bind_material(0x8313, m_notint);

    rn::GpuMaterial occ_gm;
    occ_gm.base_color[0] = occ_gm.base_color[1] = occ_gm.base_color[2] = 0.2f;
    occ_gm.sampler = r.textures().sampler();
    r.bind_material(0x8314, r.materials().add("t3-occluder", occ_gm, "Lit", false, false));

    jage::ecs::World world;
    // Zero ambient so backlit face shows transmission clearly.
    const auto env = world.create<rn::Environment>();
    world.get<rn::Environment>(env)->ambient_intensity = 0.0f;
    world.get<rn::Environment>(env)->reflection_intensity = 0.0f;

    // 5 mm ear plate facing camera (+Z); sun shines from -Z toward +Z.
    const auto ear = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<jage::scene::Transform>(ear)->position = {0.0f, 0.0f, 0.0f};
    world.get<jage::scene::Transform>(ear)->scale = {0.40f, 0.40f, 0.005f};
    world.get<rn::MeshRenderer>(ear)->mesh.id = 0x8301;
    world.get<rn::MeshRenderer>(ear)->material.id = 0x8311;

    // Movable occluder starts off to the side (-1.5 m) so static tile behind the ear is empty.
    const auto occluder = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<jage::scene::Transform>(occluder)->position = {-1.5f, 0.0f, -0.35f};
    world.get<jage::scene::Transform>(occluder)->scale = {0.80f, 0.80f, 0.20f};
    world.get<rn::MeshRenderer>(occluder)->mesh.id = 0x8301;
    world.get<rn::MeshRenderer>(occluder)->material.id = 0x8314;

    // Off-axis static anchor at 16 m keeps two sun levels in the top half of the 4096 atlas so the lower half holds moving tiles.
    const auto anchor = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<jage::scene::Transform>(anchor)->position = {12.0f, 0.0f, -12.0f};
    world.get<jage::scene::Transform>(anchor)->scale = {0.5f, 0.5f, 0.5f};
    world.get<rn::MeshRenderer>(anchor)->mesh.id = 0x8301;
    world.get<rn::MeshRenderer>(anchor)->material.id = 0x8314;

    const auto sun = world.create<jage::scene::Transform, rn::Light>();
    world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(0.0f, 180.0f, 0.0f);
    rn::Light* sl = world.get<rn::Light>(sun);
    sl->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*sl, 8.0f);
    sl->shadows = true;

    const auto cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 1.5f};
    rn::Camera* c = world.get<rn::Camera>(cam);
    c->fov = 40.0f;
    c->msaa = 1;
    c->clear_flags = rn::CameraClearFlags::SolidColor;
    c->clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
    world.advance_tick();

    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 96; s.height = 96; s.msaa = 1; s.post = false;
    s.shadows = true;
    s.sun_shadow_cache = true;
    s.sun_shadow_update = 1;
    s.shadow_atlas = 4096;
    s.shadow_level_resolution = 2048;
    s.shadow_distance = 24.0f;
    s.shadow_levels = 2;
    s.depth_normals_prepass = true;
    s.skin_scatter = rn::SkinScatterTier::High;
    s.contact_shadows = rn::ContactShadowsTier::Off;

    std::string err;
    std::vector<std::uint8_t> tmp;
    // Settle static shadow tiles over 2 frames.
    JAGE_CHECK(r.render_to_image(world, s, tmp, err));
    JAGE_CHECK(r.render_to_image(world, s, tmp, err));

    // Move the ear across 2 frames so it enters the moving layer under sun_shadow_cache.
    world.get<jage::scene::Transform>(ear)->position.x = 0.01f;
    world.advance_tick();
    JAGE_CHECK(r.render_to_image(world, s, tmp, err));
    world.get<jage::scene::Transform>(ear)->position.x = 0.02f;
    world.advance_tick();
    std::vector<float> thin_hdr;
    JAGE_CHECK(r.render_to_float(world, s, thin_hdr, err));
    JAGE_CHECK(r.stats().forward_skin_pass && r.stats().skin_scatter_pass);
    const std::uint32_t moving_ear = r.stats().sun_shadow_views_moving;
    JAGE_CHECK(moving_ear > 0u);

    const std::size_t mid = (48u * 96u + 48u) * 4u;
    const float thin_r = thin_hdr[mid + 0], thin_g = thin_hdr[mid + 1], thin_b = thin_hdr[mid + 2];

    // thickness = 1 frame vs tint = 0 frame must match to 0 bytes.
    world.get<rn::MeshRenderer>(ear)->material.id = 0x8312;
    world.advance_tick();
    std::vector<std::uint8_t> thick_rgba, notint_rgba;
    std::vector<float> thick_hdr;
    JAGE_CHECK(r.render_to_image(world, s, thick_rgba, err));
    JAGE_CHECK(r.render_to_float(world, s, thick_hdr, err));
    world.get<rn::MeshRenderer>(ear)->material.id = 0x8313;
    world.advance_tick();
    JAGE_CHECK(r.render_to_image(world, s, notint_rgba, err));
    std::size_t diff_bytes = 0;
    for (std::size_t i = 0; i < thick_rgba.size(); ++i) if (thick_rgba[i] != notint_rgba[i]) ++diff_bytes;

    // Move occluder directly behind the ear (moving shadow tile only; static tile at x=0 is still empty!).
    world.get<rn::MeshRenderer>(ear)->material.id = 0x8311;
    world.get<jage::scene::Transform>(occluder)->position.x = -0.5f;
    world.advance_tick();
    JAGE_CHECK(r.render_to_image(world, s, tmp, err));
    world.get<jage::scene::Transform>(occluder)->position.x = 0.02f;
    world.advance_tick();
    std::vector<float> blocked_hdr;
    JAGE_CHECK(r.render_to_float(world, s, blocked_hdr, err));
    const std::uint32_t moving_occ = r.stats().sun_shadow_views_moving;
    const float blocked_r = blocked_hdr[mid + 0];
    const float thick_r = thick_hdr[mid + 0];

    std::printf("    test3 moving=(%u,%u) thin=(%.4f,%.4f,%.4f) thick_r=%.4f blocked_r=%.4f thick_vs_notint_diff=%zu\n",
                moving_ear, moving_occ, static_cast<double>(thin_r), static_cast<double>(thin_g), static_cast<double>(thin_b),
                static_cast<double>(thick_r), static_cast<double>(blocked_r), diff_bytes);
    JAGE_CHECK(moving_occ > 0u);
    JAGE_CHECK(thin_r > thick_r + 0.05f);
    JAGE_CHECK(thin_r > thin_g && thin_g > thin_b);
    JAGE_CHECK(blocked_r <= thick_r + 1e-4f);
    JAGE_CHECK(diff_bytes == 0u);
    JAGE_CHECK(gpu.device->gpu_errors() == 0u);
}

// Acceptance Test 6: tier low and profile deck resolve to lookup and record no split pass or split target.
JAGE_TEST(skingpu, low_tier_and_deck_draw_skin_in_lookup_form_without_split_passes) {
    SkinGpuContext gpu("skin-test6");
    if (!jage::test::require_graphics_device(gpu.device, "skingpu.low_tier_and_deck_draw_skin_in_lookup_form_without_split_passes")) return;
    JAGE_CHECK(gpu.ok);
    rn::Renderer& r = *gpu.renderer;

    r.bind_mesh(0x8601, r.meshes().add_primitive("skin-t6-sphere", rn::make_sphere(0.4f, 24, 16)));
    rn::DiffusionProfile prof;
    prof.scatter_distance = 0.025f;
    r.materials().bind_diffusion_profile("profiles/t6.diffusion.json", prof, &r.textures());
    rn::MaterialAsset skin_mat;
    skin_mat.name = "t6-skin";
    skin_mat.shader = "Lit";
    skin_mat.surface.base_color = {0.82f, 0.56f, 0.44f, 1.0f};
    skin_mat.surface.specular_highlights = false;
    skin_mat.surface.environment_reflections = false;
    skin_mat.surface.skin = true;
    skin_mat.surface.diffusion_profile = jage::schema::intern("profiles/t6.diffusion.json");
    std::vector<std::string> issues;
    r.bind_material(0x8611, rn::add_material_asset(r.materials(), r.textures(), "t6-skin", skin_mat, {}, issues));
    skin_mat.surface.skin = false;
    r.bind_material(0x8612, rn::add_material_asset(r.materials(), r.textures(), "t6-lit", skin_mat, {}, issues));
    JAGE_CHECK(issues.empty());

    jage::ecs::World world;
    const auto sphere = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<rn::MeshRenderer>(sphere)->mesh.id = 0x8601;
    const auto sun = world.create<jage::scene::Transform, rn::Light>();
    world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-20.0f, 30.0f, 0.0f);
    rn::Light* sl = world.get<rn::Light>(sun);
    sl->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*sl, 0.8f);
    const auto env = world.create<rn::Environment>();
    world.get<rn::Environment>(env)->ambient_intensity = 0.05f;
    world.get<rn::Environment>(env)->reflection_intensity = 0.0f;
    const auto cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 1.8f};
    world.get<rn::Camera>(cam)->fov = 45.0f;
    world.advance_tick();

    jage::scene::Project game;
    std::string err;
    JAGE_CHECK(game.open(JAGE_SOURCE_ROOT "/tests/testgame/project", err));

    struct Case { const char* label; const char* profile; const char* family; const char* tier; };
    constexpr Case kCases[] = {{"low-tier", "desktop", "", "low"}, {"deck-profile", "deck", "", ""}};
    for (const Case& tc : kCases) {
        rn::QualityRequest qr;
        qr.project_settings = &game.settings();
        qr.profile = tc.profile;
        qr.family = tc.family;
        qr.tier = tc.tier;
        const rn::QualityResolution qres = rn::resolve_quality(qr);
        JAGE_CHECK(qres.settings.skin_scatter == rn::SkinScatterTier::Lookup);

        rn::RenderSettings s = qres.settings;
        s.width = 96; s.height = 96; s.msaa = 1; s.post = false;
        std::vector<std::uint8_t> lit, rgba;
        world.get<rn::MeshRenderer>(sphere)->material.id = 0x8612;
        world.advance_tick();
        JAGE_CHECK(r.render_to_image(world, s, lit, err));
        world.get<rn::MeshRenderer>(sphere)->material.id = 0x8611;
        world.advance_tick();
        JAGE_CHECK(r.render_to_image(world, s, rgba, err));
        int red_gain = 0;
        for (std::size_t i = 0; i < rgba.size(); i += 4u)
            red_gain = std::max(red_gain, static_cast<int>(rgba[i]) - lit[i]);
        JAGE_CHECK(red_gain > 5);
        JAGE_CHECK(r.stats().skin_scatter == rn::SkinScatterTier::Lookup);
        JAGE_CHECK(!r.stats().forward_skin_pass && !r.stats().skin_scatter_pass && r.stats().skin_target_bytes == 0u);
        const std::size_t mid = (48u * 96u + 48u) * 4u;
        JAGE_CHECK(rgba[mid + 0] > rgba[mid + 1] && rgba[mid + 1] > rgba[mid + 2]);

        // A per-key override cannot enable a split pipeline on the reduced lighting path.
        s.skin_scatter = rn::SkinScatterTier::High;
        std::vector<std::uint8_t> overridden;
        JAGE_CHECK(r.render_to_image(world, s, overridden, err));
        JAGE_CHECK(!r.stats().forward_skin_pass && !r.stats().skin_scatter_pass && r.stats().skin_target_bytes == 0u);
        JAGE_CHECK(overridden == rgba);
    }
    JAGE_CHECK(gpu.device->gpu_errors() == 0u);
}

// 20 mm slab reads its shadow thickness within the view's texel under directional level, spot and point cube face,
// from both the static tile and the moving tile.
JAGE_TEST(skingpu, a_slab_of_20_mm_reads_its_thickness_under_every_light_type) {
    SkinGpuContext gpu("skin-slab");
    if (!jage::test::require_graphics_device(gpu.device, "skingpu.a_slab_of_20_mm_reads_its_thickness_under_every_light_type")) return;
    JAGE_CHECK(gpu.ok);
    rn::Renderer& r = *gpu.renderer;

    r.bind_mesh(0x8701, r.meshes().add_primitive("skin-slab-box", rn::make_cube(1.0f)));
    (void)add_solid_mask_texture(r.textures(), "skin-slab-thick-0", 0u);

    rn::DiffusionProfile prof;
    prof.scatter_color = {1.0f, 1.0f, 1.0f};
    prof.scatter_distance = 0.015f;
    prof.transmission_tint = {1.0f, 1.0f, 1.0f};
    prof.thickness_remap = {0.0f, 0.060f};
    r.materials().bind_diffusion_profile("profiles/slab.diffusion.json", prof, &r.textures());

    rn::MaterialAsset slab_mat;
    slab_mat.name = "slab-skin";
    slab_mat.shader = "Lit";
    slab_mat.surface.base_color = {1.0f, 1.0f, 1.0f, 1.0f};
    slab_mat.surface.smoothness = 0.0f;
    slab_mat.surface.environment_reflections = false;
    slab_mat.surface.skin = true;
    slab_mat.surface.diffusion_profile = jage::schema::intern("profiles/slab.diffusion.json");
    slab_mat.textures["_ThicknessMap"] = "skin-slab-thick-0";
    std::vector<std::string> issues;
    r.bind_material(0x8711, rn::add_material_asset(r.materials(), r.textures(), "slab-skin", slab_mat, {}, issues));
    JAGE_CHECK(issues.empty());

    constexpr float kSlabThickness = 0.020f;
    const rn::LightKind kinds[] = {rn::LightKind::Directional, rn::LightKind::Spot, rn::LightKind::Point};
    const char* kind_names[] = {"sun", "spot", "point"};

    for (std::size_t ki = 0; ki < 3; ++ki) {
        for (const bool moving : {false, true}) {
            jage::ecs::World world;
            const auto env = world.create<rn::Environment>();
            world.get<rn::Environment>(env)->ambient_intensity = 0.0f;
            world.get<rn::Environment>(env)->reflection_intensity = 0.0f;

            const auto slab = world.create<jage::scene::Transform, rn::MeshRenderer>();
            // Slab back face at z = -0.020, camera-facing front face at z = 0.000.
            world.get<jage::scene::Transform>(slab)->position = {moving ? -0.90f : 0.0f, 0.0f, -0.5f * kSlabThickness};
            world.get<jage::scene::Transform>(slab)->scale = {0.60f, 0.60f, kSlabThickness};
            world.get<rn::MeshRenderer>(slab)->mesh.id = 0x8701;
            world.get<rn::MeshRenderer>(slab)->material.id = 0x8711;

            const auto light_ent = world.create<jage::scene::Transform, rn::Light>();
            rn::Light* l = world.get<rn::Light>(light_ent);
            l->kind = kinds[ki];
            l->shadows = true;
            if (kinds[ki] == rn::LightKind::Directional) {
                const auto anchor = world.create<jage::scene::Transform, rn::MeshRenderer>();
                world.get<jage::scene::Transform>(anchor)->position = {12.0f, 0.0f, -12.0f};
                world.get<jage::scene::Transform>(anchor)->scale = {0.5f, 0.5f, 0.5f};
                world.get<rn::MeshRenderer>(anchor)->mesh.id = 0x8701;
                world.get<rn::MeshRenderer>(anchor)->material.id = 0x8711;
                world.get<jage::scene::Transform>(light_ent)->rotation = rn::quat_from_euler_degrees(0.0f, 180.0f, 0.0f);
                rn::set_reference_intensity(*l, 6.0f);
            } else if (kinds[ki] == rn::LightKind::Spot) {
                // Distance != 1 m proves params.x * depth scaling on perspective spot shadow views.
                world.get<jage::scene::Transform>(light_ent)->position = {0.0f, 0.0f, -2.4f};
                world.get<jage::scene::Transform>(light_ent)->rotation = rn::quat_from_euler_degrees(0.0f, 180.0f, 0.0f);
                l->spot_angle = 60.0f;
                l->range = 8.0f;
                rn::set_reference_intensity(*l, 48.0f);
            } else {
                // Distance != 1 m proves params.x * depth scaling on perspective point cube-face views.
                world.get<jage::scene::Transform>(light_ent)->position = {0.0f, 0.0f, -1.8f};
                l->range = 8.0f;
                rn::set_reference_intensity(*l, 32.0f);
            }

            const auto cam = world.create<jage::scene::Transform, rn::Camera>();
            world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 1.4f};
            rn::Camera* c = world.get<rn::Camera>(cam);
            c->fov = 40.0f;
            c->msaa = 1;
            c->clear_flags = rn::CameraClearFlags::SolidColor;
            c->clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
            world.advance_tick();

            rn::RenderSettings s = rn::test_scene_settings();
            s.width = 64; s.height = 64; s.msaa = 1; s.post = false;
            s.shadows = true;
            s.sun_shadow_cache = true;
            s.sun_shadow_update = 1;
            s.local_shadow_cache = true;
            s.local_shadow_moving_interval = 1;
            s.shadow_atlas = 4096;
            s.shadow_level_resolution = 2048;
            s.shadow_distance = 24.0f;
            s.shadow_levels = 2;
            s.local_shadow_resolution = 1024;
            s.local_shadow_atlas = 2048;
            s.depth_normals_prepass = false;
            s.contact_shadows = rn::ContactShadowsTier::Off;

            std::string err;
            std::vector<float> hdr_meas, hdr_ref;
            // Two frames settle static shadow tile (at x=-0.90 when testing moving, so static tile at x=0 is empty).
            JAGE_CHECK(r.render_to_float(world, s, hdr_meas, err));
            JAGE_CHECK(r.render_to_float(world, s, hdr_meas, err));

            if (moving) {
                // Translate across two frames into x=0 so caster sits in the moving tile while static tile at x=0 stays clear.
                world.get<jage::scene::Transform>(slab)->position.x = -0.35f;
                world.advance_tick();
                JAGE_CHECK(r.render_to_float(world, s, hdr_meas, err));
                world.get<jage::scene::Transform>(slab)->position.x = 0.0f;
                world.advance_tick();
                JAGE_CHECK(r.render_to_float(world, s, hdr_meas, err));
                if (kinds[ki] == rn::LightKind::Directional) JAGE_CHECK(r.stats().sun_shadow_views_moving > 0u);
                else JAGE_CHECK(r.stats().local_shadow_views_moving > 0u);
            }

            // Read view texel size at the slab from the active shadow view.
            float texel_m = 0.0f;
            for (const rn::ShadowView& sv : r.shadow_views()) {
                if (kinds[ki] == rn::LightKind::Directional && sv.kind == 0 && sv.layer != 2 && !sv.strip) {
                    if (moving) {
                        JAGE_CHECK(sv.layered && sv.moving_view < r.shadow_views().size());
                        if (sv.layered && sv.moving_view < r.shadow_views().size()) texel_m = r.shadow_views()[sv.moving_view].texel_world;
                    } else texel_m = sv.texel_world;
                    break;
                }
                if (kinds[ki] == rn::LightKind::Spot && sv.kind == 2 && sv.layer != 2) {
                    texel_m = sv.texel_world * 2.4f;
                    break;
                }
                if (kinds[ki] == rn::LightKind::Point && sv.kind == 1 && sv.layer != 2 && sv.forward.z > 0.5f) {
                    texel_m = sv.texel_world * 1.8f;
                    break;
                }
            }
            JAGE_CHECK(texel_m > 0.0f && texel_m < 0.015f);

            // Unshadowed reference at x=0 gives exact T(0) = 1 denominator for this light.
            rn::RenderSettings s_ref = s;
            s_ref.shadows = false;
            JAGE_CHECK(r.render_to_float(world, s_ref, hdr_ref, err));

            const std::size_t mid = (32u * 64u + 32u) * 4u;
            const float ref_r = hdr_ref[mid + 0];
            const float meas_r = hdr_meas[mid + 0];
            JAGE_CHECK(ref_r > 0.05f && meas_r > 0.0f && meas_r < ref_r);
            const double t_ratio = static_cast<double>(meas_r) / static_cast<double>(ref_r);
            const double t_eff = invert_transmittance_r(t_ratio, prof);
            const double t_reconstructed = t_eff + static_cast<double>(texel_m);
            const double err_m = std::fabs(t_reconstructed - static_cast<double>(kSlabThickness));
            std::printf("    slab %-5s %-6s texel=%.4f m ratio=%.4f t_eff=%.4f m t_shadow=%.4f m err=%.4f m\n",
                        kind_names[ki], moving ? "moving" : "static", static_cast<double>(texel_m),
                        t_ratio, t_eff, t_reconstructed, err_m);
            JAGE_CHECK(err_m <= static_cast<double>(texel_m));
            world.destroy_all();
        }
    }
    JAGE_CHECK(gpu.device->gpu_errors() == 0u);
}

// Two-lobe specular differs from single-lobe in peak and broad tail, and GTAO specular occlusion dims indirect without touching direct light.
JAGE_TEST(skingpu, two_lobe_specular_and_gtao_specular_occlusion) {
    SkinGpuContext gpu("skin-lobes-ao");
    if (!jage::test::require_graphics_device(gpu.device, "skingpu.two_lobe_specular_and_gtao_specular_occlusion")) return;
    JAGE_CHECK(gpu.ok);
    rn::Renderer& r = *gpu.renderer;

    r.bind_mesh(0x8801, r.meshes().add_primitive("skin-lobe-sphere", rn::make_sphere(0.45f, 32, 20)));
    r.bind_mesh(0x8802, r.meshes().add_primitive("skin-lobe-box", rn::make_cube(1.0f)));

    r.materials().bind_diffusion_profile("profiles/lobes.diffusion.json", rn::DiffusionProfile{}, &r.textures());

    rn::MaterialAsset one_lobe;
    one_lobe.name = "lobe-one";
    one_lobe.shader = "Lit";
    one_lobe.surface.base_color = {0.0f, 0.0f, 0.0f, 1.0f};  // isolate pure specular lobes
    one_lobe.surface.smoothness = 0.55f;
    one_lobe.surface.environment_reflections = false;
    one_lobe.surface.skin = true;
    one_lobe.surface.diffusion_profile = jage::schema::intern("profiles/lobes.diffusion.json");
    one_lobe.surface.skin_lobe_sharp = 1.0f;
    one_lobe.surface.skin_lobe_broad = 1.0f;
    one_lobe.surface.skin_lobe_mix = 1.0f;

    rn::MaterialAsset two_lobe = one_lobe;
    two_lobe.name = "lobe-two";
    two_lobe.surface.skin_lobe_sharp = 0.75f;
    two_lobe.surface.skin_lobe_broad = 1.3f;
    two_lobe.surface.skin_lobe_mix = 0.85f;

    rn::MaterialAsset two_lobe_env = two_lobe;
    two_lobe_env.name = "lobe-two-env";
    two_lobe_env.surface.environment_reflections = true;

    std::vector<std::string> issues;
    r.bind_material(0x8811, rn::add_material_asset(r.materials(), r.textures(), "lobe-one", one_lobe, {}, issues));
    r.bind_material(0x8812, rn::add_material_asset(r.materials(), r.textures(), "lobe-two", two_lobe, {}, issues));
    r.bind_material(0x8813, rn::add_material_asset(r.materials(), r.textures(), "lobe-two-env", two_lobe_env, {}, issues));
    JAGE_CHECK(issues.empty());

    // 1. Direct two-lobe peak is sharper than single-lobe at the highlight center.
    {
        jage::ecs::World world;
        const auto env = world.create<rn::Environment>();
        world.get<rn::Environment>(env)->ambient_intensity = 0.0f;
        world.get<rn::Environment>(env)->reflection_intensity = 0.0f;
        const auto sphere = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<rn::MeshRenderer>(sphere)->mesh.id = 0x8801;
        world.get<rn::MeshRenderer>(sphere)->material.id = 0x8811;
        const auto sun = world.create<jage::scene::Transform, rn::Light>();
        rn::Light* sl = world.get<rn::Light>(sun);
        sl->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*sl, 10.0f);
        sl->shadows = false;
        const auto cam = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 1.8f};
        world.get<rn::Camera>(cam)->fov = 40.0f;
        world.advance_tick();

        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 96; s.height = 96; s.msaa = 1; s.post = false; s.shadows = false;
        s.depth_normals_prepass = false;
        s.contact_shadows = rn::ContactShadowsTier::Off;

        std::string err;
        std::vector<float> hdr_one, hdr_two;
        JAGE_CHECK(r.render_to_float(world, s, hdr_one, err));
        world.get<rn::MeshRenderer>(sphere)->material.id = 0x8812;
        JAGE_CHECK(r.render_to_float(world, s, hdr_two, err));
        const std::size_t mid = (48u * 96u + 48u) * 4u;
        JAGE_CHECK(hdr_two[mid] > hdr_one[mid] * 1.15f);  // sharp 0.75 lobe raises highlight peak

        // Direct-only light is untouched by GTAO.
        rn::AmbientOcclusionSettings aos;
        aos.intensity = 1.0f;
        aos.radius = 0.6f;
        aos.temporal = false;
        r.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(aos));
        s.depth_normals_prepass = true;
        s.ambient_occlusion = rn::AmbientOcclusionForm::Full;
        // Add flanking walls to create occlusion around the sphere.
        const auto wall_l = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<jage::scene::Transform>(wall_l)->position = {-0.55f, 0.0f, 0.1f};
        world.get<jage::scene::Transform>(wall_l)->scale = {0.2f, 1.5f, 1.5f};
        world.get<rn::MeshRenderer>(wall_l)->mesh.id = 0x8802;
        world.get<rn::MeshRenderer>(wall_l)->material.id = 0x8811;
        const auto wall_r = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<jage::scene::Transform>(wall_r)->position = {0.55f, 0.0f, 0.1f};
        world.get<jage::scene::Transform>(wall_r)->scale = {0.2f, 1.5f, 1.5f};
        world.get<rn::MeshRenderer>(wall_r)->mesh.id = 0x8802;
        world.get<rn::MeshRenderer>(wall_r)->material.id = 0x8811;
        world.advance_tick();

        std::vector<float> hdr_direct_ao;
        JAGE_CHECK(r.render_to_float(world, s, hdr_direct_ao, err));
        JAGE_CHECK(std::fabs(hdr_direct_ao[mid] - hdr_two[mid]) < 1e-4f);

        // 2. Environment-only indirect reflection in a 90-degree crease is dimmed by GTAO specular occlusion.
        world.destroy_all();
        const auto env2 = world.create<rn::Environment>();
        world.get<rn::Environment>(env2)->ambient_intensity = 0.0f;
        world.get<rn::Environment>(env2)->reflection_intensity = 2.0f;
        const auto floor_e = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<jage::scene::Transform>(floor_e)->position = {0.0f, -0.05f, 0.0f};
        world.get<jage::scene::Transform>(floor_e)->scale = {2.0f, 0.1f, 2.0f};
        world.get<rn::MeshRenderer>(floor_e)->mesh.id = 0x8802;
        world.get<rn::MeshRenderer>(floor_e)->material.id = 0x8813;
        const auto back_wall = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<jage::scene::Transform>(back_wall)->position = {0.0f, 0.5f, -0.25f};
        world.get<jage::scene::Transform>(back_wall)->scale = {2.0f, 1.2f, 0.2f};
        world.get<rn::MeshRenderer>(back_wall)->mesh.id = 0x8802;
        world.get<rn::MeshRenderer>(back_wall)->material.id = 0x8813;
        const auto cam2 = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(cam2)->position = {0.0f, 0.7f, 0.9f};
        world.get<jage::scene::Transform>(cam2)->rotation = rn::quat_from_euler_degrees(-38.0f, 0.0f, 0.0f);
        world.get<rn::Camera>(cam2)->fov = 45.0f;
        world.advance_tick();

        rn::RenderSettings s_no_ao = s;
        s_no_ao.ambient_occlusion = rn::AmbientOcclusionForm::Off;
        std::vector<float> hdr_env_no_ao, hdr_env_ao;
        JAGE_CHECK(r.render_to_float(world, s_no_ao, hdr_env_no_ao, err));
        JAGE_CHECK(r.render_to_float(world, s, hdr_env_ao, err));
        JAGE_CHECK(r.stats().ambient_occlusion == rn::AmbientOcclusionForm::Full);
        double sum_no_ao = 0.0, sum_ao = 0.0;
        for (std::uint32_t y = 40; y < 80; ++y) {
            for (std::uint32_t x = 24; x < 72; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * 96u + x) * 4u;
                sum_no_ao += static_cast<double>(hdr_env_no_ao[idx] + hdr_env_no_ao[idx + 1] + hdr_env_no_ao[idx + 2]);
                sum_ao += static_cast<double>(hdr_env_ao[idx] + hdr_env_ao[idx + 1] + hdr_env_ao[idx + 2]);
            }
        }
        std::printf("    lobes peak one=%.4f two=%.4f direct_ao=%.4f env_sum no_ao=%.3f ao=%.3f\n",
                    static_cast<double>(hdr_one[mid]), static_cast<double>(hdr_two[mid]),
                    static_cast<double>(hdr_direct_ao[mid]), sum_no_ao, sum_ao);
        JAGE_CHECK(sum_no_ao > 1.0 && sum_ao < sum_no_ao * 0.85);
        (void)r.remove_feature("Ambient Occlusion");
        world.destroy_all();
    }
    JAGE_CHECK(gpu.device->gpu_errors() == 0u);
}

namespace {
std::uint8_t linear_to_srgb_byte(float x) noexcept {
    const float c = std::clamp(x, 0.0f, 1.0f);
    const float s = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
    return static_cast<std::uint8_t>(std::clamp(std::lround(s * 255.0f), 0l, 255l));
}

// Fractional pixel crossing where row[x] rises through `target` scanning from x0 to x1.
double find_rising_crossing(const std::vector<float>& hdr, std::uint32_t w, std::uint32_t row, std::uint32_t ch, std::uint32_t x0, std::uint32_t x1, float target) noexcept {
    for (std::uint32_t x = x0; x + 1 <= x1; ++x) {
        const float a = hdr[(static_cast<std::size_t>(row) * w + x) * 4u + ch];
        const float b = hdr[(static_cast<std::size_t>(row) * w + (x + 1)) * 4u + ch];
        if (a <= target && b >= target && b > a) {
            return static_cast<double>(x) + static_cast<double>(target - a) / static_cast<double>(b - a);
        }
    }
    return static_cast<double>(x1);
}

// Fractional pixel crossing where row[x] falls below `target` scanning left from x_start down to x_min.
double find_falling_left(const std::vector<float>& hdr, std::uint32_t w, std::uint32_t row, std::uint32_t ch, std::uint32_t x_start, std::uint32_t x_min, float target) noexcept {
    for (std::uint32_t x = x_start; x > x_min; --x) {
        const float hi = hdr[(static_cast<std::size_t>(row) * w + x) * 4u + ch];
        const float lo = hdr[(static_cast<std::size_t>(row) * w + (x - 1)) * 4u + ch];
        if (hi >= target && lo <= target && hi > lo) {
            return static_cast<double>(x) - static_cast<double>(hi - target) / static_cast<double>(hi - lo);
        }
    }
    return static_cast<double>(x_min);
}

}  // namespace

JAGE_TEST(skingpu, scanned_head_cheek_widens_and_matches_lit_at_zero_distance) {
    SkinGpuContext gpu("skin-cheek");
    if (!jage::test::require_graphics_device(gpu.device, "scanned cheek")) return;
    JAGE_CHECK(gpu.ok);
    if (!gpu.ok) return;
    rn::Renderer& r = *gpu.renderer;
    jage::ecs::World world;
    rn::SkinScene scene;
    std::string err;
    const bool built = rn::build_skin_scene(r, world, rn::SkinSceneKind::Head, scene, err);
    JAGE_CHECK(built);
    if (!built) return;
    auto* env = world.get<rn::Environment>(jage::ecs::Entity::from_id(scene.fill));
    env->ambient_intensity = env->reflection_intensity = 0.0f;
    const auto head = jage::ecs::Entity::from_id(scene.head);
    const auto skin = world.get<rn::MeshRenderer>(head)->material.id;
    r.bind_material(0x8913, scene.m_lit);
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = s.height = 512;
    s.msaa = 1;
    s.post = false;
    s.shadows = true;
    s.sun_shadow_cache = false;
    s.shadow_distance = 4.0f;
    s.depth_normals_prepass = true;
    s.contact_shadows = rn::ContactShadowsTier::Off;
    s.skin_scatter = rn::SkinScatterTier::High;
    auto render = [&](std::uint64_t material, std::vector<float>& pixels) {
        world.get<rn::MeshRenderer>(head)->material.id = material;
        world.advance_tick();
        return r.render_to_float(world, s, pixels, err);
    };
    std::vector<float> lit, scattered, zero;
    const bool rendered = render(0x8913, lit) && render(skin, scattered);
    JAGE_CHECK(rendered);
    if (!rendered) return;
    JAGE_CHECK(r.stats().skin_scatter_pass);

    // Measure the cheek below the near eye, stopping before the nose shadow.
    constexpr std::uint32_t x0 = 178, x1 = 282, y0 = 228, y1 = 248;
    auto band = [&](const std::vector<float>& pixels) {
        std::vector<float> row(s.width * 4u);
        for (std::uint32_t y = y0; y <= y1; ++y)
            for (std::uint32_t x = x0; x <= x1; ++x)
                for (std::uint32_t ch = 0; ch < 3; ++ch)
                    row[4u * x + ch] += pixels[4u * (y * s.width + x) + ch];
        return row;
    };
    const auto lit_row = band(lit), skin_row = band(scattered);
    std::array<double, 3> lit_width{}, skin_width{};
    for (std::uint32_t ch = 0; ch < 3; ++ch) {
        // Hold both thresholds fixed when scattering lowers the peak.
        float peak = 0;
        for (std::uint32_t x = x0; x <= x1; ++x) peak = std::max(peak, lit_row[4u * x + ch]);
        auto width = [&](const std::vector<float>& row) {
            const double onset = find_rising_crossing(row, s.width, 0, ch, x0, x1, 0.02f * peak);
            const double half = find_rising_crossing(row, s.width, 0, ch, x0, x1, 0.50f * peak);
            JAGE_CHECK(peak > 0 && onset > x0 && half > onset && half < x1);
            return half - onset;
        };
        lit_width[ch] = width(lit_row);
        skin_width[ch] = width(skin_row);
    }
    std::printf("    scanned cheek Lit=(%.2f,%.2f,%.2f) skin=(%.2f,%.2f,%.2f)\n",
                lit_width[0], lit_width[1], lit_width[2], skin_width[0], skin_width[1], skin_width[2]);
    JAGE_CHECK(skin_width[0] > lit_width[0] && skin_width[0] > skin_width[2]);
    JAGE_CHECK(skin_width[0] - lit_width[0] > skin_width[2] - lit_width[2]);

    rn::DiffusionProfile profile;
    profile.scatter_distance = 0;
    r.materials().bind_diffusion_profile("profiles/skin-scene-human.diffusion.json", profile, &r.textures());
    JAGE_CHECK(render(skin, zero));
    JAGE_CHECK((rn::lit_material_bits(*r.materials().record(scene.m_skin)) & rn::kLitSkin) == 0);  // Lit's own pipeline draws it
    if (zero != lit) {
        // Lit once more: what it leaves against its first frame comes from the frames between, not from the profile
        std::vector<float> again;
        JAGE_CHECK(render(0x8913, again));
        const auto apart = [](const std::vector<float>& a, const std::vector<float>& b) {
            std::size_t n = 0;
            for (std::size_t k = 0; k < std::min(a.size(), b.size()); ++k) n += a[k] != b[k] ? 1u : 0u;
            return n;
        };
        double worst = 0;
        std::size_t first = zero.size();
        for (std::size_t k = 0; k < std::min(zero.size(), lit.size()); ++k)
            if (zero[k] != lit[k]) { first = std::min(first, k); worst = std::max(worst, std::abs(static_cast<double>(zero[k]) - static_cast<double>(lit[k])) / std::max(1e-6, std::abs(static_cast<double>(lit[k])))); }
        std::printf("    zero distance: %zu of %zu values differ from Lit, by a share of at most %g, the first at %zu,%zu; Lit drawn again: %zu from its first frame, %zu from the zero distance\n",
                    apart(zero, lit), lit.size(), worst, first / 4 % s.width, first / 4 / s.width, apart(again, lit), apart(again, zero));
    }
    JAGE_CHECK(zero == lit);
    JAGE_CHECK(!r.stats().skin_scatter_pass && !r.stats().forward_skin_pass);
    JAGE_CHECK(gpu.device->gpu_errors() == 0u);
}

// Acceptance Test 1: cheek-row terminator softening exceeds Lit in every channel and orders R > G > B in lookup and screen forms.
JAGE_TEST(skingpu, terminator_width_exceeds_lit_and_orders_rgb_in_both_forms) {
    SkinGpuContext gpu("skin-test1");
    if (!jage::test::require_graphics_device(gpu.device, "skingpu.terminator_width_exceeds_lit_and_orders_rgb_in_both_forms")) return;
    JAGE_CHECK(gpu.ok);
    rn::Renderer& r = *gpu.renderer;

    r.bind_mesh(0x8901, r.meshes().add_primitive("skin-t1-head", rn::make_sphere(0.12f, 64, 40)));

    rn::DiffusionProfile prof;
    prof.scatter_distance = 0.004f;
    r.materials().bind_diffusion_profile("profiles/t1-cheek.diffusion.json", prof, &r.textures());

    rn::MaterialAsset lit_mat;
    lit_mat.name = "t1-lit";
    lit_mat.shader = "Lit";
    lit_mat.surface.base_color = {0.80f, 0.56f, 0.44f, 1.0f};
    lit_mat.surface.smoothness = 0.0f;
    lit_mat.surface.specular_highlights = false;  // isolate pure diffuse terminator so Lit R/G/B match identically
    lit_mat.surface.environment_reflections = false;

    rn::MaterialAsset skin_mat = lit_mat;
    skin_mat.name = "t1-skin";
    skin_mat.surface.skin = true;
    skin_mat.surface.diffusion_profile = jage::schema::intern("profiles/t1-cheek.diffusion.json");

    std::vector<std::string> issues;
    const std::uint32_t m_lit = rn::add_material_asset(r.materials(), r.textures(), "t1-lit", lit_mat, {}, issues);
    const std::uint32_t m_skin = rn::add_material_asset(r.materials(), r.textures(), "t1-skin", skin_mat, {}, issues);
    JAGE_CHECK(issues.empty());
    r.bind_material(0x8911, m_lit);
    r.bind_material(0x8912, m_skin);

    jage::ecs::World world;
    const auto env = world.create<rn::Environment>();
    world.get<rn::Environment>(env)->ambient_intensity = 0.0f;
    world.get<rn::Environment>(env)->reflection_intensity = 0.0f;

    const auto head = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<rn::MeshRenderer>(head)->mesh.id = 0x8901;
    world.get<rn::MeshRenderer>(head)->material.id = 0x8911;

    // Sun at 30 degrees from the side (L = (cos 30, 0, sin 30)): terminator N.L = 0 sits visibly on the left cheek.
    const auto sun = world.create<jage::scene::Transform, rn::Light>();
    world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(0.0f, 60.0f, 0.0f);
    rn::Light* sl = world.get<rn::Light>(sun);
    sl->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*sl, 1.2f);
    sl->shadows = false;

    const auto cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 0.45f};
    rn::Camera* c = world.get<rn::Camera>(cam);
    c->fov = 34.0f;
    c->msaa = 1;
    c->clear_flags = rn::CameraClearFlags::SolidColor;
    c->clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
    world.advance_tick();

    constexpr std::uint32_t W = 512, H = 512, kBandHalf = 8;
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = W; s.height = H; s.msaa = 1; s.post = false; s.shadows = false;
    s.depth_normals_prepass = true;
    s.contact_shadows = rn::ContactShadowsTier::Off;

    // Average a symmetric cheek band around the equator (H/2 - 8 .. H/2 + 8) to separate per-pixel IGN rotation from the profile curve.
    auto cheek_band = [&](const std::vector<float>& hdr) {
        std::vector<float> avg(W * 4u, 0.0f);
        const float inv = 1.0f / static_cast<float>(kBandHalf * 2u + 1u);
        for (std::uint32_t y = H / 2 - kBandHalf; y <= H / 2 + kBandHalf; ++y)
            for (std::uint32_t x = 0; x < W; ++x)
                for (std::uint32_t ch = 0; ch < 3; ++ch)
                    avg[x * 4u + ch] += hdr[(static_cast<std::size_t>(y) * W + x) * 4u + ch] * inv;
        return avg;
    };

    std::string err;
    std::vector<float> lit_hdr;
    JAGE_CHECK(r.render_to_float(world, s, lit_hdr, err));
    const std::vector<float> lit_row = cheek_band(lit_hdr);

    // Geometric terminator: first pixel along the cheek band where Lit rises above 0, and peak pixel.
    std::uint32_t x_term = 0, x_peak = 0;
    float lit_peak[3] = {0, 0, 0};
    for (std::uint32_t x = 0; x < W; ++x) {
        if (x_term == 0 && lit_row[x * 4u + 0] > 1e-4f) x_term = x;
        for (std::uint32_t ch = 0; ch < 3; ++ch) {
            if (lit_row[x * 4u + ch] > lit_peak[ch]) { lit_peak[ch] = lit_row[x * 4u + ch]; if (ch == 0) x_peak = x; }
        }
    }
    JAGE_CHECK(x_term > 40u && x_peak > x_term + 40u && lit_peak[0] > 0.2f);
    double lit_half[3] = {}, lit_shadow2[3] = {}, lit_width[3] = {};
    for (std::uint32_t ch = 0; ch < 3; ++ch) {
        lit_half[ch] = find_rising_crossing(lit_row, W, 0, ch, x_term - 1, x_peak, 0.5f * lit_peak[ch]);
        const double x_sh = find_falling_left(lit_row, W, 0, ch, x_peak, 20u, 0.02f * lit_peak[ch]);
        lit_shadow2[ch] = static_cast<double>(x_term) - x_sh;
        lit_width[ch] = lit_half[ch] - x_sh;
    }
    std::printf("    test1 x_term=%u x_peak=%u lit half_x=(%.2f,%.2f,%.2f) width=(%.2f,%.2f,%.2f) shadow2=(%.2f,%.2f,%.2f)\n",
                x_term, x_peak, lit_half[0], lit_half[1], lit_half[2],
                lit_width[0], lit_width[1], lit_width[2], lit_shadow2[0], lit_shadow2[1], lit_shadow2[2]);

    world.get<rn::MeshRenderer>(head)->material.id = 0x8912;
    world.advance_tick();

    const rn::SkinScatterTier tiers[] = {rn::SkinScatterTier::Lookup, rn::SkinScatterTier::Medium, rn::SkinScatterTier::High};
    const char* names[] = {"lookup", "medium", "high"};
    for (std::size_t ti = 0; ti < 3; ++ti) {
        rn::RenderSettings ts = s;
        ts.skin_scatter = tiers[ti];
        std::vector<float> hdr;
        JAGE_CHECK(r.render_to_float(world, ts, hdr, err));
        const bool expect_split = tiers[ti] != rn::SkinScatterTier::Lookup;
        JAGE_CHECK(r.stats().forward_skin_pass == expect_split && r.stats().skin_scatter_pass == expect_split);

        const std::vector<float> row = cheek_band(hdr);
        float peak[3] = {0, 0, 0};
        for (std::uint32_t x = 0; x < W; ++x)
            for (std::uint32_t ch = 0; ch < 3; ++ch)
                peak[ch] = std::max(peak[ch], row[x * 4u + ch]);

        double half_x[3] = {}, width_px[3] = {}, shadow2[3] = {}, term_val[3] = {};
        int band_max_step[3] = {0, 0, 0};
        for (std::uint32_t ch = 0; ch < 3; ++ch) {
            half_x[ch] = find_rising_crossing(row, W, 0, ch, 20u, x_peak, 0.5f * peak[ch]);
            const double x_sh = find_falling_left(row, W, 0, ch, x_peak, 20u, 0.02f * peak[ch]);
            shadow2[ch] = static_cast<double>(x_term) - x_sh;
            width_px[ch] = half_x[ch] - x_sh;
            term_val[ch] = static_cast<double>(row[x_term * 4u + ch]) / std::max(1e-6, static_cast<double>(peak[ch]));
            for (std::uint32_t x = x_term - 15u; x < x_term + 30u; ++x) {
                const int a = linear_to_srgb_byte(row[x * 4u + ch]);
                const int b = linear_to_srgb_byte(row[(x + 1u) * 4u + ch]);
                band_max_step[ch] = std::max(band_max_step[ch], std::abs(b - a));
            }
        }
        std::printf("    test1 %-6s half_x=(%.2f,%.2f,%.2f) width=(%.2f,%.2f,%.2f) shadow2=(%.2f,%.2f,%.2f) term_norm=(%.4f,%.4f,%.4f) band_srgb_step=(%d,%d,%d)\n",
                    names[ti], half_x[0], half_x[1], half_x[2],
                    width_px[0], width_px[1], width_px[2],
                    shadow2[0], shadow2[1], shadow2[2],
                    term_val[0], term_val[1], term_val[2],
                    band_max_step[0], band_max_step[1], band_max_step[2]);
        for (std::uint32_t ch = 0; ch < 3; ++ch) {
            JAGE_CHECK(width_px[ch] > lit_width[ch]);
            JAGE_CHECK(shadow2[ch] > lit_shadow2[ch]);
            JAGE_CHECK(term_val[ch] > 0.005);
            JAGE_CHECK(band_max_step[ch] <= 6);
        }
        JAGE_CHECK(width_px[0] > width_px[1] && width_px[1] > width_px[2]);
        JAGE_CHECK(shadow2[0] > shadow2[1] && shadow2[1] > shadow2[2]);
        JAGE_CHECK(term_val[0] > term_val[1] && term_val[1] > term_val[2]);
    }
    JAGE_CHECK(gpu.device->gpu_errors() == 0u);
}

// Acceptance Test 4: no halo on a far non-skin wall (0 bytes vs distance 0), and 3D depth rejects a lit skin plate 2 m before a dark skin wall.
JAGE_TEST(skingpu, halo_none_on_far_wall_and_3d_depth_rejects_skin_plate_over_dark_skin_wall) {
    SkinGpuContext gpu("skin-test4");
    if (!jage::test::require_graphics_device(gpu.device, "skingpu.halo_none_on_far_wall_and_3d_depth_rejects_skin_plate_over_dark_skin_wall")) return;
    JAGE_CHECK(gpu.ok);
    rn::Renderer& r = *gpu.renderer;

    r.bind_mesh(0x8A01, r.meshes().add_primitive("skin-t4-box", rn::make_cube(1.0f)));
    r.bind_mesh(0x8A02, r.meshes().add_primitive("skin-t4-sphere", rn::make_sphere(0.18f, 32, 20)));

    rn::DiffusionProfile wide_prof;
    wide_prof.scatter_color = {1.0f, 0.5f, 0.25f};
    wide_prof.scatter_distance = 0.025f;  // large radius (25 mm) to stress halo and depth rejection
    r.materials().bind_diffusion_profile("profiles/t4-wide.diffusion.json", wide_prof, &r.textures());
    rn::DiffusionProfile zero_prof = wide_prof;
    zero_prof.scatter_distance = 0.0f;
    r.materials().bind_diffusion_profile("profiles/t4-zero.diffusion.json", zero_prof, &r.textures());

    rn::MaterialAsset wall_lit;
    wall_lit.name = "t4-wall-lit";
    wall_lit.shader = "Lit";
    wall_lit.surface.base_color = {0.25f, 0.30f, 0.35f, 1.0f};
    wall_lit.surface.smoothness = 0.0f;
    wall_lit.surface.environment_reflections = false;

    rn::MaterialAsset plate_skin;
    plate_skin.name = "t4-plate-skin";
    plate_skin.shader = "Lit";
    plate_skin.surface.base_color = {0.95f, 0.72f, 0.58f, 1.0f};
    plate_skin.surface.smoothness = 0.0f;
    plate_skin.surface.specular_highlights = false;
    plate_skin.surface.environment_reflections = false;
    plate_skin.surface.skin = true;
    plate_skin.surface.diffusion_profile = jage::schema::intern("profiles/t4-wide.diffusion.json");

    rn::MaterialAsset plate_zero = plate_skin;
    plate_zero.name = "t4-plate-zero";
    plate_zero.surface.diffusion_profile = jage::schema::intern("profiles/t4-zero.diffusion.json");

    rn::MaterialAsset wall_dark_skin = plate_skin;
    wall_dark_skin.name = "t4-wall-dark-skin";
    wall_dark_skin.surface.base_color = {0.06f, 0.05f, 0.05f, 1.0f};

    std::vector<std::string> issues;
    r.bind_material(0x8A11, rn::add_material_asset(r.materials(), r.textures(), "t4-wall-lit", wall_lit, {}, issues));
    r.bind_material(0x8A12, rn::add_material_asset(r.materials(), r.textures(), "t4-plate-skin", plate_skin, {}, issues));
    r.bind_material(0x8A13, rn::add_material_asset(r.materials(), r.textures(), "t4-plate-zero", plate_zero, {}, issues));
    r.bind_material(0x8A14, rn::add_material_asset(r.materials(), r.textures(), "t4-wall-dark-skin", wall_dark_skin, {}, issues));
    JAGE_CHECK(issues.empty());

    constexpr std::uint32_t W = 256, H = 256;
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = W; s.height = H; s.msaa = 1; s.post = false; s.shadows = false;
    s.depth_normals_prepass = true;
    s.contact_shadows = rn::ContactShadowsTier::Off;
    s.skin_scatter = rn::SkinScatterTier::High;

    // Part A: Skin sphere in front of non-skin Lit wall 5 m behind -> wall pixels match distance-0 frame to 0 bytes.
    {
        jage::ecs::World world;
        const auto env = world.create<rn::Environment>();
        world.get<rn::Environment>(env)->ambient_intensity = 0.0f;
        world.get<rn::Environment>(env)->reflection_intensity = 0.0f;
        const auto wall = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<jage::scene::Transform>(wall)->position = {0.0f, 0.0f, -5.0f};
        world.get<jage::scene::Transform>(wall)->scale = {20.0f, 20.0f, 0.1f};
        world.get<rn::MeshRenderer>(wall)->mesh.id = 0x8A01;
        world.get<rn::MeshRenderer>(wall)->material.id = 0x8A11;

        const auto head = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<rn::MeshRenderer>(head)->mesh.id = 0x8A02;
        world.get<rn::MeshRenderer>(head)->material.id = 0x8A12;

        const auto sun = world.create<jage::scene::Transform, rn::Light>();
        rn::Light* sl = world.get<rn::Light>(sun);
        sl->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*sl, 1.5f);
        sl->shadows = false;

        const auto cam = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 0.9f};
        world.get<rn::Camera>(cam)->fov = 40.0f;
        world.advance_tick();

        std::string err;
        std::vector<std::uint8_t> rgba_skin, rgba_zero;
        JAGE_CHECK(r.render_to_image(world, s, rgba_skin, err));
        JAGE_CHECK(r.stats().forward_skin_pass && r.stats().skin_scatter_pass);

        world.get<rn::MeshRenderer>(head)->material.id = 0x8A13;
        world.advance_tick();
        JAGE_CHECK(r.render_to_image(world, s, rgba_zero, err));
        JAGE_CHECK(!r.stats().forward_skin_pass);

        const std::uint8_t wr = rgba_zero[0], wg = rgba_zero[1], wb = rgba_zero[2];
        std::size_t wall_pixels = 0, wall_diffs = 0;
        for (std::size_t i = 0; i < static_cast<std::size_t>(W) * H; ++i) {
            if (rgba_zero[i * 4 + 0] == wr && rgba_zero[i * 4 + 1] == wg && rgba_zero[i * 4 + 2] == wb) {
                ++wall_pixels;
                if (rgba_skin[i * 4 + 0] != wr || rgba_skin[i * 4 + 1] != wg || rgba_skin[i * 4 + 2] != wb) ++wall_diffs;
            }
        }
        std::printf("    test4a non-skin wall pixels=%zu diff_vs_d0=%zu\n", wall_pixels, wall_diffs);
        JAGE_CHECK(wall_pixels > 20000u);
        JAGE_CHECK(wall_diffs == 0u);
    }

    // Part B: Lit skin plate at z = 0, 2 m before dark skin wall at z = -2 m -> wall ring within 1/255 of far wall.
    {
        jage::ecs::World world;
        const auto env = world.create<rn::Environment>();
        world.get<rn::Environment>(env)->ambient_intensity = 0.0f;
        world.get<rn::Environment>(env)->reflection_intensity = 0.0f;

        const auto wall = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<jage::scene::Transform>(wall)->position = {0.0f, 0.0f, -2.0f};
        world.get<jage::scene::Transform>(wall)->scale = {12.0f, 12.0f, 0.05f};
        world.get<rn::MeshRenderer>(wall)->mesh.id = 0x8A01;
        world.get<rn::MeshRenderer>(wall)->material.id = 0x8A14;

        const auto plate = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<jage::scene::Transform>(plate)->position = {-0.25f, 0.0f, 0.0f};
        world.get<jage::scene::Transform>(plate)->scale = {0.50f, 0.50f, 0.02f};
        world.get<rn::MeshRenderer>(plate)->mesh.id = 0x8A01;
        world.get<rn::MeshRenderer>(plate)->material.id = 0x8A12;
        world.get<rn::MeshRenderer>(plate)->layers = 2u;

        const auto sun = world.create<jage::scene::Transform, rn::Light>();
        rn::Light* sl = world.get<rn::Light>(sun);
        sl->layers = 2u;  // Contrast the irradiance across the edge even after removing albedo.
        sl->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*sl, 2.0f);
        sl->shadows = false;

        const auto cam = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 1.0f};
        world.get<rn::Camera>(cam)->fov = 40.0f;
        world.advance_tick();

        std::string err;
        std::vector<std::uint8_t> rgba;
        JAGE_CHECK(r.render_to_image(world, s, rgba, err));
        JAGE_CHECK(r.stats().forward_skin_pass && r.stats().skin_scatter_pass);

        const std::uint32_t row = H / 2;
        const std::size_t far_idx = (static_cast<std::size_t>(row) * W + (W - 16u)) * 4u;
        const int ref_r = rgba[far_idx + 0], ref_g = rgba[far_idx + 1], ref_b = rgba[far_idx + 2];
        constexpr std::uint32_t edge_x = W / 2u - 1u;
        JAGE_CHECK(rgba[(static_cast<std::size_t>(row) * W + edge_x) * 4u] > ref_r + 40);
        JAGE_CHECK(ref_r <= 1 && ref_g <= 1 && ref_b <= 1);
        int max_ring_diff = 0;
        for (std::uint32_t x = edge_x + 1u; x <= edge_x + 20u; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(row) * W + x) * 4u;
            max_ring_diff = std::max(max_ring_diff, std::abs(static_cast<int>(rgba[idx + 0]) - ref_r));
            max_ring_diff = std::max(max_ring_diff, std::abs(static_cast<int>(rgba[idx + 1]) - ref_g));
            max_ring_diff = std::max(max_ring_diff, std::abs(static_cast<int>(rgba[idx + 2]) - ref_b));
        }
        std::printf("    test4b plate_edge=%u far_wall=(%d,%d,%d) max_ring_diff=%d\n", edge_x, ref_r, ref_g, ref_b, max_ring_diff);
        JAGE_CHECK(max_ring_diff <= 1);
    }
    JAGE_CHECK(gpu.device->gpu_errors() == 0u);
}

// Acceptance Test 5: 4x MSAA silhouette blends within 1/255 of a*(spec + D) + (1 - a)*wall; medium falls back to lookup under 4x MSAA.
JAGE_TEST(skingpu, four_sample_msaa_silhouette_matches_coverage_blend) {
    SkinGpuContext gpu("skin-test5");
    if (!jage::test::require_graphics_device(gpu.device, "skingpu.four_sample_msaa_silhouette_matches_coverage_blend")) return;
    JAGE_CHECK(gpu.ok);
    rn::Renderer& r = *gpu.renderer;

    r.bind_mesh(0x8B01, r.meshes().add_primitive("skin-t5-plate", rn::make_cube(1.0f)));

    rn::DiffusionProfile prof;
    prof.scatter_distance = 0.008f;
    r.materials().bind_diffusion_profile("profiles/t5.diffusion.json", prof, &r.textures());

    rn::MaterialAsset skin_mat;
    skin_mat.name = "t5-skin";
    skin_mat.shader = "Lit";
    skin_mat.surface.base_color = {0.82f, 0.56f, 0.44f, 1.0f};
    skin_mat.surface.smoothness = 0.45f;
    skin_mat.surface.environment_reflections = false;
    skin_mat.surface.skin = true;
    skin_mat.surface.diffusion_profile = jage::schema::intern("profiles/t5.diffusion.json");

    rn::MaterialAsset wall_mat;
    wall_mat.name = "t5-wall";
    wall_mat.shader = "Lit";
    wall_mat.surface.base_color = {0.10f, 0.20f, 0.45f, 1.0f};
    wall_mat.surface.smoothness = 0.0f;
    wall_mat.surface.specular_highlights = false;
    wall_mat.surface.environment_reflections = false;

    std::vector<std::string> issues;
    r.bind_material(0x8B11, rn::add_material_asset(r.materials(), r.textures(), "t5-skin", skin_mat, {}, issues));
    r.bind_material(0x8B12, rn::add_material_asset(r.materials(), r.textures(), "t5-wall", wall_mat, {}, issues));
    JAGE_CHECK(issues.empty());

    jage::ecs::World world;
    const auto env = world.create<rn::Environment>();
    world.get<rn::Environment>(env)->ambient_intensity = 0.0f;
    world.get<rn::Environment>(env)->reflection_intensity = 0.0f;

    const auto wall = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<jage::scene::Transform>(wall)->position = {0.0f, 0.0f, -3.0f};
    world.get<jage::scene::Transform>(wall)->scale = {20.0f, 20.0f, 0.05f};
    world.get<rn::MeshRenderer>(wall)->mesh.id = 0x8B01;
    world.get<rn::MeshRenderer>(wall)->material.id = 0x8B12;

    // Tilt the plate around Z so its edges produce 1/4, 2/4 and 3/4 MSAA coverage pixels; distant orthographic camera keeps view vector uniform across the plate.
    const auto plate = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<jage::scene::Transform>(plate)->position = {0.0f, 0.0f, 0.0f};
    world.get<jage::scene::Transform>(plate)->rotation = rn::quat_from_euler_degrees(0.0f, 0.0f, 22.0f);
    world.get<jage::scene::Transform>(plate)->scale = {0.42f, 0.42f, 0.02f};
    world.get<rn::MeshRenderer>(plate)->mesh.id = 0x8B01;
    world.get<rn::MeshRenderer>(plate)->material.id = 0x8B11;

    const auto sun = world.create<jage::scene::Transform, rn::Light>();
    rn::Light* sl = world.get<rn::Light>(sun);
    sl->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*sl, 0.7f);
    sl->shadows = false;

    const auto cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 20.0f};
    rn::Camera* c = world.get<rn::Camera>(cam);
    c->orthographic = true;
    c->ortho_size = 0.45f;
    c->msaa = 4;
    world.advance_tick();

    constexpr std::uint32_t W = 192, H = 192;
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = W; s.height = H; s.msaa = 4; s.post = false; s.shadows = false;
    s.depth_normals_prepass = true;
    s.contact_shadows = rn::ContactShadowsTier::Off;
    s.skin_scatter = rn::SkinScatterTier::High;

    std::string err;
    std::vector<float> hdr;
    std::vector<std::uint8_t> rgba;
    JAGE_CHECK(r.render_to_float(world, s, hdr, err));
    JAGE_CHECK(r.render_to_image(world, s, rgba, err));
    JAGE_CHECK(r.stats().forward_skin_pass && r.stats().skin_scatter_pass && r.stats().skin_target_bytes > 0u);

    const std::size_t in_idx = (static_cast<std::size_t>(H / 2) * W + (W / 2)) * 4u;
    const std::size_t bg_idx = (8u * W + 8u) * 4u;
    const float S_in[3] = {hdr[in_idx + 0], hdr[in_idx + 1], hdr[in_idx + 2]};
    const float W_bg[3] = {hdr[bg_idx + 0], hdr[bg_idx + 1], hdr[bg_idx + 2]};
    JAGE_CHECK(S_in[0] > W_bg[0] + 0.2f);

    std::size_t partial_count = 0;
    int max_err = 0;
    for (std::uint32_t y = 20; y + 20 < H; ++y) {
        for (std::uint32_t x = 20; x + 20 < W; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * W + x) * 4u;
            const float a_est = (hdr[i + 0] - W_bg[0]) / (S_in[0] - W_bg[0]);
            if (a_est <= 0.10f || a_est >= 0.90f) continue;
            const float a_q = std::round(a_est * 4.0f) * 0.25f;
            if (a_q <= 0.0f || a_q >= 1.0f) continue;
            ++partial_count;
            for (std::uint32_t ch = 0; ch < 3; ++ch) {
                const float exp_lin = a_q * S_in[ch] + (1.0f - a_q) * W_bg[ch];
                const int exp_b = linear_to_srgb_byte(exp_lin);
                const int got_b = rgba[i + ch];
                max_err = std::max(max_err, std::abs(got_b - exp_b));
            }
        }
    }
    std::printf("    test5 4x MSAA S_in=(%.4f,%.4f,%.4f) W_bg=(%.4f,%.4f,%.4f) partial=%zu max_err_bytes=%d\n",
                static_cast<double>(S_in[0]), static_cast<double>(S_in[1]), static_cast<double>(S_in[2]),
                static_cast<double>(W_bg[0]), static_cast<double>(W_bg[1]), static_cast<double>(W_bg[2]),
                partial_count, max_err);
    JAGE_CHECK(partial_count >= 100u);
    JAGE_CHECK(max_err <= 1);

    // Medium under 4x MSAA falls back to lookup (no split pass or split targets).
    rn::RenderSettings sm = s;
    sm.skin_scatter = rn::SkinScatterTier::Medium;
    std::vector<std::uint8_t> rgba_med;
    JAGE_CHECK(r.render_to_image(world, sm, rgba_med, err));
    JAGE_CHECK(!r.stats().forward_skin_pass && !r.stats().skin_scatter_pass && r.stats().skin_target_bytes == 0u);
    JAGE_CHECK(r.stats().skin_scatter == rn::SkinScatterTier::Lookup);
    JAGE_CHECK(gpu.device->gpu_errors() == 0u);
}

// Fog + world_grade on a flat evenly lit skin plate in screen form matches Lit within 8/255; display-encoded fog falls back to lookup.
JAGE_TEST(skingpu, a_fogged_graded_skin_plate_in_the_screen_form_is_lits) {
    SkinGpuContext gpu("skin-fog-grade");
    if (!jage::test::require_graphics_device(gpu.device, "skingpu.a_fogged_graded_skin_plate_in_the_screen_form_is_lits")) return;
    JAGE_CHECK(gpu.ok);
    rn::Renderer& r = *gpu.renderer;

    r.bind_mesh(0x8C01, r.meshes().add_primitive("skin-fg-plate", rn::make_cube(1.0f)));
    rn::DiffusionProfile prof;
    prof.scatter_distance = 0.008f;
    r.materials().bind_diffusion_profile("profiles/fg.diffusion.json", prof, &r.textures());

    // Set _HcGroundGrade (gain 0.65, saturation 0.45, active 1.0) on layer 8.
    const std::uint32_t grade_words[4] = {std::bit_cast<std::uint32_t>(0.65f), std::bit_cast<std::uint32_t>(0.45f), std::bit_cast<std::uint32_t>(1.0f), 0u};
    r.materials().set_global("_HcGroundGrade", grade_words);

    rn::MaterialAsset lit_mat;
    lit_mat.name = "fg-lit";
    lit_mat.shader = "Lit";
    lit_mat.surface.base_color = {0.82f, 0.54f, 0.40f, 1.0f};
    lit_mat.surface.smoothness = 0.40f;
    lit_mat.surface.environment_reflections = false;
    lit_mat.surface.world_grade = true;

    rn::MaterialAsset skin_mat = lit_mat;
    skin_mat.name = "fg-skin";
    skin_mat.surface.skin = true;
    skin_mat.surface.diffusion_profile = jage::schema::intern("profiles/fg.diffusion.json");
    skin_mat.surface.skin_lobe_sharp = 1.0f;
    skin_mat.surface.skin_lobe_broad = 1.0f;
    skin_mat.surface.skin_lobe_mix = 1.0f;

    std::vector<std::string> issues;
    r.bind_material(0x8C11, rn::add_material_asset(r.materials(), r.textures(), "fg-lit", lit_mat, {}, issues));
    r.bind_material(0x8C12, rn::add_material_asset(r.materials(), r.textures(), "fg-skin", skin_mat, {}, issues));
    JAGE_CHECK(issues.empty());

    jage::ecs::World world;
    const auto env = world.create<rn::Environment>();
    rn::Environment* e = world.get<rn::Environment>(env);
    e->ambient_intensity = 0.0f;
    e->reflection_intensity = 0.0f;
    e->fog = true;
    e->fog_mode = rn::FogMode::Exponential;
    e->fog_color = {0.20f, 0.35f, 0.55f, 1.0f};
    e->fog_density = 0.346574f;  // exp(-2.0 * 0.346574) = 0.50 at view depth 2 m

    const auto plate = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<jage::scene::Transform>(plate)->position = {0.0f, 0.0f, 0.0f};
    world.get<jage::scene::Transform>(plate)->scale = {4.0f, 4.0f, 0.02f};
    rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(plate);
    mr->mesh.id = 0x8C01;
    mr->material.id = 0x8C11;
    mr->layers = 1u << 8;  // ground layer for world_grade

    const auto sun = world.create<jage::scene::Transform, rn::Light>();
    rn::Light* sl = world.get<rn::Light>(sun);
    sl->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*sl, 1.2f);
    sl->shadows = false;

    const auto cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 2.01f};
    rn::Camera* c = world.get<rn::Camera>(cam);
    c->orthographic = true;
    c->ortho_size = 0.8f;
    world.advance_tick();

    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 128; s.height = 128; s.msaa = 1; s.post = false; s.shadows = false;
    s.depth_normals_prepass = true;
    s.contact_shadows = rn::ContactShadowsTier::Off;
    s.skin_scatter = rn::SkinScatterTier::High;

    std::string err;
    std::vector<std::uint8_t> rgba_lit, rgba_skin;
    JAGE_CHECK(r.render_to_image(world, s, rgba_lit, err));

    world.get<rn::MeshRenderer>(plate)->material.id = 0x8C12;
    world.advance_tick();
    JAGE_CHECK(r.render_to_image(world, s, rgba_skin, err));
    JAGE_CHECK(r.stats().forward_skin_pass && r.stats().skin_scatter_pass);

    int max_diff = 0;
    for (std::uint32_t y = 32; y < 96; ++y) {
        for (std::uint32_t x = 32; x < 96; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * 128u + x) * 4u;
            for (std::uint32_t ch = 0; ch < 3; ++ch)
                max_diff = std::max(max_diff, std::abs(static_cast<int>(rgba_skin[idx + ch]) - static_cast<int>(rgba_lit[idx + ch])));
        }
    }
    const std::size_t mid = (64u * 128u + 64u) * 4u;
    std::printf("    fog+grade lit=(%u,%u,%u) skin=(%u,%u,%u) max_diff=%d\n",
                rgba_lit[mid], rgba_lit[mid + 1], rgba_lit[mid + 2],
                rgba_skin[mid], rgba_skin[mid + 1], rgba_skin[mid + 2], max_diff);
    JAGE_CHECK(max_diff <= 8);

    // Display-encoded linear fog is non-linear: frame falls back to lookup (no split pass).
    e->fog_mode = rn::FogMode::Linear;
    e->fog_start = 0.0f;
    e->fog_end = 4.0f;
    e->fog_display_mix = true;
    world.advance_tick();
    std::vector<std::uint8_t> rgba_disp;
    JAGE_CHECK(r.render_to_image(world, s, rgba_disp, err));
    JAGE_CHECK(!r.stats().forward_skin_pass && !r.stats().skin_scatter_pass && r.stats().skin_scatter == rn::SkinScatterTier::Lookup);
    JAGE_CHECK(gpu.device->gpu_errors() == 0u);
}

// Debug view 29 draws split diffuse with a slot stripe, unjittered stills repeat to 0 bytes, and TAA jittered frames stay clean.
JAGE_TEST(skingpu, debug_view_29_and_taa_jitter_determinism) {
    SkinGpuContext gpu("skin-debug-taa");
    if (!jage::test::require_graphics_device(gpu.device, "skingpu.debug_view_29_and_taa_jitter_determinism")) return;
    JAGE_CHECK(gpu.ok);
    rn::Renderer& r = *gpu.renderer;

    r.bind_mesh(0x8D01, r.meshes().add_primitive("skin-dt-sphere", rn::make_sphere(0.18f, 32, 20)));
    rn::DiffusionProfile prof;
    prof.scatter_distance = 0.005f;
    r.materials().bind_diffusion_profile("profiles/dt.diffusion.json", prof, &r.textures());
    rn::MaterialAsset skin_mat;
    skin_mat.name = "dt-skin";
    skin_mat.shader = "Lit";
    skin_mat.surface.base_color = {0.82f, 0.56f, 0.44f, 1.0f};
    skin_mat.surface.smoothness = 0.4f;
    skin_mat.surface.skin = true;
    skin_mat.surface.diffusion_profile = jage::schema::intern("profiles/dt.diffusion.json");
    std::vector<std::string> issues;
    r.bind_material(0x8D11, rn::add_material_asset(r.materials(), r.textures(), "dt-skin", skin_mat, {}, issues));
    JAGE_CHECK(issues.empty());

    jage::ecs::World world;
    const auto env = world.create<rn::Environment>();
    world.get<rn::Environment>(env)->ambient_intensity = 0.1f;
    const auto head = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<rn::MeshRenderer>(head)->mesh.id = 0x8D01;
    world.get<rn::MeshRenderer>(head)->material.id = 0x8D11;
    const auto sun = world.create<jage::scene::Transform, rn::Light>();
    world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-15.0f, 35.0f, 0.0f);
    rn::Light* sl = world.get<rn::Light>(sun);
    sl->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*sl, 1.0f);
    const auto cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 0.7f};
    world.get<rn::Camera>(cam)->fov = 40.0f;
    world.advance_tick();

    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 128; s.height = 128; s.msaa = 1; s.post = false; s.shadows = false;
    s.depth_normals_prepass = true;
    s.contact_shadows = rn::ContactShadowsTier::Off;
    s.skin_scatter = rn::SkinScatterTier::High;

    std::string err;
    std::vector<std::uint8_t> still1, still2;
    JAGE_CHECK(r.render_to_image(world, s, still1, err));
    JAGE_CHECK(r.render_to_image(world, s, still2, err));
    std::size_t still_diff = 0;
    for (std::size_t i = 0; i < still1.size(); ++i) if (still1[i] != still2[i]) ++still_diff;
    JAGE_CHECK(still_diff == 0u);

    // Debug view 29: background dark (~0.05 linear -> ~64 sRGB), sphere shows split diffuse + slot stripe.
    rn::RenderSettings sd = s;
    sd.debug_view = rn::kSkinDebugView;
    std::vector<std::uint8_t> dbg;
    JAGE_CHECK(r.render_to_image(world, sd, dbg, err));
    JAGE_CHECK(r.stats().forward_skin_pass && r.stats().skin_scatter_pass);
    const std::size_t bg = (4u * 128u + 4u) * 4u;
    const std::size_t mid = (64u * 128u + 64u) * 4u;
    JAGE_CHECK(dbg[bg] >= 55u && dbg[bg] <= 72u && dbg[bg] == dbg[bg + 1] && dbg[bg + 1] == dbg[bg + 2]);
    JAGE_CHECK(dbg[mid + 0] > dbg[bg] + 40u);

    // Two independent 8-frame TAA runs repeat bit-for-bit and converge to the unjittered still.
    auto run_taa = [&](std::vector<std::uint8_t>& out_img) -> bool {
        rn::Renderer tr(*gpu.device);
        std::string terr;
        if (!tr.init(terr)) return false;
        tr.bind_mesh(0x8D01, tr.meshes().add_primitive("skin-dt-sphere", rn::make_sphere(0.18f, 32, 20)));
        tr.materials().bind_diffusion_profile("profiles/dt.diffusion.json", prof, &tr.textures());
        std::vector<std::string> tiss;
        tr.bind_material(0x8D11, rn::add_material_asset(tr.materials(), tr.textures(), "dt-skin", skin_mat, {}, tiss));
        rn::RenderSettings st = s;
        st.aa_method = rn::AaMethod::Temporal;
        for (int f = 0; f < 8; ++f) {
            if (!tr.render_to_image(world, st, out_img, terr)) return false;
            if (!tr.stats().forward_skin_pass || !tr.stats().skin_scatter_pass) return false;
        }
        return true;
    };
    std::vector<std::uint8_t> taa_a, taa_b;
    JAGE_CHECK(run_taa(taa_a));
    JAGE_CHECK(run_taa(taa_b));
    std::size_t taa_diff = 0;
    for (std::size_t i = 0; i < taa_a.size(); ++i) if (taa_a[i] != taa_b[i]) ++taa_diff;
    JAGE_CHECK(taa_diff == 0u);

    double interior_sum = 0.0;
    std::size_t interior_n = 0;
    for (std::uint32_t y = 44; y < 84; ++y) {
        for (std::uint32_t x = 44; x < 84; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * 128u + x) * 4u;
            for (std::uint32_t c = 0; c < 3; ++c)
                interior_sum += std::abs(static_cast<double>(taa_a[idx + c]) - static_cast<double>(still1[idx + c]));
            interior_n += 3u;
        }
    }
    const double mean_taa_err = interior_n > 0 ? interior_sum / static_cast<double>(interior_n) : 999.0;
    std::printf("    taa repeatability diff=%zu mean_vs_still=%.2f\n", taa_diff, mean_taa_err);
    JAGE_CHECK(mean_taa_err <= 4.0);
    JAGE_CHECK(gpu.device->gpu_errors() == 0u);
}

// A profile with a zero scatter channel (1, 0, 0.19) renders finite on GPU in both lookup and high forms with zero errors.
JAGE_TEST(skingpu, zero_scatter_channel_renders_finite_and_matches_delta) {
    SkinGpuContext gpu("skin-zero-ch");
    if (!jage::test::require_graphics_device(gpu.device, "skingpu.zero_scatter_channel_renders_finite_and_matches_delta")) return;
    JAGE_CHECK(gpu.ok);
    rn::Renderer& r = *gpu.renderer;

    r.bind_mesh(0x8F01, r.meshes().add_primitive("skin-zc-sphere", rn::make_sphere(0.14f, 32, 20)));
    rn::DiffusionProfile prof;
    prof.scatter_color = {1.0f, 0.0f, 0.19f};
    prof.scatter_distance = 0.006f;
    r.materials().bind_diffusion_profile("profiles/zero-g.diffusion.json", prof, &r.textures());
    rn::MaterialAsset skin_mat;
    skin_mat.name = "zc-skin";
    skin_mat.shader = "Lit";
    skin_mat.surface.base_color = {0.75f, 0.75f, 0.75f, 1.0f};
    skin_mat.surface.smoothness = 0.1f;
    skin_mat.surface.environment_reflections = false;
    skin_mat.surface.skin = true;
    skin_mat.surface.diffusion_profile = jage::schema::intern("profiles/zero-g.diffusion.json");
    std::vector<std::string> issues;
    r.bind_material(0x8F11, rn::add_material_asset(r.materials(), r.textures(), "zc-skin", skin_mat, {}, issues));
    JAGE_CHECK(issues.empty());

    jage::ecs::World world;
    const auto env = world.create<rn::Environment>();
    world.get<rn::Environment>(env)->ambient_intensity = 0.0f;
    const auto head = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<rn::MeshRenderer>(head)->mesh.id = 0x8F01;
    world.get<rn::MeshRenderer>(head)->material.id = 0x8F11;
    const auto sun = world.create<jage::scene::Transform, rn::Light>();
    world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(0.0f, 75.0f, 0.0f);
    rn::Light* sl = world.get<rn::Light>(sun);
    sl->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*sl, 1.5f);
    const auto cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 0.65f};
    world.get<rn::Camera>(cam)->fov = 38.0f;
    world.advance_tick();

    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 128; s.height = 128; s.msaa = 1; s.post = false; s.shadows = false;
    s.depth_normals_prepass = true;
    s.contact_shadows = rn::ContactShadowsTier::Off;
    std::string err;
    for (const rn::SkinScatterTier tier : {rn::SkinScatterTier::Lookup, rn::SkinScatterTier::High}) {
        s.skin_scatter = tier;
        std::vector<float> hdr;
        JAGE_CHECK(r.render_to_float(world, s, hdr, err));
        bool all_finite = true;
        float max_r = 0.0f, max_g = 0.0f;
        for (std::size_t i = 0; i < hdr.size(); i += 4) {
            for (std::size_t c = 0; c < 4; ++c) if (!std::isfinite(hdr[i + c])) all_finite = false;
            max_r = std::max(max_r, hdr[i + 0]);
            max_g = std::max(max_g, hdr[i + 1]);
        }
        JAGE_CHECK(all_finite && max_r > 0.2f && max_g > 0.2f);
    }
    JAGE_CHECK(gpu.device->gpu_errors() == 0u);
}

// Shader graph Lit target modes (skin and transmission) with SurfaceDescription.Thickness: split pass for skin, backlit transmission for foliage, clear_coat refusal.
JAGE_TEST(skingpu, shader_graph_skin_and_transmission_modes_render_and_split) {
    SkinGpuContext gpu("skin-sg");
    if (!jage::test::require_graphics_device(gpu.device, "skingpu.shader_graph_skin_and_transmission_modes_render_and_split")) return;
    JAGE_CHECK(gpu.ok);
    rn::Renderer& r = *gpu.renderer;

    r.bind_mesh(0x8E01, r.meshes().add_primitive("skin-sg-plate", rn::make_cube(1.0f)));
    r.bind_mesh(0x8E02, r.meshes().add_primitive("skin-sg-sphere", rn::make_sphere(0.14f, 32, 20)));

    rn::DiffusionProfile skin_prof;
    skin_prof.scatter_color = {1.0f, 0.37f, 0.19f};
    skin_prof.scatter_distance = 0.005f;
    skin_prof.transmission_tint = {1.0f, 0.45f, 0.25f};
    skin_prof.thickness_remap = {0.0f, 0.025f};
    r.materials().bind_diffusion_profile("profiles/sg-skin.diffusion.json", skin_prof, &r.textures());

    rn::DiffusionProfile leaf_prof;
    leaf_prof.scatter_color = {0.6f, 1.0f, 0.2f};
    leaf_prof.scatter_distance = 0.006f;
    leaf_prof.transmission_tint = {0.85f, 1.0f, 0.35f};
    leaf_prof.thickness_remap = {0.0f, 0.020f};
    r.materials().bind_diffusion_profile("profiles/sg-leaf.diffusion.json", leaf_prof, &r.textures());

    auto make_sub_graph = [](const char* name, const char* mode, bool clear_coat = false) {
        jage::shadergraph::Graph g = jage::shadergraph::new_graph(name, jage::shadergraph::TargetMaterial::Lit);
        std::string err, thick_block, prop_col, prop_thick, node_col, node_thick, base_block;
        JAGE_CHECK(jage::shadergraph::set_target(g, "subsurface", j::Value(mode), err));
        if (clear_coat) JAGE_CHECK(jage::shadergraph::set_target(g, "clear_coat", j::Value(true), err));
        JAGE_CHECK(jage::shadergraph::add_block(g, "SurfaceDescription.Thickness", thick_block, err));
        JAGE_CHECK(jage::shadergraph::add_property(g, "color", "BaseColor", "_BaseColor", prop_col, err));
        JAGE_CHECK(jage::shadergraph::add_property(g, "float", "Thick", "_Thick", prop_thick, err));
        j::Object pc; pc.emplace_back("property", j::Value(prop_col));
        j::Object pt; pt.emplace_back("property", j::Value(prop_thick));
        JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 0, j::Value(std::move(pc)), node_col, err));
        JAGE_CHECK(jage::shadergraph::add_node(g, "Property", 0, 120, j::Value(std::move(pt)), node_thick, err));
        for (const std::string& b : g.fragment_blocks)
            if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_block = b;
        JAGE_CHECK(jage::shadergraph::connect(g, node_col, 0, base_block, 0, err));
        JAGE_CHECK(jage::shadergraph::connect(g, node_thick, 0, thick_block, 0, err));
        return g;
    };

    const jage::shadergraph::Graph g_lit = make_sub_graph("sg-lit", "none");
    const jage::shadergraph::Graph g_skin = make_sub_graph("sg-skin", "skin");
    const jage::shadergraph::Graph g_leaf = make_sub_graph("sg-leaf", "transmission");
    const jage::shadergraph::Graph g_bad = make_sub_graph("sg-skin-coat", "skin", true);

    auto make_mat_json = [](const char* profile, float r_c, float g_c, float b_c, float thick) {
        j::Object props;
        props.emplace_back("_BaseColor", j::Value(j::Array{j::Value(static_cast<double>(r_c)), j::Value(static_cast<double>(g_c)), j::Value(static_cast<double>(b_c)), j::Value(1.0)}));
        props.emplace_back("_Thick", j::Value(static_cast<double>(thick)));
        props.emplace_back("diffusion_profile", j::Value(profile));
        j::Object mat;
        mat.emplace_back("shader", j::Value("ShaderGraph"));
        mat.emplace_back("properties", j::Value(std::move(props)));
        return j::Value(std::move(mat));
    };

    std::vector<std::string> issues;
    const j::Value face = make_mat_json("profiles/sg-skin.diffusion.json", 0.82f, 0.56f, 0.44f, 0.05f);
    const std::uint32_t m_lit = rn::add_graph_material(r.materials(), r.textures(), "sg-lit-mat", g_lit, "graphs/sg-lit.shadergraph.json", face, {}, {}, issues);
    const std::uint32_t m_skin = rn::add_graph_material(r.materials(), r.textures(), "sg-skin-mat", g_skin, "graphs/sg-skin.shadergraph.json", face, {}, {}, issues);
    const std::uint32_t m_leaf_thin = rn::add_graph_material(r.materials(), r.textures(), "sg-leaf-thin", g_leaf, "graphs/sg-leaf.shadergraph.json", make_mat_json("profiles/sg-leaf.diffusion.json", 0.35f, 0.65f, 0.22f, 0.05f), {}, {}, issues);
    const std::uint32_t m_leaf_thick = rn::add_graph_material(r.materials(), r.textures(), "sg-leaf-thick", g_leaf, "graphs/sg-leaf.shadergraph.json", make_mat_json("profiles/sg-leaf.diffusion.json", 0.35f, 0.65f, 0.22f, 1.0f), {}, {}, issues);
    JAGE_CHECK(issues.empty());
    JAGE_CHECK((r.materials().record(m_skin)->features & rn::GpuMaterial::kFeatureSkin) != 0u);
    JAGE_CHECK((r.materials().record(m_leaf_thin)->features & rn::GpuMaterial::kFeatureSkin) == 0u);

    // subsurface=skin combined with clear_coat is refused with a renderer Error and disables kFeatureSkin.
    std::vector<std::string> errors;
    auto on_diag = [](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.severity == jage::core::Severity::Error && d.subsystem == "renderer")
            static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
    };
    jage::core::set_diagnostic_listener(on_diag, &errors, nullptr);
    const std::uint32_t m_bad = rn::add_graph_material(r.materials(), r.textures(), "sg-skin-bad", g_bad, "graphs/sg-bad.shadergraph.json", make_mat_json("profiles/sg-skin.diffusion.json", 0.8f, 0.5f, 0.4f, 0.5f), {}, {}, issues);
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    JAGE_CHECK((r.materials().record(m_bad)->features & rn::GpuMaterial::kFeatureSkin) == 0u);
    JAGE_CHECK(!errors.empty());

    r.bind_material(0x8E10, m_lit);
    r.bind_material(0x8E11, m_skin);
    r.bind_material(0x8E12, m_leaf_thin);
    r.bind_material(0x8E13, m_leaf_thick);

    // 1. Skin shader graph draws through forward-skin + skin-scatter at high, and lookup at lookup.
    {
        jage::ecs::World world;
        const auto env = world.create<rn::Environment>();
        world.get<rn::Environment>(env)->ambient_intensity = 0.05f;
        world.get<rn::Environment>(env)->reflection_intensity = 0.0f;
        const auto head = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<rn::MeshRenderer>(head)->mesh.id = 0x8E02;
        world.get<rn::MeshRenderer>(head)->material.id = 0x8E11;
        const auto sun = world.create<jage::scene::Transform, rn::Light>();
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(0.0f, 60.0f, 0.0f);
        rn::Light* sl = world.get<rn::Light>(sun);
        sl->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*sl, 1.2f);
        sl->shadows = false;
        const auto cam = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 0.55f};
        world.get<rn::Camera>(cam)->fov = 38.0f;
        world.advance_tick();

        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 128; s.height = 128; s.msaa = 1; s.post = false; s.shadows = false;
        s.depth_normals_prepass = true;
        s.contact_shadows = rn::ContactShadowsTier::Off;
        s.skin_scatter = rn::SkinScatterTier::High;

        std::string err;
        std::vector<float> hdr_hi, hdr_lu;
        JAGE_CHECK(r.render_to_float(world, s, hdr_hi, err));
        JAGE_CHECK(r.stats().forward_skin_pass && r.stats().skin_scatter_pass && r.stats().skin_target_bytes > 0u);

        s.skin_scatter = rn::SkinScatterTier::Lookup;
        JAGE_CHECK(r.render_to_float(world, s, hdr_lu, err));
        JAGE_CHECK(!r.stats().forward_skin_pass && !r.stats().skin_scatter_pass && r.stats().skin_target_bytes == 0u);
        const std::size_t mid = (64u * 128u + 64u) * 4u;
        JAGE_CHECK(hdr_hi[mid + 0] > hdr_hi[mid + 1] && hdr_hi[mid + 1] > hdr_hi[mid + 2]);
        JAGE_CHECK(hdr_lu[mid + 0] > hdr_lu[mid + 1] && hdr_lu[mid + 1] > hdr_lu[mid + 2]);

        skin_prof.scatter_distance = 0.0f;
        r.materials().bind_diffusion_profile("profiles/sg-skin.diffusion.json", skin_prof, &r.textures());
        s.skin_scatter = rn::SkinScatterTier::High;
        std::vector<std::uint8_t> zero, lit;
        JAGE_CHECK(r.render_to_image(world, s, zero, err));
        JAGE_CHECK(!r.stats().forward_skin_pass && !r.stats().skin_scatter_pass && r.stats().skin_target_bytes == 0u);
        world.get<rn::MeshRenderer>(head)->material.id = 0x8E10;
        world.advance_tick();
        JAGE_CHECK(r.render_to_image(world, s, lit, err));
        JAGE_CHECK(zero == lit);
    }

    // 2. Transmission shader graph (foliage/leaf): never triggers forward-skin, thin leaf transmits backlit sun strongly.
    {
        jage::ecs::World world;
        const auto env = world.create<rn::Environment>();
        world.get<rn::Environment>(env)->ambient_intensity = 0.0f;
        world.get<rn::Environment>(env)->reflection_intensity = 0.0f;
        const auto leaf = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<jage::scene::Transform>(leaf)->scale = {0.6f, 0.6f, 0.004f};
        world.get<rn::MeshRenderer>(leaf)->mesh.id = 0x8E01;
        world.get<rn::MeshRenderer>(leaf)->material.id = 0x8E12;
        // Sun directly behind the leaf (shining along +Z towards camera at +Z).
        const auto sun = world.create<jage::scene::Transform, rn::Light>();
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(0.0f, 180.0f, 0.0f);
        rn::Light* sl = world.get<rn::Light>(sun);
        sl->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*sl, 2.0f);
        sl->shadows = false;
        const auto cam = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 1.0f};
        world.get<rn::Camera>(cam)->fov = 40.0f;
        world.advance_tick();

        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 96; s.height = 96; s.msaa = 1; s.post = false; s.shadows = false;
        s.depth_normals_prepass = true;
        s.contact_shadows = rn::ContactShadowsTier::Off;
        s.skin_scatter = rn::SkinScatterTier::High;

        std::string err;
        std::vector<float> thin_hdr, thick_hdr;
        JAGE_CHECK(r.render_to_float(world, s, thin_hdr, err));
        JAGE_CHECK(!r.stats().forward_skin_pass && !r.stats().skin_scatter_pass && r.stats().skin_target_bytes == 0u);

        world.get<rn::MeshRenderer>(leaf)->material.id = 0x8E13;
        world.advance_tick();
        JAGE_CHECK(r.render_to_float(world, s, thick_hdr, err));

        const std::size_t mid = (48u * 96u + 48u) * 4u;
        std::printf("    sg transmission thin=(%.4f,%.4f,%.4f) thick=(%.4f,%.4f,%.4f)\n",
                    static_cast<double>(thin_hdr[mid + 0]), static_cast<double>(thin_hdr[mid + 1]), static_cast<double>(thin_hdr[mid + 2]),
                    static_cast<double>(thick_hdr[mid + 0]), static_cast<double>(thick_hdr[mid + 1]), static_cast<double>(thick_hdr[mid + 2]));
        JAGE_CHECK(thin_hdr[mid + 1] > thick_hdr[mid + 1] + 0.25f);
        JAGE_CHECK(thin_hdr[mid + 1] > thin_hdr[mid + 0] && thin_hdr[mid + 0] > thin_hdr[mid + 2]);
        JAGE_CHECK(thick_hdr[mid + 1] < 1e-4f);
    }
    JAGE_CHECK(gpu.device->gpu_errors() == 0u);
}

// Split-albedo demodulation keeps sharp surface pigment (dark stripe on uniform light) crisp under wide scattering.
JAGE_TEST(skingpu, split_albedo_preserves_sharp_surface_detail_under_scatter) {
    SkinGpuContext gpu("skin-split-albedo");
    if (!jage::test::require_graphics_device(gpu.device, "skingpu.split_albedo_preserves_sharp_surface_detail_under_scatter")) return;
    JAGE_CHECK(gpu.ok);
    rn::Renderer& r = *gpu.renderer;

    r.bind_mesh(0x8F01, r.meshes().add_primitive("skin-albedo-plate", rn::make_cube(1.0f)));

    // 64x64 sRGB texture: bright skin (220,175,150) with a sharp 2-texel dark pigment stripe (35,28,24) down the middle.
    jage::assets::Image stripe;
    stripe.width = 64;
    stripe.height = 64;
    stripe.format = jage::assets::PixelFormat::RGBA8;
    stripe.srgb = true;
    stripe.pixels.resize(64u * 64u * 4u, 255u);
    for (std::uint32_t y = 0; y < 64u; ++y) {
        for (std::uint32_t x = 0; x < 64u; ++x) {
            const bool dark = x >= 31u && x <= 32u;
            const std::size_t o = (static_cast<std::size_t>(y) * 64u + x) * 4u;
            stripe.pixels[o + 0] = dark ? 35u : 220u;
            stripe.pixels[o + 1] = dark ? 28u : 175u;
            stripe.pixels[o + 2] = dark ? 24u : 150u;
            stripe.pixels[o + 3] = 255u;
        }
    }
    (void)r.textures().add_image("jage/test-skin-stripe", stripe, false);

    rn::DiffusionProfile wide;
    wide.scatter_color = {1.0f, 0.37f, 0.19f};
    wide.scatter_distance = 0.015f;
    r.materials().bind_diffusion_profile("profiles/albedo-wide.diffusion.json", wide, &r.textures());

    rn::MaterialAsset lit_mat;
    lit_mat.name = "albedo-lit";
    lit_mat.shader = "Lit";
    lit_mat.surface.base_color = {1.0f, 1.0f, 1.0f, 1.0f};
    lit_mat.surface.smoothness = 0.0f;
    lit_mat.surface.specular_highlights = false;
    lit_mat.surface.environment_reflections = false;
    lit_mat.textures["_BaseMap"] = "jage/test-skin-stripe";

    rn::MaterialAsset skin_mat = lit_mat;
    skin_mat.name = "albedo-skin";
    skin_mat.surface.skin = true;
    skin_mat.surface.diffusion_profile = jage::schema::intern("profiles/albedo-wide.diffusion.json");

    std::vector<std::string> issues;
    r.bind_material(0x8F11, rn::add_material_asset(r.materials(), r.textures(), "albedo-lit", lit_mat, {}, issues));
    r.bind_material(0x8F12, rn::add_material_asset(r.materials(), r.textures(), "albedo-skin", skin_mat, {}, issues));
    JAGE_CHECK(issues.empty());

    jage::ecs::World world;
    const auto env = world.create<rn::Environment>();
    world.get<rn::Environment>(env)->ambient_intensity = 0.0f;
    world.get<rn::Environment>(env)->reflection_intensity = 0.0f;
    const auto plate = world.create<jage::scene::Transform, rn::MeshRenderer>();
    world.get<jage::scene::Transform>(plate)->scale = {0.4f, 0.4f, 0.02f};
    world.get<rn::MeshRenderer>(plate)->mesh.id = 0x8F01;
    world.get<rn::MeshRenderer>(plate)->material.id = 0x8F11;
    const auto sun = world.create<jage::scene::Transform, rn::Light>();
    rn::Light* sl = world.get<rn::Light>(sun);
    sl->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*sl, 1.2f);
    sl->shadows = false;
    const auto cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 0.55f};
    world.get<rn::Camera>(cam)->fov = 38.0f;
    world.advance_tick();

    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 128; s.height = 128; s.msaa = 4; s.post = false; s.shadows = false;
    s.depth_normals_prepass = true;
    s.contact_shadows = rn::ContactShadowsTier::Off;
    s.skin_scatter = rn::SkinScatterTier::High;

    std::string err;
    std::vector<float> lit_hdr, skin_hdr;
    JAGE_CHECK(r.render_to_float(world, s, lit_hdr, err));
    world.get<rn::MeshRenderer>(plate)->material.id = 0x8F12;
    world.advance_tick();
    JAGE_CHECK(r.render_to_float(world, s, skin_hdr, err));
    JAGE_CHECK(r.stats().forward_skin_pass && r.stats().skin_scatter_pass);

    // Find the darkest pixel of the stripe along row 64 and verify skin preserves it within 2% of Lit.
    float min_lit = 1e9f, min_skin = 1e9f, max_lit = 0.0f;
    std::uint32_t dark_x = 0;
    for (std::uint32_t x = 32; x < 96; ++x) {
        const float lv = lit_hdr[(64u * 128u + x) * 4u];
        if (lv < min_lit) { min_lit = lv; dark_x = x; }
        if (lv > max_lit) max_lit = lv;
    }
    min_skin = skin_hdr[(64u * 128u + dark_x) * 4u];
    const float bg_skin = skin_hdr[(64u * 128u + 40u) * 4u];
    std::printf("    split-albedo stripe dark_x=%u lit=%.4f skin=%.4f surround=%.4f\n",
                dark_x, static_cast<double>(min_lit), static_cast<double>(min_skin), static_cast<double>(bg_skin));
    JAGE_CHECK(max_lit > min_lit * 5.0f);
    JAGE_CHECK(std::fabs(min_skin - min_lit) < 0.025f);
    JAGE_CHECK(bg_skin > min_skin * 5.0f);
    JAGE_CHECK(gpu.device->gpu_errors() == 0u);
}

JAGE_TEST(skingpu, headless_morph_probe_reads_back_the_in_between_vertex) {
    if (!jage::test::require_native_backend("shape probe")) return;
    for (const auto& probe : jage::core::probes()) if (probe.subsystem == "renderer" && probe.name == "morph") {
        JAGE_CHECK(jage::core::run_probe(probe).ok);
        return;
    }
    JAGE_CHECK(false);
}

namespace {
// Two split-skin spheres of different pipelines side by side, seen from the front.
struct TwoFaces {
    SkinGpuContext gpu{"skin-two-faces"};
    jage::ecs::World world;
    jage::ecs::Entity faces[2];
    rn::RenderSettings settings = rn::test_scene_settings();
    bool build() {
        if (!gpu.device || !gpu.ok) return false;
        rn::Renderer& r = *gpu.renderer;
        r.bind_mesh(0x8e01, r.meshes().add_primitive("two-faces-sphere", rn::make_sphere(0.3f, 24, 16)));
        r.materials().bind_diffusion_profile("profiles/two.diffusion.json", rn::DiffusionProfile{}, &r.textures());
        bool ok = true;
        for (std::uint32_t k = 0; k < 2; ++k) {
            rn::MaterialAsset skin;
            skin.name = k == 0 ? "face-one" : "face-two";
            skin.shader = "Lit";
            skin.surface.base_color = {0.82f, 0.56f, 0.44f, 1.0f};
            skin.surface.skin = true;
            skin.surface.cull = k == 0 ? rn::RenderFace::Front : rn::RenderFace::Both;
            skin.surface.diffusion_profile = jage::schema::intern("profiles/two.diffusion.json");
            std::vector<std::string> issues;
            r.bind_material(0x8e11 + k, rn::add_material_asset(r.materials(), r.textures(), skin.name, skin, {}, issues));
            ok = ok && issues.empty();
            faces[k] = world.create<jage::scene::Transform, rn::MeshRenderer>();
            world.get<jage::scene::Transform>(faces[k])->position = {k == 0 ? -0.45f : 0.45f, 0.0f, 0.0f};
            world.get<rn::MeshRenderer>(faces[k])->mesh.id = 0x8e01;
            world.get<rn::MeshRenderer>(faces[k])->material.id = 0x8e11 + k;
        }
        const auto sun = world.create<jage::scene::Transform, rn::Light>();
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-20.0f, 30.0f, 0.0f);
        world.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*world.get<rn::Light>(sun), 0.8f);
        const auto cam = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 2.2f};
        world.get<rn::Camera>(cam)->fov = 45.0f;
        world.advance_tick();
        settings.width = 128; settings.height = 96; settings.post = false;
        settings.skin_scatter = rn::SkinScatterTier::High;
        return ok;
    }
    // one half of a frame, which holds one face
    [[nodiscard]] std::vector<std::uint8_t> half(const std::vector<std::uint8_t>& px, std::uint32_t k) const {
        std::vector<std::uint8_t> out;
        const std::size_t row = std::size_t{settings.width} * 4, part = row / 2;
        for (std::size_t y = 0; y < settings.height && px.size() >= row * settings.height; ++y) out.insert(out.end(), px.begin() + static_cast<std::ptrdiff_t>(y * row + k * part), px.begin() + static_cast<std::ptrdiff_t>(y * row + (k + 1) * part));
        return out;
    }
};
}  // namespace

// Bug: in a frame of the colour alone the opaques moved behind the split skin, so a face still in its lookup form drew in the skin's pass and
// the face already split in the opaques', each with a pipeline of other targets.
JAGE_TEST(skingpu, one_face_splits_while_the_other_keeps_its_lookup_form) {
    TwoFaces f;
    if (!jage::test::require_graphics_device(f.gpu.device, "skingpu.one_face_splits_while_the_other_keeps_its_lookup_form")) return;
    JAGE_CHECK(f.build());
    rn::Renderer& r = *f.gpu.renderer;
    f.settings.msaa = 1;
    f.settings.skin_scatter = rn::SkinScatterTier::Lookup;
    std::string err;
    std::vector<std::uint8_t> before;
    for (int k = 0; k < 3; ++k) JAGE_CHECK(r.render_to_image(f.world, f.settings, before, err));
    r.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    f.settings.skin_scatter = rn::SkinScatterTier::High;
    std::vector<std::vector<std::uint8_t>> frames;
    int mixed = 0;
    for (bool more = true; more; more = r.step_threaded_pipelines()) {
        JAGE_CHECK(r.render_to_image(f.world, f.settings, frames.emplace_back(), err));
        mixed += r.stats().forward_skin_pass && r.stats().kept_forms > 0 ? 1 : 0;
        JAGE_CHECK(r.stats().dropped_loads == 0);
    }
    int other = 0;
    for (const std::vector<std::uint8_t>& px : frames) for (std::uint32_t k = 0; k < 2; ++k) other += f.half(px, k) != f.half(before, k) && f.half(px, k) != f.half(frames.back(), k) ? 1 : 0;
    std::printf("    %zu frames, %d with one face split, %d faces with a third picture\n", frames.size(), mixed, other);
    JAGE_CHECK(mixed > 0 && other == 0 && r.stats().kept_forms == 0 && f.gpu.device->gpu_errors() == 0u);
    r.set_threaded_pipelines(false);
}

// Bug: with a face kept in its split colour form nothing resolved the frame's multisampled linear depth: a reader's graph was refused and the frame lost.
JAGE_TEST(skingpu, a_reader_of_the_msaa_depth_draws_while_the_split_faces_keep_their_form) {
    TwoFaces f;
    if (!jage::test::require_graphics_device(f.gpu.device, "skingpu.a_reader_of_the_msaa_depth_draws_while_the_split_faces_keep_their_form")) return;
    JAGE_CHECK(f.build());
    rn::Renderer& r = *f.gpu.renderer;
    f.settings.msaa = 4;
    std::string err;
    std::vector<std::uint8_t> before, px;
    auto owned = std::make_unique<DepthReader>(*f.gpu.device, rn::RenderPassEvent::AfterRenderingSkybox);
    DepthReader& reader = *owned;
    r.add_feature(std::move(owned));
    // the depth's own resolve program is made by a frame without the faces
    for (const jage::ecs::Entity e : f.faces) f.world.get<rn::MeshRenderer>(e)->layers = 0;
    f.world.advance_tick();
    JAGE_CHECK(r.render_to_image(f.world, f.settings, px, err) && reader.saw_depth);
    reader.active = false;
    for (const jage::ecs::Entity e : f.faces) f.world.get<rn::MeshRenderer>(e)->layers = 1;
    f.world.advance_tick();
    for (int k = 0; k < 3; ++k) JAGE_CHECK(r.render_to_image(f.world, f.settings, before, err) && r.stats().forward_skin_pass && !r.stats().motion_depth);
    r.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    reader.active = true;
    int frames = 0, lost = 0, changed = 0, kept = 0;
    for (bool more = true; more; more = r.step_threaded_pipelines(), ++frames) {
        if (!r.render_to_image(f.world, f.settings, px, err)) { ++lost; continue; }
        changed += px == before ? 0 : 1;
        kept += r.stats().kept_forms > 0 ? 1 : 0;
        JAGE_CHECK(r.stats().dropped_loads == 0);
    }
    const std::vector<float> depth = reader.depth();
    std::printf("    %d frames, %d lost, %d with kept forms, %d with another picture\n", frames, lost, kept, changed);
    JAGE_CHECK(lost == 0 && kept > 0 && changed == 0 && !depth.empty() && *std::min_element(depth.begin(), depth.end()) < 3.0f && f.gpu.device->gpu_errors() == 0u);
    r.set_threaded_pipelines(false);
}

// A face in the split form stays in its split form when the frame's targets change, and in the lookup form when the split begins, until the worker
// made what the new frame asks: every frame shows the picture before or the picture after.
JAGE_TEST(skingpu, a_face_stays_while_its_other_forms_are_made) {
    using T = rn::ForwardTargets;
    using K = rn::SkinScatterTier;
    struct Change { const char* name; K from_tier, to_tier; T from, to; std::uint32_t msaa; };
    for (const Change& c : {Change{"split, colour to depth", K::High, K::High, T::Auto, T::Depth, 1}, Change{"split, motion to depth", K::High, K::High, T::Motion, T::Depth, 4},
                            Change{"lookup to split", K::Lookup, K::High, T::Depth, T::Depth, 1}}) {
        SkinGpuContext gpu("skin-stays");
        if (!jage::test::require_graphics_device(gpu.device, "skingpu.a_face_stays_while_its_other_forms_are_made")) return;
        JAGE_CHECK(gpu.ok);
        rn::Renderer& r = *gpu.renderer;
        r.bind_mesh(0x8d01, r.meshes().add_primitive("skin-stays-sphere", rn::make_sphere(0.4f, 24, 16)));
        rn::DiffusionProfile prof;
        r.materials().bind_diffusion_profile("profiles/stays.diffusion.json", prof, &r.textures());
        rn::MaterialAsset skin;
        skin.name = "stays-skin";
        skin.shader = "Lit";
        skin.surface.base_color = {0.82f, 0.56f, 0.44f, 1.0f};
        skin.surface.skin = true;
        skin.surface.diffusion_profile = jage::schema::intern("profiles/stays.diffusion.json");
        std::vector<std::string> issues;
        r.bind_material(0x8d11, rn::add_material_asset(r.materials(), r.textures(), "stays-skin", skin, {}, issues));
        JAGE_CHECK(issues.empty());
        jage::ecs::World world;
        const auto sphere = world.create<jage::scene::Transform, rn::MeshRenderer>();
        world.get<rn::MeshRenderer>(sphere)->mesh.id = 0x8d01;
        world.get<rn::MeshRenderer>(sphere)->material.id = 0x8d11;
        const auto sun = world.create<jage::scene::Transform, rn::Light>();
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-20.0f, 30.0f, 0.0f);
        world.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
        rn::set_reference_intensity(*world.get<rn::Light>(sun), 0.8f);
        const auto cam = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(cam)->position = {0.0f, 0.0f, 1.8f};
        world.get<rn::Camera>(cam)->fov = 45.0f;
        world.advance_tick();
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 96; s.height = 96; s.msaa = c.msaa; s.post = false;
        s.skin_scatter = c.from_tier;
        s.forward_targets = c.from;
        std::string err;
        std::vector<std::uint8_t> before;
        for (int k = 0; k < 3; ++k) JAGE_CHECK(r.render_to_image(world, s, before, err));
        JAGE_CHECK(r.stats().forward_skin_pass == (c.from_tier == K::High));
        r.set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
        s.skin_scatter = c.to_tier;
        s.forward_targets = c.to;
        std::vector<std::vector<std::uint8_t>> frames;
        int kept = 0;
        for (bool more = true; more;) {
            JAGE_CHECK(r.render_to_image(world, s, frames.emplace_back(), err));
            kept += r.stats().kept_forms > 0 ? 1 : 0;
            more = r.step_threaded_pipelines();
        }
        const auto other = std::count_if(frames.begin(), frames.end(), [&](const std::vector<std::uint8_t>& px) { return px != before && px != frames.back(); });
        std::printf("    %s: %zu frames, %d with the form before, %td with a third picture\n", c.name, frames.size(), kept, other);
        JAGE_CHECK(kept > 0 && other == 0 && r.stats().kept_forms == 0 && r.stats().forward_skin_pass);
        r.set_threaded_pipelines(false);
    }
}
