#include "jage/core/command_part.hpp"
// source: burley2015-notes, w3c2026, own, manual 15 "Skin shading"
#include "jage/renderer/skin.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/renderer.hpp"
#include "shader_internal.hpp"

using DiffusionProfile = jage::renderer::DiffusionProfile;
JAGE_STRUCT_IMPL(DiffusionProfile, 1) {
    using T = DiffusionProfile;
    b.field("scatter_color", &T::scatter_color).doc("per-channel subsurface scattering tint (linear RGB, 0 to 1)");
    b.field("scatter_distance", &T::scatter_distance).range(0.0, 0.1).doc("subsurface scattering distance in metres (0 to 0.1; 0 matches Lit)");
    b.field("transmission_tint", &T::transmission_tint).doc("backlit transmission tint (linear RGB, non-negative)");
    b.field("thickness_remap", &T::thickness_remap).doc("minimum and maximum thickness in metres mapped from thickness map [0, 1]");
}

namespace jage::renderer {

bool parse_skin_scatter_tier(std::string_view name, SkinScatterTier& out) noexcept {
    if (name == "lookup") { out = SkinScatterTier::Lookup; return true; }
    if (name == "medium") { out = SkinScatterTier::Medium; return true; }
    if (name == "high") { out = SkinScatterTier::High; return true; }
    return false;
}

std::string_view skin_scatter_tier_name(SkinScatterTier tier) noexcept {
    switch (tier) {
        case SkinScatterTier::Lookup: return "lookup";
        case SkinScatterTier::Medium: return "medium";
        case SkinScatterTier::High: return "high";
    }
    return "lookup";
}

std::uint32_t skin_scatter_taps(SkinScatterTier tier) noexcept {
    switch (tier) {
        case SkinScatterTier::Medium: return 8u;
        case SkinScatterTier::High: return 16u;
        case SkinScatterTier::Lookup: break;
    }
    return 0u;
}

void link_skin_types() noexcept {}

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 2.0 * kPi;
constexpr double kGoldenAngle = 2.39996322972865332223;
constexpr std::string_view kLookupTextureKey = "$jage-skin-lookup";

bool read_vec(const core::json::Value* v, std::size_t n, float* out, std::string_view name, std::string& error) {
    if (v == nullptr) return true;
    if (v->type() != core::json::Type::Array || v->as_array().size() != n) {
        error = std::string(name) + ": expected an array of " + std::to_string(n) + " numbers";
        return false;
    }
    const auto& arr = v->as_array();
    for (std::size_t i = 0; i < n; ++i) {
        if (!arr[i].is_number()) { error = std::string(name) + ": expected a finite number"; return false; }
        const double d = arr[i].as_double();
        if (!std::isfinite(d)) { error = std::string(name) + ": non-finite value"; return false; }
        out[i] = static_cast<float>(d);
    }
    return true;
}

std::uint8_t linear_to_srgb_u8(double linear) noexcept {
    const double c = std::clamp(linear, 0.0, 1.0);
    const double s = c <= 0.0031308 ? 12.92 * c : 1.055 * core::detmath::pow(c, 1.0 / 2.4) - 0.055;
    const double q = std::floor(std::clamp(s, 0.0, 1.0) * 255.0 + 0.5);
    return static_cast<std::uint8_t>(std::clamp(q, 0.0, 255.0));
}

bool parse_csv_floats(std::string_view text, std::size_t expected, float* out) {
    std::size_t pos = 0;
    for (std::size_t i = 0; i < expected; ++i) {
        const std::size_t comma = text.find(',', pos);
        if (i + 1 < expected && comma == std::string_view::npos) return false;
        if (i + 1 == expected && comma != std::string_view::npos) return false;
        const std::string_view part = comma == std::string_view::npos ? text.substr(pos) : text.substr(pos, comma - pos);
        double d = 0;
        if (!core::json::read_number(part, d) || !std::isfinite(d)) return false;
        out[i] = static_cast<float>(d);
        pos = comma + 1;
    }
    return true;
}

std::uint32_t f2u(float v) noexcept { return std::bit_cast<std::uint32_t>(v); }
float u2f(std::uint32_t v) noexcept { return std::bit_cast<float>(v); }

}  // namespace

bool DiffusionProfile::validate(std::string& error) const {
    auto finite3 = [](const schema::Vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
    if (!finite3(scatter_color)) { error = "scatter_color must be finite"; return false; }
    if (scatter_color.x < 0.0f || scatter_color.x > 1.0f || scatter_color.y < 0.0f || scatter_color.y > 1.0f || scatter_color.z < 0.0f || scatter_color.z > 1.0f) {
        error = "scatter_color components must lie in [0, 1]";
        return false;
    }
    if (!std::isfinite(scatter_distance) || scatter_distance < 0.0f || scatter_distance > kMaxScatterDistance) {
        error = "scatter_distance must lie in [0, 0.1] metres";
        return false;
    }
    if (!finite3(transmission_tint)) { error = "transmission_tint must be finite"; return false; }
    if (transmission_tint.x < 0.0f || transmission_tint.y < 0.0f || transmission_tint.z < 0.0f) {
        error = "transmission_tint components must be non-negative";
        return false;
    }
    if (!std::isfinite(thickness_remap.x) || !std::isfinite(thickness_remap.y)) {
        error = "thickness_remap must be finite";
        return false;
    }
    if (thickness_remap.x < 0.0f || thickness_remap.y < thickness_remap.x) {
        error = "thickness_remap must satisfy 0 <= min <= max";
        return false;
    }
    return true;
}

core::json::Value DiffusionProfile::to_json() const {
    using core::json::Array;
    using core::json::Object;
    using core::json::Value;
    Object o;
    o.emplace_back("format", Value("jage-diffusion-profile"));
    o.emplace_back("version", Value(std::int64_t{1}));
    o.emplace_back("scatter_color", Value(Array{Value(static_cast<double>(scatter_color.x)), Value(static_cast<double>(scatter_color.y)), Value(static_cast<double>(scatter_color.z))}));
    o.emplace_back("scatter_distance", Value(static_cast<double>(scatter_distance)));
    o.emplace_back("transmission_tint", Value(Array{Value(static_cast<double>(transmission_tint.x)), Value(static_cast<double>(transmission_tint.y)), Value(static_cast<double>(transmission_tint.z))}));
    o.emplace_back("thickness_remap", Value(Array{Value(static_cast<double>(thickness_remap.x)), Value(static_cast<double>(thickness_remap.y))}));
    return Value(std::move(o));
}

bool DiffusionProfile::from_json(const core::json::Value& v, std::string& error) {
    if (v.type() != core::json::Type::Object) { error = "diffusion profile must be a JSON object"; return false; }
    const core::json::Value* fmt = v.find("format");
    if (fmt == nullptr || fmt->type() != core::json::Type::String || fmt->as_string() != "jage-diffusion-profile") {
        error = "not a jage-diffusion-profile";
        return false;
    }
    if (core::newer_format(v, "jage-diffusion-profile", error)) return false;
    if (const core::json::Value* ver = v.find("version")) {
        if (!ver->is_number() || ver->as_int() != 1) { error = "unsupported diffusion profile version (expected 1)"; return false; }
    }
    DiffusionProfile out;
    float sc[3] = {out.scatter_color.x, out.scatter_color.y, out.scatter_color.z};
    if (!read_vec(v.find("scatter_color"), 3, sc, "scatter_color", error)) return false;
    out.scatter_color = {sc[0], sc[1], sc[2]};

    if (const core::json::Value* sd = v.find("scatter_distance")) {
        if (!sd->is_number() || !std::isfinite(sd->as_double())) { error = "scatter_distance: expected a finite number"; return false; }
        out.scatter_distance = static_cast<float>(sd->as_double());
    }

    float tt[3] = {out.transmission_tint.x, out.transmission_tint.y, out.transmission_tint.z};
    if (!read_vec(v.find("transmission_tint"), 3, tt, "transmission_tint", error)) return false;
    out.transmission_tint = {tt[0], tt[1], tt[2]};

    float tr[2] = {out.thickness_remap.x, out.thickness_remap.y};
    if (!read_vec(v.find("thickness_remap"), 2, tr, "thickness_remap", error)) return false;
    out.thickness_remap = {tr[0], tr[1]};

    if (!out.validate(error)) return false;
    *this = out;
    return true;
}

std::string DiffusionProfile::to_canonical_json() const { return core::json::write(to_json()); }

std::array<float, 3> DiffusionProfile::effective_d() const noexcept {
    return {scatter_color.x * scatter_distance, scatter_color.y * scatter_distance, scatter_color.z * scatter_distance};
}

bool DiffusionProfile::is_zero_distance() const noexcept {
    const auto d = effective_d();
    return scatter_distance <= 0.0f || (d[0] <= 0.0f && d[1] <= 0.0f && d[2] <= 0.0f);
}

double burley_profile(double r, double d) noexcept {
    if (!(d > 0.0) || !(r > 0.0) || !std::isfinite(r) || !std::isfinite(d)) return 0.0;
    const double e1 = core::detmath::exp(-r / d);
    const double e3 = core::detmath::exp(-r / (3.0 * d));
    return (e1 + e3) / (8.0 * kPi * d * r);
}

double burley_cdf(double r, double d) noexcept {
    if (!(r > 0.0) || !std::isfinite(r)) return 0.0;
    if (!(d > 0.0) || !std::isfinite(d)) return 1.0;
    const double e1 = core::detmath::exp(-r / d);
    const double e3 = core::detmath::exp(-r / (3.0 * d));
    return std::clamp(1.0 - 0.25 * e1 - 0.75 * e3, 0.0, 1.0);
}

double burley_inverse_cdf(double u, double d) noexcept {
    if (!(d > 0.0) || !(u > 0.0) || !std::isfinite(u) || !std::isfinite(d)) return 0.0;
    const double clamped = std::min(u, 1.0 - 1e-12);
    const double rhs = 4.0 * (1.0 - clamped);
    const double half_rhs = 2.0 * (1.0 - clamped);
    const double g = half_rhs + std::sqrt(1.0 + half_rhs * half_rhs);
    const double a = core::detmath::cbrt(g);
    double t = a - 1.0 / a;
    // One Newton polish on t^3 + 3t - 4(1-u) = 0 for full double precision across platforms.
    const double f = t * t * t + 3.0 * t - rhs;
    const double fp = 3.0 * t * t + 3.0;
    t = std::clamp(t - f / fp, 1e-15, 1.0);
    const double r = -3.0 * d * core::detmath::log(t);
    return r > 0.0 ? r : 0.0;
}

std::array<float, 3> burley_transmittance(float thickness_m, const DiffusionProfile& profile) noexcept {
    std::array<float, 3> out{0.0f, 0.0f, 0.0f};
    const auto d = profile.effective_d();
    const double t_max = static_cast<double>(profile.thickness_remap.y);
    const double t = static_cast<double>(thickness_m);
    if (!(t_max > 0.0) || t >= t_max) return out;
    const double clamped_t = std::max(0.0, t);
    for (std::size_t c = 0; c < 3; ++c) {
        const double dc = static_cast<double>(d[c]);
        if (!(dc > 0.0)) continue;
        const double raw_t = 0.25 * core::detmath::exp(-clamped_t / dc) + 0.75 * core::detmath::exp(-clamped_t / (3.0 * dc));
        const double raw_max = 0.25 * core::detmath::exp(-t_max / dc) + 0.75 * core::detmath::exp(-t_max / (3.0 * dc));
        const double denom = 1.0 - raw_max;
        if (!(denom > 1e-12)) continue;
        out[c] = static_cast<float>(std::clamp((raw_t - raw_max) / denom, 0.0, 1.0));
    }
    return out;
}

SkinTapTable build_skin_tap_table(const DiffusionProfile& profile, std::uint32_t tap_count) noexcept {
    SkinTapTable out;
    const std::uint32_t n = std::min(tap_count, SkinTapTable::kMaxTaps);
    out.count = n;
    const auto d = profile.effective_d();
    out.d[0] = d[0]; out.d[1] = d[1]; out.d[2] = d[2];
    const double d_max = static_cast<double>(std::max({d[0], d[1], d[2]}));
    out.d_max = static_cast<float>(d_max);
    if (n == 0 || !(d_max > 0.0)) {
        out.delta_mask = 0x7u;
        return out;
    }

    // Tap 0 integrates the analytical Burley centre disk [0, r_core] at r=0; taps 1..n-1 cover [u_core, 0.97] on the golden angle.
    const double u_core = 1.0 / static_cast<double>(n + 1u);
    const double u_max = 0.97;
    const double r_core = burley_inverse_cdf(u_core, d_max);
    out.taps[0].radius = 0.0f;
    out.taps[0].angle = 0.0f;
    std::array<double, 3> core_w{0.0, 0.0, 0.0};
    for (std::size_t c = 0; c < 3; ++c) {
        const double dc = static_cast<double>(d[c]);
        if (dc > 0.0) core_w[c] = burley_cdf(r_core, dc);
    }

    std::array<std::array<double, 3>, SkinTapTable::kMaxTaps> raw{};
    std::array<double, 3> outer_sums{0.0, 0.0, 0.0};
    const std::uint32_t outer_n = n > 1u ? (n - 1u) : 0u;
    for (std::uint32_t k = 1u; k < n; ++k) {
        const double frac = (static_cast<double>(k - 1u) + 0.5) / static_cast<double>(outer_n);
        const double u = u_core + (u_max - u_core) * frac;
        const double rk = burley_inverse_cdf(u, d_max);
        const double ang = core::detmath::fmod(static_cast<double>(k - 1u) * kGoldenAngle, kTwoPi);
        out.taps[k].radius = static_cast<float>(rk);
        out.taps[k].angle = static_cast<float>(ang);
        const double max_num = core::detmath::exp(-rk / d_max) + core::detmath::exp(-rk / (3.0 * d_max));
        for (std::size_t c = 0; c < 3; ++c) {
            const double dc = static_cast<double>(d[c]);
            if (!(dc > 0.0) || !(max_num > 0.0)) continue;
            const double c_num = core::detmath::exp(-rk / dc) + core::detmath::exp(-rk / (3.0 * dc));
            const double w = (d_max / dc) * (c_num / max_num);
            if (std::isfinite(w) && w > 0.0) {
                raw[k][c] = w;
                outer_sums[c] += w;
            }
        }
    }

    for (std::size_t c = 0; c < 3; ++c) {
        if (!(d[c] > 0.0f) || !(core_w[c] + outer_sums[c] > 0.0) || !std::isfinite(core_w[c])) {
            out.delta_mask |= (1u << c);
            continue;
        }
        const double tail_mass = std::clamp(1.0 - core_w[c], 0.0, 1.0);
        const bool have_outer = outer_sums[c] > 0.0 && tail_mass > 0.0;
        out.taps[0].weight[c] = static_cast<float>(have_outer ? core_w[c] : 1.0);
        float float_sum = out.taps[0].weight[c];
        for (std::uint32_t k = 1u; k < n; ++k) {
            const float w = have_outer ? static_cast<float>(tail_mass * (raw[k][c] / outer_sums[c])) : 0.0f;
            out.taps[k].weight[c] = w;
            float_sum += w;
        }
        if (!(float_sum > 0.0f) || !std::isfinite(float_sum)) {
            out.delta_mask |= (1u << c);
            for (std::uint32_t k = 0; k < n; ++k) out.taps[k].weight[c] = 0.0f;
        }
    }
    return out;
}

std::array<float, 3> evaluate_skin_tap_weight(const SkinTapTable& table, std::uint32_t tap_index, float dist_3d) noexcept {
    std::array<float, 3> out{0.0f, 0.0f, 0.0f};
    if (tap_index >= table.count) return out;
    const SkinTap& tap = table.taps[tap_index];
    const double rk = static_cast<double>(tap.radius);
    if (rk <= 0.0) {
        for (std::size_t c = 0; c < 3; ++c) if ((table.delta_mask & (1u << c)) == 0u) out[c] = tap.weight[c];
        return out;
    }
    const double r3d = std::max(static_cast<double>(dist_3d), rk);
    if (!std::isfinite(r3d)) return out;
    for (std::size_t c = 0; c < 3; ++c) {
        if ((table.delta_mask & (1u << c)) != 0u) continue;
        const double dc = static_cast<double>(table.d[c]);
        if (!(dc > 0.0)) continue;
        const double num = core::detmath::exp(-r3d / dc) + core::detmath::exp(-r3d / (3.0 * dc));
        const double den = core::detmath::exp(-rk / dc) + core::detmath::exp(-rk / (3.0 * dc));
        if (!(den > 0.0)) continue;
        const double ratio = (num / den) * (rk / r3d);
        out[c] = static_cast<float>(static_cast<double>(tap.weight[c]) * std::clamp(ratio, 0.0, 1.0));
    }
    return out;
}

void integrate_skin_lookup_band(const DiffusionProfile& profile, std::span<std::uint8_t> rgba8_out) noexcept {
    constexpr std::size_t kBytes = std::size_t{kSkinLookupWidth} * kSkinLookupBandHeight * 4;
    if (rgba8_out.size() < kBytes) return;
    const auto d = profile.effective_d();
    constexpr std::uint32_t kSamples = 64;

    auto compute_row = [&](std::size_t begin, std::size_t end) {
        for (std::size_t y = begin; y < end; ++y) {
            const double v_norm = static_cast<double>(y) / static_cast<double>(kSkinLookupBandHeight - 1);
            const double curvature = static_cast<double>(kSkinMaxCurvature) * v_norm * v_norm;
            const double radius = curvature > 1e-9 ? 1.0 / curvature : 0.0;
            for (std::uint32_t x = 0; x < kSkinLookupWidth; ++x) {
                const double u_norm = static_cast<double>(x) / static_cast<double>(kSkinLookupWidth - 1);
                const double cos_t = 2.0 * u_norm - 1.0;
                const double sin_t = std::sqrt(std::max(0.0, 1.0 - cos_t * cos_t));
                const double lambert = std::max(0.0, cos_t);
                const std::size_t dst = (y * kSkinLookupWidth + x) * 4;
                for (std::size_t c = 0; c < 3; ++c) {
                    const double dc = static_cast<double>(d[c]);
                    double value = lambert;
                    if (dc > 0.0 && radius > 0.0) {
                        const double p_max = burley_cdf(2.0 * radius, dc);
                        if (p_max > 1e-12) {
                            double sum = 0.0;
                            for (std::uint32_t s = 0; s < kSamples; ++s) {
                                const double us = ((static_cast<double>(s) + 0.5) / static_cast<double>(kSamples)) * p_max;
                                const double r = burley_inverse_cdf(us, dc);
                                const double sin_half = std::min(1.0, r / (2.0 * radius));
                                const double alpha = 2.0 * core::detmath::asin(sin_half);
                                double sa = 0.0, ca = 1.0;
                                core::detmath::sincos(alpha, sa, ca);
                                const double a = cos_t * ca;
                                const double b = sin_t * sa;
                                double contrib = 0.0;
                                if (a - b >= 0.0) {
                                    contrib = a;
                                } else if (a + b > 0.0 && b > 1e-15) {
                                    const double c0 = std::clamp(-a / b, -1.0, 1.0);
                                    const double phi0 = core::detmath::acos(c0);
                                    contrib = (a * phi0 + b * std::sqrt(std::max(0.0, 1.0 - c0 * c0))) / kPi;
                                }
                                sum += contrib;
                            }
                            value = std::clamp(sum / static_cast<double>(kSamples), 0.0, 1.0);
                        }
                    }
                    rgba8_out[dst + c] = linear_to_srgb_u8(value);
                }
                rgba8_out[dst + 3] = 255u;
            }
        }
    };

    if (jobs::started()) {
        jobs::Counter done;
        jobs::ParallelForDesc pf;
        pf.name = "skin-lookup";
        pf.subsystem = "renderer";
        pf.count = kSkinLookupBandHeight;
        pf.batch = 4;
        pf.signal = &done;
        pf.fn = compute_row;
        jobs::parallel_for(std::move(pf));
        jobs::wait(done);
    } else {
        compute_row(0, kSkinLookupBandHeight);
    }
}

void write_skin_overlay(GpuMaterial& record, const GpuSkinOverlay& o) noexcept {
    record.soft_particle_fade[0] = u2f(o.thickness_map);
    record.soft_particle_fade[1] = u2f(o.thickness_sampler);
    record.soft_particle_fade[2] = u2f(o.lookup_texture);
    record.soft_particle_fade[3] = u2f(o.lookup_sampler);
    const std::uint32_t slot_flags = (o.slot & 0x7u) | ((o.delta_mask & 0x7u) << 8) | (o.zero_distance ? kSkinOverlayZeroDistanceBit : 0u);
    record.camera_fade[0] = u2f(slot_flags);
    record.camera_fade[1] = o.lobe_sharp;
    record.camera_fade[2] = o.lobe_broad;
    record.camera_fade[3] = o.lobe_mix;
    record.color_add_sub_diff[0] = o.d[0];
    record.color_add_sub_diff[1] = o.d[1];
    record.color_add_sub_diff[2] = o.d[2];
    record.color_add_sub_diff[3] = o.transmission_tint[0];
    record.distortion_strength_scaled = o.transmission_tint[1];
    record.distortion_blend = o.transmission_tint[2];
    record.height_transition = o.thickness_remap[0];
    record.basemap_distance = o.thickness_remap[1];
}

GpuSkinOverlay read_skin_overlay(const GpuMaterial& record) noexcept {
    GpuSkinOverlay o;
    o.thickness_map = f2u(record.soft_particle_fade[0]);
    o.thickness_sampler = f2u(record.soft_particle_fade[1]);
    o.lookup_texture = f2u(record.soft_particle_fade[2]);
    o.lookup_sampler = f2u(record.soft_particle_fade[3]);
    const std::uint32_t slot_flags = f2u(record.camera_fade[0]);
    o.slot = slot_flags & 0x7u;
    o.delta_mask = (slot_flags >> 8) & 0x7u;
    o.zero_distance = (slot_flags & kSkinOverlayZeroDistanceBit) != 0u;
    o.lobe_sharp = record.camera_fade[1];
    o.lobe_broad = record.camera_fade[2];
    o.lobe_mix = record.camera_fade[3];
    o.d[0] = record.color_add_sub_diff[0];
    o.d[1] = record.color_add_sub_diff[1];
    o.d[2] = record.color_add_sub_diff[2];
    o.transmission_tint[0] = record.color_add_sub_diff[3];
    o.transmission_tint[1] = record.distortion_strength_scaled;
    o.transmission_tint[2] = record.distortion_blend;
    o.thickness_remap[0] = record.height_transition;
    o.thickness_remap[1] = record.basemap_distance;
    return o;
}

DiffusionProfileStore::DiffusionProfileStore()
    : lookup_pixels_(std::size_t{kSkinLookupWidth} * kSkinLookupHeight * 4, 0u) {
    for (std::size_t i = 3; i < lookup_pixels_.size(); i += 4) lookup_pixels_[i] = 255u;
}

void DiffusionProfileStore::populate_slot(std::uint32_t index, std::string_view key, const DiffusionProfile& profile) {
    DiffusionProfileSlot& s = slots_[index];
    s.used = true;
    s.key = std::string(key);
    s.profile = profile;
    s.taps_medium = build_skin_tap_table(profile, 8);
    s.taps_high = build_skin_tap_table(profile, 16);
    integrate_skin_lookup_band(profile, s.band_rgba8);
    const std::size_t band_bytes = s.band_rgba8.size();
    std::memcpy(lookup_pixels_.data() + std::size_t{index} * band_bytes, s.band_rgba8.data(), band_bytes);
    lookup_dirty_ = true;
}

void DiffusionProfileStore::bind_alias(std::string_view alias, std::string_view canonical) {
    if (alias.empty() || canonical.empty() || alias == canonical) return;
    aliases_[std::string(alias)] = std::string(canonical);
}

std::string_view DiffusionProfileStore::canonical_key(std::string_view key) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = aliases_.find(key);
    return it == aliases_.end() ? key : std::string_view(it->second);
}

bool DiffusionProfileStore::bind(std::string_view key, const DiffusionProfile& profile, std::uint32_t* updated_slot) {
    const std::string_view canon = canonical_key(key);
    std::string err;
    if (!profile.validate(err)) {
        core::emit(core::Severity::Error, "renderer", "diffusion profile " + std::string(canon) + ": " + err);
        return false;
    }
    known_[std::string(canon)] = profile;
    const std::int32_t existing = find_slot(canon);
    if (existing >= 0) {
        const auto idx = static_cast<std::uint32_t>(existing);
        if (!(slots_[idx].profile == profile)) {
            populate_slot(idx, canon, profile);
            if (updated_slot != nullptr) *updated_slot = idx;
            return true;
        }
    }
    return false;
}

const DiffusionProfile* DiffusionProfileStore::find_known(std::string_view key) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = known_.find(canonical_key(key));
    return it == known_.end() ? nullptr : &it->second;
}

std::int32_t DiffusionProfileStore::find_slot(std::string_view key) const noexcept {
    const std::string_view canon = canonical_key(key);
    for (std::uint32_t i = 0; i < kMaxDiffusionProfiles; ++i) {
        if (slots_[i].used && slots_[i].key == canon) return static_cast<std::int32_t>(i);
    }
    return -1;
}

bool DiffusionProfileStore::acquire_slot(std::string_view key, const DiffusionProfile& profile, std::uint32_t& out_slot, std::string_view material_key) {
    const std::string_view canon = canonical_key(key);
    std::string err;
    if (!profile.validate(err)) {
        core::emit(core::Severity::Error, "renderer", "material " + std::string(material_key) + " diffusion profile " + std::string(canon) + ": " + err);
        return false;
    }
    known_[std::string(canon)] = profile;
    const std::int32_t existing = find_slot(canon);
    if (existing >= 0) {
        const auto idx = static_cast<std::uint32_t>(existing);
        if (!(slots_[idx].profile == profile)) populate_slot(idx, canon, profile);
        ++slots_[idx].users;
        out_slot = idx;
        return true;
    }
    for (std::uint32_t i = 0; i < kMaxDiffusionProfiles; ++i) {
        if (!slots_[i].used) {
            if (slots_[i].key == canon && slots_[i].profile == profile) {
                slots_[i].used = true;
            } else {
                populate_slot(i, canon, profile);
            }
            slots_[i].users = 1u;
            out_slot = i;
            return true;
        }
    }
    core::emit(core::Severity::Error, "renderer",
               "material " + std::string(material_key) + " requests diffusion profile " + std::string(canon) +
                   " beyond the 8-profile limit: drawing as Lit");
    return false;
}

void DiffusionProfileStore::release_slot(std::uint32_t index) noexcept {
    if (index >= kMaxDiffusionProfiles || !slots_[index].used || slots_[index].users == 0u) return;
    if (--slots_[index].users == 0u) slots_[index].used = false;
}

std::uint32_t DiffusionProfileStore::slot_count() const noexcept {
    std::uint32_t n = 0;
    for (const DiffusionProfileSlot& s : slots_) if (s.used) ++n;
    return n;
}

const DiffusionProfileSlot* DiffusionProfileStore::slot(std::uint32_t index) const noexcept JAGE_LIFETIMEBOUND {
    if (index >= kMaxDiffusionProfiles || !slots_[index].used) return nullptr;
    return &slots_[index];
}

void DiffusionProfileStore::sync_lookup(TextureStore& textures) {
    if (lookup_sampler_ == 0) lookup_sampler_ = textures.sampler(0, 1);  // linear filter, clamp to edge
    if (lookup_texture_ == 0) {
        lookup_texture_ = textures.add_rgba8(kLookupTextureKey, kSkinLookupWidth, kSkinLookupHeight, lookup_pixels_, true, rhi::BindlessResidency::Window);
        lookup_dirty_ = false;
        return;
    }
    if (!lookup_dirty_) return;
    assets::Image mip;
    mip.width = kSkinLookupWidth;
    mip.height = kSkinLookupHeight;
    mip.format = assets::PixelFormat::RGBA8;
    mip.srgb = true;
    mip.pixels = lookup_pixels_;
    const std::array<assets::Image, 1> chain{std::move(mip)};
    (void)textures.update(kLookupTextureKey, chain);
    lookup_dirty_ = false;
}

namespace {

bool apply_profile_flags(std::span<const std::string_view> args, std::size_t start, DiffusionProfile& prof, std::string& error) {
    for (std::size_t i = start; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--scatter-color" && i + 1 < args.size()) {
            float rgb[3] = {};
            if (!parse_csv_floats(args[++i], 3, rgb)) { error = "invalid --scatter-color (expected R,G,B)"; return false; }
            prof.scatter_color = {rgb[0], rgb[1], rgb[2]};
        } else if (a == "--scatter-distance" && i + 1 < args.size()) {
            double d = 0;
            if (!core::json::read_number(args[++i], d) || !std::isfinite(d)) { error = "invalid --scatter-distance"; return false; }
            prof.scatter_distance = static_cast<float>(d);
        } else if (a == "--transmission-tint" && i + 1 < args.size()) {
            float rgb[3] = {};
            if (!parse_csv_floats(args[++i], 3, rgb)) { error = "invalid --transmission-tint (expected R,G,B)"; return false; }
            prof.transmission_tint = {rgb[0], rgb[1], rgb[2]};
        } else if (a == "--thickness-remap" && i + 1 < args.size()) {
            float mm[2] = {};
            if (!parse_csv_floats(args[++i], 2, mm)) { error = "invalid --thickness-remap (expected MIN,MAX)"; return false; }
            prof.thickness_remap = {mm[0], mm[1]};
        } else {
            error = "unknown flag " + std::string(a);
            return false;
        }
    }
    return prof.validate(error);
}

int cmd_skin(std::span<const std::string_view> args) {
    static constexpr const char* kUsage =
        "usage: jage skin profile new <file.diffusion.json> [--scatter-color R,G,B] [--scatter-distance M] [--transmission-tint R,G,B] [--thickness-remap MIN,MAX]\n"
        "       jage skin profile set <file.diffusion.json> [--scatter-color R,G,B] [--scatter-distance M] [--transmission-tint R,G,B] [--thickness-remap MIN,MAX]\n"
        "       jage skin profile show <file.diffusion.json>\n";
    if (const auto part = core::command_part("skin", args)) return part(args);
    if (args.size() < 3 || args[0] != "profile") {
        std::printf("%s", kUsage);
        return 2;
    }
    const std::string_view action = args[1];
    const std::string path(args[2]);
    if (action == "new") {
        DiffusionProfile prof;
        std::string err;
        if (!apply_profile_flags(args, 3, prof, err)) { std::printf("%s\n", err.c_str()); return 2; }
        const std::string_view dir = platform::parent_path(path);
        if (!dir.empty() && !platform::create_directories(dir)) { std::printf("cannot create directory %s\n", std::string(dir).c_str()); return 1; }
        const std::string out = prof.to_canonical_json();
        if (!platform::write_text(path, out)) { std::printf("cannot write %s\n", path.c_str()); return 1; }
        std::printf("%s", out.c_str());
        return 0;
    }
    if (action == "set" || action == "show") {
        std::string text, read_err;
        if (!platform::read_utf8_text(path, text, read_err)) { std::printf("%s\n", read_err.c_str()); return 1; }
        core::json::Value doc;
        core::json::ParseError perr;
        if (!core::json::parse(text, doc, perr)) { std::printf("cannot parse %s: %s\n", path.c_str(), perr.message.c_str()); return 1; }
        DiffusionProfile prof;
        std::string err;
        if (!prof.from_json(doc, err)) { std::printf("%s\n", err.c_str()); return 1; }
        if (action == "set") {
            if (!apply_profile_flags(args, 3, prof, err)) { std::printf("%s\n", err.c_str()); return 2; }
            const std::string out = prof.to_canonical_json();
            if (!platform::write_text(path, out)) { std::printf("cannot write %s\n", path.c_str()); return 1; }
            std::printf("%s", out.c_str());
            return 0;
        }
        if (args.size() > 3) { std::printf("%s", kUsage); return 2; }
        std::printf("%s", prof.to_canonical_json().c_str());
        return 0;
    }
    std::printf("%s", kUsage);
    return 2;
}

}  // namespace


struct Renderer::SkinScatterGpu {
    std::unique_ptr<Shader> vs, fs, fs_debug;
    std::uint32_t params_slot = 0, debug_params_slot = 0;
    std::map<std::uint32_t, rhi::PipelineHandle> scatter_pipelines;
    std::map<std::uint32_t, std::shared_ptr<PipelineJob>> pending_scatter;
    rhi::PipelineHandle debug_pipeline;
    std::shared_ptr<PipelineJob> pending_debug;
    bool failed = false;
};

void Renderer::SkinScatterGpuFree::operator()(SkinScatterGpu* g) const noexcept { delete g; }

rhi::Format Renderer::skin_diffuse_format() const noexcept {
    const std::uint32_t need = rhi::TextureUsage::RenderTarget | rhi::TextureUsage::Sampled;
    if (device_.supports_format(rhi::Format::RG11B10Float, need)) return rhi::Format::RG11B10Float;
    if (device_.supports_format(rhi::Format::RGBA16Float, need)) return rhi::Format::RGBA16Float;
    return rhi::Format::Unknown;
}

bool Renderer::frame_can_split_skin(const RenderSettings& settings, std::uint32_t samples) const noexcept {
    if (capturing_ || !scene_hdr_active(settings) || low_forms(settings)) return false;
    if (device_.capabilities().binding == rhi::BindingModel::TextureSlots) return false;
    if (shader_debug_view(settings) != 0u) return false;
    if (env_fog_mode_ == 1u && env_fog_linear_[3] > 0.5f) return false;
    const bool tier_ok = settings.skin_scatter == SkinScatterTier::High || (settings.skin_scatter == SkinScatterTier::Medium && samples <= 1u);
    if (!tier_ok) return false;
    const std::uint32_t need = rhi::TextureUsage::RenderTarget | rhi::TextureUsage::Sampled;
    if (skin_diffuse_format() == rhi::Format::Unknown) return false;
    if (!device_.supports_format(rhi::Format::RGBA8Unorm, need)) return false;
    if (!device_.supports_format(rhi::Format::RGBA16Float, need) || depth_pyramid_texture_format() == rhi::Format::Unknown) return false;
    return true;
}

bool Renderer::bucket_skin_split_eligible(const Bucket& b) const noexcept {
    if (b.transparent || b.outline) return false;
    if (!device_.capabilities().independent_blend && unpack_render_state(b.render_state).blend) return false;
    const bool is_lit_skin = b.program == 0u && (b.variant & kLitSkin) != 0u && (b.variant & kLitSpecialised) != 0u;
    const bool is_graph_skin = b.program >= kMaterialPrograms && (program_requirements(b.program) & shadergraph::kNeedsSkin) != 0u;
    if (!is_lit_skin && !is_graph_skin) return false;
    if (!materials_->depth_normals(b.material)) return false;
    const GpuMaterial* rec = materials_->record(b.material);
    if (rec == nullptr) return false;
    if (is_graph_skin && (rec->features & GpuMaterial::kFeatureSkin) == 0u) return false;
    return !read_skin_overlay(*rec).zero_distance;
}

bool Renderer::ensure_skin_scatter_gpu(std::uint32_t samples, bool debug) {
    if (!skin_scatter_gpu_) skin_scatter_gpu_.reset(new SkinScatterGpu());
    SkinScatterGpu& g = *skin_scatter_gpu_;
    if (g.failed) return false;
    if (!g.vs) {
        g.vs = std::make_unique<Shader>();
        g.fs = std::make_unique<Shader>();
        std::string err;
        if (!build_shader(device_, "skin_scatter.slang", "vsMain", rhi::ShaderStage::Vertex, {}, *g.vs, err) ||
            !build_shader(device_, "skin_scatter.slang", "fsMain", rhi::ShaderStage::Fragment, {}, *g.fs, err)) {
            core::emit(core::Severity::Error, "renderer", "skin scatter shader: " + err);
            g.vs.reset();
            g.fs.reset();
            g.failed = true;
            return false;
        }
        g.params_slot = g.fs->slot("gParams");
    }
    const bool warming = warming_;
    warming_ = true;
    if (const auto it = g.scatter_pipelines.find(samples); it != g.scatter_pipelines.end()) {
        if (!it->second.valid()) if (const auto pj = g.pending_scatter.find(samples); pj != g.pending_scatter.end() && take_made(pj->second, it->second)) g.pending_scatter.erase(pj);
    } else {
        rhi::GraphicsPipelineDesc pd;
        pd.vertex = g.vs->object.get();
        pd.fragment = g.fs->object.get();
        pd.raster.cull = rhi::CullMode::None;
        pd.color_count = 1;
        pd.color_formats[0] = rhi::Format::RGBA16Float;
        pd.blend[0].enabled = true;
        pd.blend[0].src_color = rhi::BlendFactor::One;
        pd.blend[0].dst_color = rhi::BlendFactor::One;
        pd.blend[0].color_op = rhi::BlendOp::Add;
        pd.blend[0].src_alpha = rhi::BlendFactor::Zero;
        pd.blend[0].dst_alpha = rhi::BlendFactor::One;
        pd.blend[0].alpha_op = rhi::BlendOp::Add;
        pd.samples = samples;
        pd.name = "renderer-skin-scatter";
        const rhi::PipelineHandle h = make_pipeline(pd, pd.name, g.pending_scatter[samples]);
        if (g.pending_scatter[samples] == nullptr) g.pending_scatter.erase(samples);
        g.scatter_pipelines.emplace(samples, h);
    }
    if (debug && !g.debug_pipeline.valid() && g.pending_debug != nullptr) (void)take_made(g.pending_debug, g.debug_pipeline);
    if (debug && !g.debug_pipeline.valid() && g.pending_debug == nullptr) {
        if (!g.fs_debug) {
            g.fs_debug = std::make_unique<Shader>();
            std::string err;
            if (!build_shader(device_, "skin_scatter.slang", "fsDebug", rhi::ShaderStage::Fragment, {}, *g.fs_debug, err)) {
                core::emit(core::Severity::Error, "renderer", "skin debug shader: " + err);
                g.fs_debug.reset();
                return false;
            }
            g.debug_params_slot = g.fs_debug->slot("gParams");
        }
        rhi::GraphicsPipelineDesc pd;
        pd.vertex = g.vs->object.get();
        pd.fragment = g.fs_debug->object.get();
        pd.raster.cull = rhi::CullMode::None;
        pd.color_count = 1;
        pd.color_formats[0] = rhi::Format::RGBA16Float;
        pd.samples = 1;
        pd.name = "renderer-skin-debug";
        g.debug_pipeline = make_pipeline(pd, pd.name, g.pending_debug);
    }
    warming_ = warming;
    const auto it = g.scatter_pipelines.find(samples);
    return it != g.scatter_pipelines.end() && it->second.valid() && (!debug || g.debug_pipeline.valid());
}

bool Renderer::skin_scatter_in_making(std::uint32_t samples) const { return skin_scatter_gpu_ && skin_scatter_gpu_->pending_scatter.contains(samples); }

void Renderer::drain_skin_scatter_pending() {
    if (!skin_scatter_gpu_) return;
    SkinScatterGpu& g = *skin_scatter_gpu_;
    for (auto& [s, job] : g.pending_scatter) {
        if (rhi::PipelineHandle made; finish_pending_job(job, made)) g.scatter_pipelines[s] = made;
        else g.scatter_pipelines.erase(s);
    }
    g.pending_scatter.clear();
    if (rhi::PipelineHandle made; finish_pending_job(g.pending_debug, made)) g.debug_pipeline = made;
    g.pending_debug.reset();
}

void Renderer::release_skin_scatter() {
    if (!skin_scatter_gpu_) return;
    for (const auto& [s, h] : skin_scatter_gpu_->scatter_pipelines) if (h.valid()) device_.destroy(h);
    if (skin_scatter_gpu_->debug_pipeline.valid()) device_.destroy(skin_scatter_gpu_->debug_pipeline);
    skin_scatter_gpu_.reset();
}

namespace {
struct GpuSkinScatterParams {
    float taps[128][4];
    float profile_d[8][4];
    float proj_scale[4];
    float proj_ortho[4];
    float viewport[4];
};
static_assert(sizeof(GpuSkinScatterParams) == 2224, "GpuSkinScatterParams layout");

struct GpuSkinScatterPush {
    std::uint32_t skin_diffuse, skin_coverage, prepass_depth, prepass_normals;
    std::uint32_t tap_count, jitter_phase, pad0, pad1;
};
static_assert(sizeof(GpuSkinScatterPush) == 32, "GpuSkinScatterPush layout");

void fill_skin_scatter_params(const MaterialStore& store, const Mat4& proj, const Camera& cam, std::uint32_t width, std::uint32_t height, bool high_taps, GpuSkinScatterParams& out, float& max_radius_m) noexcept {
    std::memset(&out, 0, sizeof out);
    max_radius_m = 0.0f;
    for (std::uint32_t s = 0; s < kMaxDiffusionProfiles; ++s) {
        const DiffusionProfileSlot* slot = store.diffusion_profile_slot(s);
        if (slot == nullptr || !slot->used) {
            out.profile_d[s][3] = std::bit_cast<float>(0x7u);
            continue;
        }
        const SkinTapTable& tbl = high_taps ? slot->taps_high : slot->taps_medium;
        out.profile_d[s][0] = tbl.d[0];
        out.profile_d[s][1] = tbl.d[1];
        out.profile_d[s][2] = tbl.d[2];
        out.profile_d[s][3] = std::bit_cast<float>(tbl.delta_mask);
        for (std::uint32_t k = 0; k < tbl.count && k < SkinTapTable::kMaxTaps; ++k) {
            const std::uint32_t idx = s * SkinTapTable::kMaxTaps + k;
            out.taps[idx][0] = tbl.taps[k].weight[0];
            out.taps[idx][1] = tbl.taps[k].weight[1];
            out.taps[idx][2] = tbl.taps[k].weight[2];
            out.taps[idx][3] = tbl.taps[k].radius;
            max_radius_m = std::max(max_radius_m, tbl.taps[k].radius);
        }
    }
    out.proj_scale[0] = proj.m[0];
    out.proj_scale[1] = proj.m[5];
    out.proj_scale[2] = proj.m[8];
    out.proj_scale[3] = proj.m[9];
    out.proj_ortho[0] = proj.m[12];
    out.proj_ortho[1] = proj.m[13];
    out.proj_ortho[2] = cam.orthographic ? 1.0f : 0.0f;
    out.proj_ortho[3] = cam.near_plane;
    const float w = static_cast<float>(std::max(1u, width));
    const float h = static_cast<float>(std::max(1u, height));
    out.viewport[0] = w;
    out.viewport[1] = h;
    out.viewport[2] = 1.0f / w;
    out.viewport[3] = 1.0f / h;
}
}  // namespace

void Renderer::add_skin_scatter_pass(rendergraph::Graph& graph, rendergraph::TextureId color, rendergraph::TextureId prepass_depth, rendergraph::TextureId prepass_normals, rendergraph::TextureId skin_diffuse, rendergraph::TextureId skin_coverage, std::uint32_t samples, std::size_t first_skin, std::size_t end_skin, const RenderSettings& settings) {
    if (!skin_scatter_gpu_) return;
    const auto pit = skin_scatter_gpu_->scatter_pipelines.find(samples);
    if (pit == skin_scatter_gpu_->scatter_pipelines.end() || !pit->second.valid()) return;
    const rhi::PipelineHandle pipe = pit->second;
    const std::uint32_t params_slot = skin_scatter_gpu_->params_slot;
    const bool high_taps = settings.skin_scatter == SkinScatterTier::High;
    const std::uint32_t tap_count = high_taps ? 16u : 8u;

    GpuSkinScatterParams params{};
    float max_radius_m = 0.0f;
    fill_skin_scatter_params(*materials_, raster_projection_, camera_.camera, settings.width, settings.height, high_taps, params, max_radius_m);
    const rhi::BufferHandle params_buf = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&params), sizeof params), rhi::BufferUsage::Constant, "skin-scatter-params");

    // Project split skin bucket bounds into a tight screen scissor padded by the widest kernel radius.
    rhi::Rect scissor{0, 0, settings.width, settings.height};
    bool tight = first_skin < end_skin;
    float min_x = static_cast<float>(settings.width), min_y = static_cast<float>(settings.height);
    float max_x = 0.0f, max_y = 0.0f;
    float min_depth = 1e30f;
    const float near_z = std::max(camera_.camera.near_plane, 1e-4f);
    for (std::size_t i = first_skin; i < end_skin && tight; ++i) {
        float lo[3], hi[3];
        if (buckets_[i].cull_key == 0xFFFFFFFFu || !cull_bucket_bounds(buckets_[i].cull_key, lo, hi)) { tight = false; break; }
        for (int c = 0; c < 8; ++c) {
            const schema::Vec3 wp{(c & 1) ? hi[0] : lo[0], (c & 2) ? hi[1] : lo[1], (c & 4) ? hi[2] : lo[2]};
            const schema::Vec3 vp = frame_view_.transform_point(wp);
            const float eye = -vp.z;
            if (!camera_.camera.orthographic && eye <= near_z) { tight = false; break; }
            min_depth = std::min(min_depth, std::max(eye, near_z));
            const schema::Vec4 clip = raster_projection_.transform({vp.x, vp.y, vp.z, 1.0f});
            const float inv_w = std::fabs(clip.w) > 1e-20f ? (1.0f / clip.w) : 1e20f;
            const float px = (clip.x * inv_w * 0.5f + 0.5f) * static_cast<float>(settings.width);
            const float py = (0.5f - clip.y * inv_w * 0.5f) * static_cast<float>(settings.height);
            min_x = std::min(min_x, px); max_x = std::max(max_x, px);
            min_y = std::min(min_y, py); max_y = std::max(max_y, py);
        }
    }
    bool empty_scissor = false;
    if (tight && min_depth < 1e29f) {
        const float depth_div = camera_.camera.orthographic ? 1.0f : min_depth;
        const float px_m_x = 0.5f * static_cast<float>(settings.width) * std::fabs(raster_projection_.m[0]) / depth_div;
        const float px_m_y = 0.5f * static_cast<float>(settings.height) * std::fabs(raster_projection_.m[5]) / depth_div;
        const float pad = std::ceil(max_radius_m * std::max(px_m_x, px_m_y)) + 2.0f;
        const std::int64_t x0 = std::clamp<std::int64_t>(core::saturate_cast<std::int64_t>(std::floor(min_x - pad)), 0, static_cast<std::int64_t>(settings.width));
        const std::int64_t y0 = std::clamp<std::int64_t>(core::saturate_cast<std::int64_t>(std::floor(min_y - pad)), 0, static_cast<std::int64_t>(settings.height));
        const std::int64_t x1 = std::clamp<std::int64_t>(core::saturate_cast<std::int64_t>(std::ceil(max_x + pad)), 0, static_cast<std::int64_t>(settings.width));
        const std::int64_t y1 = std::clamp<std::int64_t>(core::saturate_cast<std::int64_t>(std::ceil(max_y + pad)), 0, static_cast<std::int64_t>(settings.height));
        if (x1 <= x0 || y1 <= y0) empty_scissor = true;
        else scissor = rhi::Rect{static_cast<std::int32_t>(x0), static_cast<std::int32_t>(y0), static_cast<std::uint32_t>(x1 - x0), static_cast<std::uint32_t>(y1 - y0)};
    }

    const std::uint32_t jitter_phase = (frame_jittered_ && frame_jitter_.phases > 1u) ? (frame_jitter_.phase + 1u) : 0u;
    const std::uint32_t width = settings.width, height = settings.height;

    rendergraph::PassDesc p;
    forward_pass_names_.emplace_back("skin-scatter");
    p.name = forward_pass_names_.back();
    rendergraph::PassAttachment a;
    a.texture = color;
    a.load = rhi::LoadOp::Load;
    a.store = rhi::StoreOp::Store;
    p.colors = {a};
    p.reads = {
        rendergraph::ResourceUse{skin_diffuse, rendergraph::Access::ShaderRead},
        rendergraph::ResourceUse{skin_coverage, rendergraph::Access::ShaderRead},
        rendergraph::ResourceUse{prepass_depth, rendergraph::Access::ShaderRead},
        rendergraph::ResourceUse{prepass_normals, rendergraph::Access::ShaderRead},
    };
    p.execute = [this, pipe, params_slot, params_buf, skin_diffuse, skin_coverage, prepass_depth, prepass_normals, tap_count, jitter_phase, width, height, scissor, empty_scissor](rendergraph::PassContext& ctx) {
        JAGE_PROFILE_ZONE("skin-scatter", "renderer");
        if (empty_scissor) return;
        ctx.list.set_viewport(rhi::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
        ctx.list.set_scissor(scissor);
        ctx.list.set_pipeline(pipe);
        ctx.list.set_parameter_buffer(rhi::BindingKind::ConstantBuffer, params_slot, params_buf, 0);
        const GpuSkinScatterPush push{
            device_.bindless_index(ctx.texture(skin_diffuse)),
            device_.bindless_index(ctx.texture(skin_coverage)),
            device_.bindless_index(ctx.texture(prepass_depth)),
            device_.bindless_index(ctx.texture(prepass_normals)),
            tap_count, jitter_phase, 0u, 0u};
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)graph.add_pass(std::move(p));
}

void Renderer::add_skin_debug_pass(rendergraph::Graph& graph, rendergraph::TextureId scene, rendergraph::TextureId prepass_depth, rendergraph::TextureId prepass_normals, rendergraph::TextureId skin_diffuse, rendergraph::TextureId skin_coverage, const RenderSettings& settings) {
    if (!skin_scatter_gpu_ || !skin_scatter_gpu_->debug_pipeline.valid()) return;
    const rhi::PipelineHandle pipe = skin_scatter_gpu_->debug_pipeline;
    const std::uint32_t params_slot = skin_scatter_gpu_->debug_params_slot;
    GpuSkinScatterParams params{};
    float unused_radius = 0.0f;
    fill_skin_scatter_params(*materials_, raster_projection_, camera_.camera, settings.width, settings.height, true, params, unused_radius);
    const rhi::BufferHandle params_buf = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&params), sizeof params), rhi::BufferUsage::Constant, "skin-debug-params");
    const std::uint32_t width = settings.width, height = settings.height;

    rendergraph::PassDesc p;
    post_pass_names_.emplace_back("skin-debug");
    p.name = post_pass_names_.back();
    rendergraph::PassAttachment a;
    a.texture = scene;
    a.load = rhi::LoadOp::DontCare;
    a.store = rhi::StoreOp::Store;
    p.colors = {a};
    p.reads = {
        rendergraph::ResourceUse{skin_diffuse, rendergraph::Access::ShaderRead},
        rendergraph::ResourceUse{skin_coverage, rendergraph::Access::ShaderRead},
        rendergraph::ResourceUse{prepass_depth, rendergraph::Access::ShaderRead},
        rendergraph::ResourceUse{prepass_normals, rendergraph::Access::ShaderRead},
    };
    p.execute = [this, pipe, params_slot, params_buf, skin_diffuse, skin_coverage, prepass_depth, prepass_normals, width, height](rendergraph::PassContext& ctx) {
        JAGE_PROFILE_ZONE("skin-debug", "renderer");
        ctx.list.set_viewport(rhi::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
        ctx.list.set_scissor(rhi::Rect{0, 0, width, height});
        ctx.list.set_pipeline(pipe);
        ctx.list.set_parameter_buffer(rhi::BindingKind::ConstantBuffer, params_slot, params_buf, 0);
        const GpuSkinScatterPush push{
            device_.bindless_index(ctx.texture(skin_diffuse)),
            device_.bindless_index(ctx.texture(skin_coverage)),
            device_.bindless_index(ctx.texture(prepass_depth)),
            device_.bindless_index(ctx.texture(prepass_normals)),
            0u, 0u, 0u, 0u};
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)graph.add_pass(std::move(p));
}

}  // namespace jage::renderer

JAGE_COMMAND("skin", "renderer", "create, edit or inspect skin diffusion profile assets", "profile new|set|show <file.diffusion.json> [--scatter-color R,G,B] [--scatter-distance M] [--transmission-tint R,G,B] [--thickness-remap MIN,MAX]", &jage::renderer::cmd_skin, None,
             {.values = "scatter-color scatter-distance transmission-tint thickness-remap",
              .start = [](auto a) -> std::size_t { return a[0] == "profile" ? 3 : 1; }});
