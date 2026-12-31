// The fly-through over every anti-aliasing choice, its metrics, `jage aa flight` and the probe.
// source: own, manual 15 "The fly-through"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/aa_flight.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "probe_failure.hpp"

namespace jage::renderer {
namespace r = rhi;

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr std::uint32_t kFirst = 57, kLast = 64, kRest = 104, kMoving = kLast - kFirst + 1, kBefore = 8;
constexpr double kFov = 60.0;

using Luma = std::vector<float>;

double luminance_level(double red, double green, double blue) { return 0.2126729 * aa_level(red) + 0.7151522 * aa_level(green) + 0.0721750 * aa_level(blue); }

void to_luma(const std::vector<float>& px, Luma& out) {
    out.resize(px.size() / 4);
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = static_cast<float>(luminance_level(static_cast<double>(px[i * 4]), static_cast<double>(px[i * 4 + 1]), static_cast<double>(px[i * 4 + 2])));
}

double percentile(std::vector<float>& values, double share) {
    if (values.empty()) return -1;
    const std::size_t at = std::min(values.size() - 1, core::saturate_cast<std::size_t>(share * static_cast<double>(values.size())));
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(at), values.end());
    return static_cast<double>(values[at]);
}
double mean(const std::vector<float>& values) {
    if (values.empty()) return -1;
    double sum = 0;
    for (const float v : values) sum += static_cast<double>(v);
    return sum / static_cast<double>(values.size());
}

// A world point's pixel at a frame of the flight; false near or behind the camera.
bool project(std::uint32_t frame, const schema::Vec3& p, std::uint32_t width, std::uint32_t height, double& x, double& y) {
    schema::Vec3 eye;
    float yaw = 0;
    aa_flight_camera(frame, eye, yaw);
    const double a = static_cast<double>(yaw) * kPi / 180.0;
    const double dx = static_cast<double>(p.x) - static_cast<double>(eye.x), dy = static_cast<double>(p.y) - static_cast<double>(eye.y), dz = static_cast<double>(p.z) - static_cast<double>(eye.z);
    const double vx = std::cos(a) * dx - std::sin(a) * dz, vz = std::sin(a) * dx + std::cos(a) * dz;
    if (vz > -0.05) return false;
    const double focal = 0.5 * static_cast<double>(height) / std::tan(0.5 * kFov * kPi / 180.0);
    x = 0.5 * static_cast<double>(width) + focal * vx / -vz;
    y = 0.5 * static_cast<double>(height) - focal * dy / -vz;
    return true;
}

struct Stage {
    std::unique_ptr<Renderer> renderer;
    std::unique_ptr<ecs::World> world;
    AaScene scene;
    RenderSettings settings;
    std::vector<float> px;
    bool start(r::Device& device, const AaFlightRun& run, const RenderSettings& choice, bool mover, bool foliage, std::string& error) {
        renderer = std::make_unique<Renderer>(device);
        if (!renderer->init(error)) return false;
        world = std::make_unique<ecs::World>();
        settings = aa_scene_settings(run.width, run.height);
        settings.msaa = choice.msaa;
        settings.aa_method = choice.aa_method;
        settings.aa_temporal_quality = choice.aa_temporal_quality;
        settings.aa_sharpness = choice.aa_sharpness;
        settings.render_scale = choice.render_scale;
        settings.render_scale_filter = choice.render_scale_filter;
        settings.upscaler = choice.upscaler;
        settings.upscaler_mode = choice.upscaler_mode;
        settings.mip_bias = choice.mip_bias;
        settings.anisotropic_filtering = choice.anisotropic_filtering;
        AaSceneOptions o;
        o.mover = mover; o.foliage = foliage;
        return build_aa_scene(*renderer, *world, AaSceneKind::Flight, o, run.width, run.height, scene, error);
    }
    bool frame(std::uint32_t f, std::string& error) {
        step_aa_scene(*world, scene, f);
        return renderer->render_to_float(*world, settings, px, error);
    }
    // the last frame again: the mean of 16 offsets, one in every sixteenth row and column, each with the texture levels of four times the size
    bool truth(Luma& out, std::vector<double>* colour, std::string& error) {
        const std::size_t pixels = static_cast<std::size_t>(settings.width) * settings.height;
        std::vector<float> sum(pixels * 3, 0.0f);
        RenderSettings s = settings;
        s.reference_offset = true;
        s.mip_bias = kMipBiasMin;
        for (std::uint32_t i = 0; i < 16; ++i) {
            const std::uint32_t turned = ((i & 1u) << 3) | ((i & 2u) << 1) | ((i & 4u) >> 1) | ((i & 8u) >> 3);
            s.reference_offset_pixels[0] = (static_cast<float>(i) + 0.5f) / 16.0f - 0.5f;
            s.reference_offset_pixels[1] = (static_cast<float>(turned) + 0.5f) / 16.0f - 0.5f;
            if (!renderer->render_to_float(*world, s, px, error)) return false;
            for (std::size_t k = 0; k < pixels; ++k) for (std::size_t c = 0; c < 3; ++c) sum[k * 3 + c] += std::clamp(px[k * 4 + c], 0.0f, 1.0f);
        }
        out.resize(pixels);
        for (std::size_t k = 0; k < pixels; ++k) out[k] = static_cast<float>(luminance_level(static_cast<double>(sum[k * 3]) / 16.0, static_cast<double>(sum[k * 3 + 1]) / 16.0, static_cast<double>(sum[k * 3 + 2]) / 16.0));
        if (colour) { colour->resize(sum.size()); for (std::size_t k = 0; k < sum.size(); ++k) (*colour)[k] = static_cast<double>(sum[k]) / 16.0; }
        return true;
    }
};

// The squared central differences of a frame over a mask's pixels, over the truth's.
double sharpness_over(const Luma& frame, const Luma& truth, std::uint32_t width, std::uint32_t height, const std::vector<std::uint8_t>& foliage, bool inside, double& sum_frame, double& sum_truth) {
    for (std::uint32_t y = 1; y + 1 < height; ++y) for (std::uint32_t x = 1; x + 1 < width; ++x) {
        const std::size_t k = static_cast<std::size_t>(y) * width + x;
        if ((foliage[k] != 0) != inside) continue;
        const auto square = [&](const Luma& v) {
            const double gx = 0.5 * static_cast<double>(v[k + 1] - v[k - 1]), gy = 0.5 * static_cast<double>(v[k + width] - v[k - width]);
            return gx * gx + gy * gy;
        };
        sum_frame += square(frame); sum_truth += square(truth);
    }
    return sum_truth > 0 ? sum_frame / sum_truth : -1;
}

double difference(const Luma& a, const Luma& b) {
    double sum = 0;
    for (std::size_t i = 0; i < a.size(); ++i) sum += static_cast<double>(std::fabs(a[i] - b[i]));
    return a.empty() ? -1 : sum / static_cast<double>(a.size());
}
}  // namespace

bool write_aa_frame(const std::string& directory, const std::string& name, std::uint32_t width, std::uint32_t height, const std::vector<std::uint8_t>& rgba, std::string& error) {
    if (directory.empty()) return true;
    assets::Image img;
    img.width = width; img.height = height; img.pixels = rgba;
    for (std::size_t i = 3; i < img.pixels.size(); i += 4) img.pixels[i] = 255;
    std::string file = name;
    std::replace_if(file.begin(), file.end(), [](char c) { return c == ':' || c == '='; }, '_');
    const std::string path = platform::join(directory, file + ".png");
    if (!platform::create_directories(directory) || !platform::write_file(path, assets::encode_png(img))) { error = "cannot write " + path; return false; }
    return true;
}

void aa_edge_offsets(std::span<const float> frame, std::span<const float> truth, std::uint32_t width, std::uint32_t height, std::vector<float>& out) {
    constexpr int kReach = 3;
    if (width < 9 || height < 9) return;
    const auto along = [&](std::size_t k, std::size_t step) {
        const auto at = [&](std::span<const float> v, int i) { return static_cast<double>(v[k + static_cast<std::size_t>(i + kReach) * step - static_cast<std::size_t>(kReach) * step]); };
        const double low = at(truth, -kReach), high = at(truth, kReach), contrast = high - low, sign = contrast < 0 ? -1.0 : 1.0;
        // a clean step in the truth: even on both sides, one way between them, its middle in this pixel
        if (std::fabs(contrast) < 40.0 || std::fabs(at(truth, -kReach + 1) - low) > 3.0 || std::fabs(at(truth, kReach - 1) - high) > 3.0) return;
        for (int i = -kReach; i < kReach; ++i) if (sign * (at(truth, i + 1) - at(truth, i)) < -1.5) return;
        const double middle = 0.5 * (low + high);
        if (sign * (at(truth, -1) - middle) >= 0 || sign * (at(truth, 1) - middle) < 0 || (sign * (at(truth, 0) - middle) >= 0) != (std::fabs(at(truth, 0) - middle) <= std::fabs(at(truth, -1) - middle))) return;
        double moved = 0;
        for (int i = -kReach; i <= kReach; ++i) moved += at(frame, i) - at(truth, i);
        out.push_back(static_cast<float>(std::min(std::fabs(moved / contrast), static_cast<double>(kReach))));
    };
    for (std::uint32_t y = kReach; y + kReach < height; ++y) for (std::uint32_t x = kReach; x + kReach < width; ++x) {
        const std::size_t k = static_cast<std::size_t>(y) * width + x;
        along(k, 1);
        along(k, width);
    }
}

void aa_line_contrast(std::span<const float> frame, std::span<const float> truth, std::uint32_t width, std::uint32_t height, double x0, double y0, double x1, double y1, std::vector<float>& out) {
    constexpr int kReach = 4;
    const bool flat = std::fabs(x1 - x0) >= std::fabs(y1 - y0);
    if ((flat && x1 < x0) || (!flat && y1 < y0)) { std::swap(x0, x1); std::swap(y0, y1); }
    const double span = flat ? x1 - x0 : y1 - y0;
    if (span < 2) return;
    const long limit = flat ? static_cast<long>(width) : static_cast<long>(height), across_limit = flat ? static_cast<long>(height) : static_cast<long>(width);
    const long first = std::max(0L, core::saturate_cast<long>(std::ceil(flat ? x0 : y0))), last = std::min(limit - 1, core::saturate_cast<long>(std::floor(flat ? x1 : y1)));
    for (long s = first; s <= last; ++s) {
        const double t = (static_cast<double>(s) + 0.5 - (flat ? x0 : y0)) / span;
        const long centre = core::saturate_cast<long>(std::floor(flat ? y0 + t * (y1 - y0) : x0 + t * (x1 - x0)));
        if (centre < kReach || centre + kReach >= across_limit) continue;
        const auto at = [&](std::span<const float> v, int i) {
            const std::size_t a = static_cast<std::size_t>(centre + i), b = static_cast<std::size_t>(s);
            return static_cast<double>(flat ? v[a * width + b] : v[b * width + a]);
        };
        // an even ground on both sides, then what the line takes from it
        const double left = at(truth, -kReach), right = at(truth, kReach);
        if (std::fabs(left - right) > 6.0 || std::fabs(at(truth, -kReach + 1) - left) > 3.0 || std::fabs(at(truth, kReach - 1) - right) > 3.0) continue;
        const double ground = 0.5 * (left + right);
        double wanted = 0, got = 0;
        for (int i = -kReach + 1; i < kReach; ++i) { wanted += at(truth, i) - ground; got += at(frame, i) - ground; }
        if (std::fabs(wanted) < 12.0) continue;
        out.push_back(static_cast<float>(std::clamp(got / wanted, -1.0, 3.0)));
    }
}

bool parse_aa_flight_method(std::string_view text, AaFlightMethod& out, std::string& error) {
    out = AaFlightMethod{};
    out.name = std::string(text);
    RenderSettings& s = out.settings;
    s.msaa = 1; s.aa_method = AaMethod::None; s.aa_sharpness = 0; s.render_scale = 1; s.mip_bias = kMipBiasAuto;
    s.anisotropic_filtering = assets::AnisotropicFiltering::ForceEnable;  // as the tiers medium and high
    const std::string_view base = text.substr(0, text.find(':'));
    if (base == "none") {}
    else if (base == "fxaa") s.aa_method = AaMethod::Fxaa;
    else if (base == "msaa2" || base == "msaa4") s.msaa = base == "msaa2" ? 2 : 4;
    else if (base == "temporal" || base == "temporal-low") {
        s.aa_method = AaMethod::Temporal;
        s.aa_temporal_quality = base == "temporal" ? AaTemporalQuality::High : AaTemporalQuality::Low;
    } else if (base.starts_with("fsr-") && parse_upscaler_mode(base.substr(4))) {
        s.upscaler = UpscalerBackend::Fsr;
        s.upscaler_mode = *parse_upscaler_mode(base.substr(4));
    } else if (base.starts_with("tier-")) {
        QualityRequest request;
        request.tier = base.substr(5);
        const QualityResolution tier = resolve_quality(request);
        if (!tier.issues.empty() || tier.tier != request.tier) { error = "no quality tier named " + std::string(request.tier); return false; }
        const RenderSettings& t = tier.settings;
        s.msaa = t.msaa; s.aa_method = t.aa_method; s.aa_temporal_quality = t.aa_temporal_quality; s.aa_sharpness = t.aa_method == AaMethod::Temporal ? t.aa_sharpness : 0;
        s.render_scale = t.render_scale; s.render_scale_filter = t.render_scale_filter; s.upscaler = t.upscaler; s.upscaler_mode = t.upscaler_mode; s.mip_bias = t.mip_bias;
        s.anisotropic_filtering = t.anisotropic_filtering;
    } else { error = "no anti-aliasing choice named " + std::string(base); return false; }
    std::string_view rest = text.substr(base.size());
    while (!rest.empty()) {
        rest.remove_prefix(1);
        const std::string_view field = rest.substr(0, rest.find(':'));
        rest.remove_prefix(field.size());
        const auto equals = field.find('=');
        const std::string_view key = field.substr(0, equals);
        const std::string value(equals == std::string_view::npos ? std::string_view{} : field.substr(equals + 1));
        char* end = nullptr;
        const float number = std::strtof(value.c_str(), &end);
        const bool numeric = !value.empty() && end == value.c_str() + value.size() && std::isfinite(number);
        if (key == "sharpness" && numeric && number >= 0 && number <= 1) s.aa_sharpness = number;
        else if (key == "scale" && numeric && number >= kRenderScaleMin && number <= 1) s.render_scale = number;
        else if (key == "bias" && value == "auto") s.mip_bias = kMipBiasAuto;
        else if (key == "bias" && numeric && number >= kMipBiasMin && number <= 0) s.mip_bias = number;
        else if (key == "filter" && (value == "bilinear" || value == "bicubic")) s.render_scale_filter = value == "bilinear" ? RenderScaleFilter::Bilinear : RenderScaleFilter::Bicubic;
        else { error = "the choice " + std::string(text) + " has a field \"" + std::string(field) + "\"; fields are sharpness=0..1, scale=0.5..1, bias=auto|-2..0, filter=bilinear|bicubic"; return false; }
    }
    return true;
}

bool measure_aa_flight(r::Device& device, const AaFlightRun& run, std::vector<AaFlightRow>& rows, std::string& error) {
    rows.clear();
    const std::uint32_t w = run.width, h = run.height;
    if (w < 64 || h < 64) { error = "the flight needs a frame of at least 64 x 64 pixels"; return false; }
    const std::size_t pixels = static_cast<std::size_t>(w) * h;
    RenderSettings plain;
    plain.msaa = 1; plain.aa_method = AaMethod::None; plain.mip_bias = 0; plain.render_scale = 1; plain.upscaler = UpscalerBackend::None;

    // the ground truth without the figure for every measured frame, and where the figure was but is no longer
    std::array<Luma, kMoving> truth, truth_figure;
    std::array<std::vector<std::uint8_t>, kMoving> outline;
    Luma truth_before, truth_rest;  // frame 56 and the frame at rest
    std::array<std::vector<std::uint8_t>, kMoving> left;
    std::vector<std::uint8_t> foliage_moving(pixels, 0), foliage_rest(pixels, 0);
    std::vector<AaScene::Line> lines;
    {
        Stage bare, walker, solid;
        if (!bare.start(device, run, plain, false, true, error) || !walker.start(device, run, plain, true, true, error) || !solid.start(device, run, plain, false, false, error)) return false;
        lines = bare.scene.lines;
        std::vector<std::vector<std::uint8_t>> covered;  // the figure's pixels, frame by frame from kFirst - kBefore
        const auto changed = [&](const std::vector<float>& a, const std::vector<float>& b, std::size_t i, float bound) {
            return std::fabs(a[i * 4] - b[i * 4]) > bound || std::fabs(a[i * 4 + 1] - b[i * 4 + 1]) > bound || std::fabs(a[i * 4 + 2] - b[i * 4 + 2]) > bound;
        };
        for (std::uint32_t f = 1; f <= kRest; ++f) {
            // a frame depends on its number alone: the frames nothing is read from are left out but for the first
            if (f > 1 && f < kFirst - kBefore) continue;
            if (f > kLast && f < kRest - 1) continue;
            if (!bare.frame(f, error)) return false;
            if (f <= kLast && f > 1) {
                if (!walker.frame(f, error)) return false;
                std::vector<std::uint8_t> mask(pixels, 0);
                for (std::size_t i = 0; i < pixels; ++i) mask[i] = changed(bare.px, walker.px, i, 0.0001f) ? 1 : 0;
                if (f >= kFirst) {
                    if (!walker.truth(truth_figure[f - kFirst], nullptr, error)) return false;
                    std::vector<std::uint8_t>& ring = outline[f - kFirst];
                    ring.assign(pixels, 0);
                    for (std::uint32_t y = 1; y + 1 < h; ++y) for (std::uint32_t x = 1; x + 1 < w; ++x) {
                        const std::size_t i = static_cast<std::size_t>(y) * w + x;
                        ring[i] = mask[i] != mask[i - 1] || mask[i] != mask[i + 1] || mask[i] != mask[i - w] || mask[i] != mask[i + w] ? 1 : 0;
                    }
                }
                covered.push_back(std::move(mask));
            }
            if (f == kLast || f == kRest) {
                if (!solid.frame(f, error)) return false;
                std::vector<std::uint8_t>& mask = f == kRest ? foliage_rest : foliage_moving;
                for (std::size_t i = 0; i < pixels; ++i) mask[i] = changed(bare.px, solid.px, i, 0.0001f) ? 1 : 0;
            }
            std::vector<double> colour;
            const bool shown = f == kLast || f == kRest;
            if (f == kFirst - 1 && !bare.truth(truth_before, nullptr, error)) return false;
            if (f >= kFirst && f <= kLast && !bare.truth(truth[f - kFirst], shown ? &colour : nullptr, error)) return false;
            if (f == kRest && !bare.truth(truth_rest, &colour, error)) return false;
            if (shown && !run.out.empty()) {
                std::vector<float> rgba(pixels * 4, 1.0f);
                for (std::size_t i = 0; i < pixels; ++i) for (std::size_t c = 0; c < 3; ++c) rgba[i * 4 + c] = static_cast<float>(colour[i * 3 + c]);
                if (!write_aa_frame(run.out, f == kRest ? "truth-rest" : "truth-motion", w, h, aa_reference_bytes(rgba), error)) return false;
            }
        }
        // covered at one of the eight frames before, and at neither this frame nor within a pixel of it
        for (std::uint32_t f = 0; f < kMoving; ++f) {
            const std::vector<std::uint8_t>& now = covered[f + kBefore];
            left[f].assign(pixels, 0);
            for (std::uint32_t y = 1; y + 1 < h; ++y) for (std::uint32_t x = 1; x + 1 < w; ++x) {
                const std::size_t i = static_cast<std::size_t>(y) * w + x;
                if (now[i] | now[i - 1] | now[i + 1] | now[i - w] | now[i + w]) continue;
                for (std::uint32_t k = 1; k <= kBefore && left[f][i] == 0; ++k) left[f][i] = covered[f + kBefore - k][i];
            }
        }
    }

    for (const AaFlightMethod& method : run.methods) {
        AaFlightRow row;
        row.name = method.name;
        Stage bare, walker;
        if (!bare.start(device, run, method.settings, false, true, error) || !walker.start(device, run, method.settings, true, true, error)) return false;
        std::vector<float> edges, points, trail, around;
        Luma luma, before, figure;
        double flicker = 0, sum_frame[2] = {0, 0}, sum_truth[2] = {0, 0}, off = 0;
        std::size_t flicker_pixels = 0;
        const auto lines_of = [&](const Luma& frame, const Luma& wanted, std::uint32_t f, std::vector<float>& out) {
            for (const AaScene::Line& l : lines) {
                double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
                if (project(f, l.a, w, h, x0, y0) && project(f, l.b, w, h, x1, y1)) aa_line_contrast(frame, wanted, w, h, x0, y0, x1, y1, out);
            }
        };
        const auto broken = [](const std::vector<float>& v) {
            return v.empty() ? -1.0 : static_cast<double>(std::count_if(v.begin(), v.end(), [](float c) { return c < 0.5f; })) / static_cast<double>(v.size());
        };
        for (std::uint32_t f = 1; f <= kRest; ++f) {
            if (!bare.frame(f, error)) return false;
            if (f <= kLast && !walker.frame(f, error)) return false;
            if (f == 1) {
                row.mip_bias = bare.renderer->stats().texture_lod_bias;
                const RenderStats& st = bare.renderer->stats();
                if (method.settings.upscaler != UpscalerBackend::None && bare.renderer->upscaler_status().active != method.settings.upscaler) row.refused = bare.renderer->upscaler_status().reason;
                else if (method.settings.upscaler == UpscalerBackend::None && st.aa_method != static_cast<std::uint32_t>(method.settings.aa_method)) row.refused = std::string(feature_refusal(device.capabilities(), "aa.method"));
                if (!row.refused.empty()) break;
            }
            if (f == kFirst - 1) to_luma(bare.px, before);
            if (f >= kFirst && f <= kLast) {
                const std::uint32_t n = f - kFirst;
                to_luma(bare.px, luma);
                to_luma(walker.px, figure);
                aa_edge_offsets(luma, truth[n], w, h, edges);
                lines_of(luma, truth[n], f, points);
                for (std::size_t i = 0; i < pixels; ++i) if (left[n][i] != 0) trail.push_back(std::fabs(figure[i] - luma[i]));
                for (std::size_t i = 0; i < pixels; ++i) if (outline[n][i] != 0) around.push_back(std::fabs(figure[i] - truth_figure[n][i]));
                const Luma& truth_previous = n == 0 ? truth_before : truth[n - 1];
                for (std::size_t i = 0; i < pixels; ++i) {
                    if (foliage_moving[i] == 0) continue;
                    flicker += static_cast<double>(std::fabs((luma[i] - truth[n][i]) - (before[i] - truth_previous[i])));
                    ++flicker_pixels;
                }
                if (f == kLast) for (int k = 0; k < 2; ++k) (k == 0 ? row.sharp_foliage : row.sharp_solid) = sharpness_over(luma, truth[n], w, h, foliage_moving, k == 0, sum_frame[k], sum_truth[k]);
                off += difference(luma, truth[n]);
                before = luma;
                if (f == kLast && !write_aa_frame(run.out, method.name + "-motion", w, h, aa_reference_bytes(walker.px), error)) return false;
            }
            if (f == kRest - 1) to_luma(bare.px, before);
            if (f == kRest) {
                to_luma(bare.px, luma);
                std::vector<float> still_edges, still_points;
                aa_edge_offsets(luma, truth_rest, w, h, still_edges);
                lines_of(luma, truth_rest, f, still_points);
                row.edge_rest_p95 = percentile(still_edges, 0.95);
                row.line_rest_broken = broken(still_points);
                row.line_rest_p5 = percentile(still_points, 0.05);
                row.flicker_rest = difference(luma, before);
                double a[2] = {0, 0}, b[2] = {0, 0};
                row.sharp_rest_foliage = sharpness_over(luma, truth_rest, w, h, foliage_rest, true, a[0], b[0]);
                row.sharp_rest_solid = sharpness_over(luma, truth_rest, w, h, foliage_rest, false, a[1], b[1]);
                row.error_rest = difference(luma, truth_rest);
                if (!write_aa_frame(run.out, method.name + "-rest", w, h, aa_reference_bytes(bare.px), error)) return false;
            }
        }
        if (row.refused.empty()) {
            row.edges = edges.size(); row.line_points = points.size(); row.trail_pixels = trail.size();
            row.edge_mean = mean(edges); row.edge_p95 = percentile(edges, 0.95);
            row.line_broken = broken(points); row.line_p5 = percentile(points, 0.05);
            row.figure_edge = mean(around);
            row.trail_mean = mean(trail); row.trail_p95 = percentile(trail, 0.95);
            row.flicker_foliage = flicker_pixels == 0 ? -1 : flicker / static_cast<double>(flicker_pixels);
            row.error_motion = off / static_cast<double>(kMoving);
        }
        rows.push_back(std::move(row));
    }
    return true;
}

namespace {
struct Column { const char* name; const char* title; double AaFlightRow::* value; };
constexpr Column kColumns[] = {
    {"edge_mean", "edge", &AaFlightRow::edge_mean}, {"edge_p95", "edge95", &AaFlightRow::edge_p95}, {"edge_rest_p95", "rest95", &AaFlightRow::edge_rest_p95},
    {"line_p5", "line5", &AaFlightRow::line_p5}, {"line_broken", "broken", &AaFlightRow::line_broken}, {"line_rest_p5", "rest5", &AaFlightRow::line_rest_p5}, {"line_rest_broken", "restbr", &AaFlightRow::line_rest_broken},
    {"trail_mean", "trail", &AaFlightRow::trail_mean}, {"trail_p95", "trail95", &AaFlightRow::trail_p95}, {"figure_edge", "figure", &AaFlightRow::figure_edge},
    {"flicker_foliage", "flick", &AaFlightRow::flicker_foliage}, {"flicker_rest", "rest", &AaFlightRow::flicker_rest},
    {"sharp_foliage", "leaf", &AaFlightRow::sharp_foliage}, {"sharp_solid", "solid", &AaFlightRow::sharp_solid},
    {"sharp_rest_foliage", "leafr", &AaFlightRow::sharp_rest_foliage}, {"sharp_rest_solid", "solidr", &AaFlightRow::sharp_rest_solid},
    {"error_motion", "E", &AaFlightRow::error_motion}, {"error_rest", "Erest", &AaFlightRow::error_rest},
};
}  // namespace

int cmd_aa_flight(std::span<const std::string_view> args) {
    AaFlightRun run;
    std::string_view list = kAaFlightMethods;
    bool json = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        if (args[i] == "--methods" && has) list = args[++i];
        else if (args[i] == "--out" && has) run.out = std::string(args[++i]);
        else if (args[i] == "--json") json = true;
        else if (args[i] == "--size" && has) {
            unsigned w = 0, h = 0;
            if (std::sscanf(std::string(args[++i]).c_str(), "%ux%u", &w, &h) != 2 || w < 64 || h < 64 || w > 8192 || h > 8192) { std::printf("--size takes WxH from 64x64 to 8192x8192\n"); return 2; }
            run.width = w; run.height = h;
        } else {
            std::printf("usage: jage aa flight [--methods <choice,..>] [--size WxH] [--out <directory>] [--json]\n"
                        "choices: none, fxaa, msaa2, msaa4, temporal, temporal-low, fsr-<mode>, tier-<tier>, each with fields behind colons:\n"
                        "  sharpness=0..1, scale=0.5..1, bias=auto|-2..0, filter=bilinear|bicubic (temporal:sharpness=0.15:scale=0.75)\n");
            return args[i] == "--help" ? 0 : 2;
        }
    }
    std::string error;
    while (!list.empty()) {
        const std::string_view one = list.substr(0, list.find(','));
        list.remove_prefix(std::min(list.size(), one.size() + 1));
        AaFlightMethod m;
        if (!parse_aa_flight_method(one, m, error)) { std::printf("aa flight: %s\n", error.c_str()); return 2; }
        run.methods.push_back(std::move(m));
    }
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("aa: a native graphics device is required\n"); return 1; }
    const jobs::ScopedStart pool;
    std::vector<AaFlightRow> rows;
    if (!measure_aa_flight(*dev, run, rows, error)) { std::printf("aa flight: %s\n", error.c_str()); return 1; }
    if (json) {
        core::json::Array list_out;
        for (const AaFlightRow& row : rows) {
            core::json::Object o;
            o.emplace_back("choice", core::json::Value(row.name));
            if (!row.refused.empty()) o.emplace_back("refused", core::json::Value(row.refused));
            o.emplace_back("mip_bias", core::json::Value(static_cast<double>(row.mip_bias)));
            for (const Column& c : kColumns) o.emplace_back(c.name, core::json::Value(row.*c.value));
            o.emplace_back("edges", core::json::Value(static_cast<std::int64_t>(row.edges)));
            o.emplace_back("line_points", core::json::Value(static_cast<std::int64_t>(row.line_points)));
            o.emplace_back("trail_pixels", core::json::Value(static_cast<std::int64_t>(row.trail_pixels)));
            list_out.push_back(core::json::Value(std::move(o)));
        }
        core::json::Object o;
        o.emplace_back("width", core::json::Value(static_cast<std::int64_t>(run.width)));
        o.emplace_back("height", core::json::Value(static_cast<std::int64_t>(run.height)));
        o.emplace_back("rows", core::json::Value(std::move(list_out)));
        core::command_result(core::json::write(core::json::Value(std::move(o))) + "\n");
        return 0;
    }
    std::printf("aa flight at %ux%u, frames %u to %u in motion and frame %u at rest (manual 15)\n%-44s %6s", run.width, run.height, kFirst, kLast, kRest, "choice", "bias");
    for (const Column& c : kColumns) std::printf(" %7s", c.title);
    std::printf("\n");
    for (const AaFlightRow& row : rows) {
        if (!row.refused.empty()) { std::printf("%-44s refused: %s\n", row.name.c_str(), row.refused.c_str()); continue; }
        std::printf("%-44s %6.2f", row.name.c_str(), static_cast<double>(row.mip_bias));
        for (const Column& c : kColumns) std::printf(" %7.3f", row.*c.value);
        std::printf("\n");
    }
    if (!rows.empty()) std::printf("%llu edge pixels, %llu line points, %llu pixels behind the figure\n", static_cast<unsigned long long>(rows[0].edges), static_cast<unsigned long long>(rows[0].line_points), static_cast<unsigned long long>(rows[0].trail_pixels));
    return 0;
}

// The flight small: the temporal method's edges lie nearer the truth's than a frame's without it, and nothing is left behind the figure.
bool probe_aa_flight() {
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null || !temporal_capable(dev->capabilities())) return true;
    const bool own_jobs = !jobs::started();
    if (own_jobs) jobs::start();
    struct JobsStop { bool on; ~JobsStop() { if (on && jobs::started()) jobs::stop(); } } jobs_stop{own_jobs};
    AaFlightRun run;
    run.width = 320; run.height = 180;
    std::string error;
    std::vector<AaFlightRow> rows;
    for (const std::string_view name : {"none", "temporal"}) {
        AaFlightMethod m;
        if (!parse_aa_flight_method(name, m, error)) return probe_failed("renderer/aa-flight", error);
        run.methods.push_back(std::move(m));
    }
    if (!measure_aa_flight(*dev, run, rows, error)) return probe_failed("renderer/aa-flight", error);
    if (rows[0].edges < 100 || !(rows[1].edge_p95 < rows[0].edge_p95)) return probe_failed("renderer/aa-flight", "the temporal method's edges lie " + std::to_string(rows[1].edge_p95) + " pixels off, without it " + std::to_string(rows[0].edge_p95));
    if (!(rows[1].trail_mean < 6.0)) return probe_failed("renderer/aa-flight", "the figure leaves " + std::to_string(rows[1].trail_mean) + " levels behind it");
    return true;
}

}  // namespace jage::renderer

JAGE_TEST_SCENE_PROBE("aa-flight", "renderer", &jage::renderer::probe_aa_flight);
