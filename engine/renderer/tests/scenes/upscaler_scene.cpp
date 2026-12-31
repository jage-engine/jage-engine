#include "jage/core/command_part.hpp"
#include "upscaler_info.hpp"
// source: own, manual 15 "Upscalers"

// The upscaler command and test-scene probe share these measurements.
#include "jage/renderer/upscaler_scene.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>

#include "jage/assets/image.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/perceptual.hpp"
#include "jage/rhi/rhi.hpp"
#include "probe_failure.hpp"

namespace jage::renderer {

namespace r = rhi;

namespace {

float comparison_scale(const UpscalerRun& run) {
    return run.scale != 0 ? run.scale : upscaler_scale(run.backend == UpscalerBackend::None ? UpscalerBackend::Fsr : run.backend, run.mode);
}

struct Run {
    std::unique_ptr<Renderer> renderer;
    std::unique_ptr<ecs::World> world;
    AaScene scene;
    RenderSettings settings;
    bool start(r::Device& device, const UpscalerRun& run, std::string& error) {
        renderer = std::make_unique<Renderer>(device);
        if (!renderer->init(error)) return false;
        world = std::make_unique<ecs::World>();
        settings = aa_scene_settings(run.width, run.height);
        return build_aa_scene(*renderer, *world, run.kind, AaSceneOptions{}, run.width, run.height, scene, error);
    }
    bool frame(std::uint32_t f, std::vector<float>& out, std::string& error) {
        step_aa_scene(*world, scene, f);
        draw_aa_scene(*renderer, scene);
        return renderer->render_to_float(*world, settings, out, error);
    }
};

std::vector<std::uint8_t> display_bytes(std::span<const float> frame) { return aa_reference_bytes(frame); }

std::vector<std::uint8_t> truth_bytes(std::span<const double> truth) {
    std::vector<std::uint8_t> out(truth.size() / 3 * 4, 255);
    for (std::size_t i = 0; i < truth.size() / 3; ++i)
        for (std::size_t c = 0; c < 3; ++c) out[i * 4 + c] = core::saturate_cast<std::uint8_t>(std::round(truth[i * 3 + c]));
    return out;
}

bool write_png(const std::string& path, std::vector<std::uint8_t> rgba, std::uint32_t w, std::uint32_t h) {
    assets::Image img;
    img.width = w; img.height = h;
    img.pixels = std::move(rgba);
    for (std::size_t i = 3; i < img.pixels.size(); i += 4) img.pixels[i] = 255;
    return platform::write_file(path, assets::encode_png(img));
}

}  // namespace

bool measure_upscaler_scene(r::Device& device, const UpscalerRun& run, UpscalerMeasure& out, std::string& error) {
    out = UpscalerMeasure{};
    if (run.scale != 0 && (run.backend != UpscalerBackend::Fsr || !(run.scale >= 0.5f && run.scale <= 1.0f))) {
        error = "an explicit render scale needs FSR and a scale from 0.5 to 1";
        return false;
    }
    if (const std::uint32_t least = aa_scene_least_width(run.kind, run.height); run.width < least) {
        error = "the " + std::string(aa_scene_kind_name(run.kind)) + " scene needs a frame at least " + std::to_string(least) + " pixels wide";
        return false;
    }
    if (run.kind == AaSceneKind::Particles) { error = "the particles scene measures sprite contributions, not an upscale: take still, edge, pan or character"; return false; }
    const std::uint32_t w = run.width, h = run.height, last = std::max(1u, run.frames);
    const AaRect whole{0, 0, w, h};
    std::vector<float> px;
    {
        // the display size without anti-aliasing, and the 16-sample ground truth of the last frame
        Run native;
        if (!native.start(device, run, error)) return false;
        for (std::uint32_t f = 1; f <= last; ++f) if (!native.frame(f, px, error)) return false;
        const std::size_t pixels = static_cast<std::size_t>(w) * h;
        std::vector<double> sum(pixels * 3, 0.0);
        std::vector<float> sample;
        RenderSettings s = native.settings;
        s.reference_offset = true;
        for (int j = 0; j < 4; ++j) for (int i = 0; i < 4; ++i) {
            s.reference_offset_pixels[0] = (static_cast<float>(i) + 0.5f) / 4.0f - 0.5f;
            s.reference_offset_pixels[1] = (static_cast<float>(j) + 0.5f) / 4.0f - 0.5f;
            draw_aa_scene(*native.renderer, native.scene);
            if (!native.renderer->render_to_float(*native.world, s, sample, error)) return false;
            for (std::size_t k = 0; k < pixels; ++k) for (std::size_t c = 0; c < 3; ++c) sum[k * 3 + c] += std::clamp(static_cast<double>(sample[k * 4 + c]), 0.0, 1.0);
        }
        out.truth.resize(pixels * 3);
        for (std::size_t k = 0; k < sum.size(); ++k) out.truth[k] = aa_level(sum[k] / 16.0);
        out.e_native = aa_error(px, out.truth, w, whole);
        out.native = std::move(px);
    }
    const std::vector<std::uint8_t> truth8 = truth_bytes(out.truth);
    {
        // the bicubic upscale at the render size the mode sets
        Run bicubic;
        if (!bicubic.start(device, run, error)) return false;
        bicubic.settings.render_scale = comparison_scale(run);
        bicubic.settings.render_scale_filter = RenderScaleFilter::Bicubic;
        for (std::uint32_t f = 1; f <= last; ++f) if (!bicubic.frame(f, px, error)) return false;
        out.bicubic = px;
        out.e_bicubic = aa_error(px, out.truth, w, whole);
        out.mssim_bicubic = perceptual_difference(display_bytes(px), truth8, w, h).mssim;
    }
    Run up;
    if (!up.start(device, run, error)) return false;
    up.settings.upscaler = run.backend;
    up.settings.upscaler_mode = run.mode;
    up.settings.reference_fsr_scale = run.scale;
    up.settings.aa_sharpness = run.sharpness;
    for (std::uint32_t f = 1; f <= last; ++f) {
        if (f == run.cut) up.renderer->cut_camera();
        if (!up.frame(f, px, error)) return false;
        if (up.renderer->upscaler_status().reset) out.reset_frames.push_back(f);
    }
    out.status = up.renderer->upscaler_status();
    out.frame = px;
    out.e = aa_error(px, out.truth, w, whole);
    out.mssim = perceptual_difference(display_bytes(px), truth8, w, h).mssim;
    return true;
}

std::string upscaler_reference_name(UpscalerBackend backend, r::Backend device_backend) {
    return "upscaler-" + std::string(upscaler_name(backend)) + std::string(r::reference_suffix(device_backend)) + ".rgba";
}

int cmd_render_upscaler(std::span<const std::string_view> args) {
    UpscalerRun run;
    run.width = 1280; run.height = 800;
    std::optional<AaSceneKind> scene;
    std::vector<UpscalerMode> modes;
    std::string out_dir;
    bool json = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const bool has = i + 1 < args.size();
        const std::string next = has ? std::string(args[i + 1]) : std::string();
        if (args[i] == "--backend" && has) {
            const std::optional<UpscalerBackend> b = parse_upscaler(next);
            if (!b) { std::printf("--backend takes none, fsr or xess\n"); return 2; }
            run.backend = *b; ++i;
        } else if (args[i] == "--mode" && has) {
            if (next == "all") modes = {UpscalerMode::Quality, UpscalerMode::Balanced, UpscalerMode::Performance, UpscalerMode::UltraPerformance, UpscalerMode::NativeAa};
            else if (const std::optional<UpscalerMode> m = parse_upscaler_mode(next)) modes = {*m};
            else { std::printf("--mode takes native_aa, quality, balanced, performance, ultra_performance or all\n"); return 2; }
            ++i;
        } else if (args[i] == "--size" && has) {
            unsigned w = 0, h = 0;
            if (std::sscanf(next.c_str(), "%ux%u", &w, &h) != 2 || w < 16 || h < 16 || w > 16384 || h > 16384) { std::printf("--size takes WxH from 16x16 to 16384x16384\n"); return 2; }
            run.width = w; run.height = h; ++i;
        } else if (args[i] == "--scene" && has) {
            AaSceneKind k{};
            if (!parse_aa_scene_kind(next, k) || k == AaSceneKind::Particles) { std::printf("--scene takes still, edge, pan or character\n"); return 2; }
            scene = k; ++i;
        } else if (args[i] == "--frames" && has) {
            const long n = std::strtol(next.c_str(), nullptr, 10);
            if (n < 1 || n > 4096) { std::printf("--frames takes 1 to 4096\n"); return 2; }
            run.frames = static_cast<std::uint32_t>(n); ++i;
        } else if (args[i] == "--cut" && has) {
            run.cut = static_cast<std::uint32_t>(std::strtoul(next.c_str(), nullptr, 10)); ++i;
        } else if (args[i] == "--scale" && has) {
            char* end = nullptr;
            run.scale = std::strtof(next.c_str(), &end);
            if (end != next.c_str() + next.size() || !(run.scale >= 0.5f && run.scale <= 1.0f)) {
                std::printf("--scale takes a number from 0.5 to 1\n");
                return 2;
            }
            ++i;
        } else if (args[i] == "--sharpness" && has) {
            float v = -1;
            if (std::sscanf(next.c_str(), "%f", &v) != 1 || v < 0.0f || v > 1.0f) { std::printf("--sharpness takes 0 to 1\n"); return 2; }
            run.sharpness = v; ++i;
        } else if (args[i] == "--out" && has) { out_dir = next; ++i; }
        else if (args[i] == "--json") json = true;
        else { std::printf("unknown option %s\n", std::string(args[i]).c_str()); return 2; }
    }
    if (run.scale != 0 && (!scene || !modes.empty() || run.backend != UpscalerBackend::Fsr)) {
        std::printf("--scale needs an FSR scene without --mode\n");
        return 2;
    }
    if (modes.empty()) modes = {UpscalerMode::Quality};
    r::DeviceDesc dd;
    dd.name = "jage-render-upscaler";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev) { std::printf("render upscaler: no device\n"); return 1; }
    const r::Capabilities& caps = dev->capabilities();
    if (!scene || !json) describe_upscalers(caps, run.backend, modes.front(), run.width, run.height, json);
    if (!scene) return 0;
    if (caps.backend == r::Backend::Null) { std::printf("render upscaler: a native graphics device is required\n"); return 1; }
    run.kind = *scene;
    const jobs::ScopedStart pool;
    if (!out_dir.empty() && !platform::create_directories(out_dir)) { std::printf("render upscaler: cannot create %s\n", out_dir.c_str()); return 1; }
    for (const UpscalerMode m : modes) {
        run.mode = m;
        UpscalerMeasure measure;
        std::string error;
        if (!measure_upscaler_scene(*dev, run, measure, error)) { std::printf("render upscaler: %s\n", error.c_str()); return 1; }
        const std::string label = run.scale != 0 ? "scale-" + std::to_string(run.scale) : std::string(upscaler_mode_name(m));
        const std::string stem = std::string(aa_scene_kind_name(run.kind)) + "-" + std::to_string(run.width) + "x" + std::to_string(run.height) + "-" + std::string(upscaler_name(run.backend)) + "-" + label;
        if (!out_dir.empty()) {
            Run taa;
            if (!taa.start(*dev, run, error)) { std::printf("render upscaler: %s\n", error.c_str()); return 1; }
            taa.settings.aa_method = AaMethod::Temporal;
            taa.settings.aa_sharpness = run.sharpness;
            taa.settings.render_scale = comparison_scale(run);
            taa.settings.render_scale_filter = RenderScaleFilter::Bicubic;
            std::vector<float> temporal;
            for (std::uint32_t f = 1; f <= std::max(1u, run.frames); ++f) {
                if (f == run.cut) taa.renderer->cut_camera();
                if (!taa.frame(f, temporal, error)) { std::printf("render upscaler: %s\n", error.c_str()); return 1; }
            }
            const bool ok = write_png(platform::join(out_dir, stem + "-temporal.png"), display_bytes(temporal), run.width, run.height) &&
                            write_png(platform::join(out_dir, stem + ".png"), display_bytes(measure.frame), run.width, run.height) &&
                            write_png(platform::join(out_dir, stem + "-native.png"), display_bytes(measure.native), run.width, run.height) &&
                            write_png(platform::join(out_dir, stem + "-bicubic.png"), display_bytes(measure.bicubic), run.width, run.height) &&
                            write_png(platform::join(out_dir, std::string(aa_scene_kind_name(run.kind)) + "-" + std::to_string(run.width) + "x" + std::to_string(run.height) + "-truth.png"), truth_bytes(measure.truth), run.width, run.height);
            if (!ok) { std::printf("render upscaler: cannot write into %s\n", out_dir.c_str()); return 1; }
        }
        if (json) {
            using core::json::Value;
            core::json::Object o;
            o.emplace_back("scene", Value(aa_scene_kind_name(run.kind)));
            Value status;
            core::json::ParseError parse_error;
            if (!core::json::parse(upscaler_status_json(measure.status), status, parse_error)) status = Value();
            o.emplace_back("status", std::move(status));
            o.emplace_back("e", Value(measure.e));
            o.emplace_back("e_bicubic", Value(measure.e_bicubic));
            o.emplace_back("e_native", Value(measure.e_native));
            o.emplace_back("mssim", Value(measure.mssim));
            o.emplace_back("mssim_bicubic", Value(measure.mssim_bicubic));
            o.emplace_back("resets", Value(static_cast<std::int64_t>(measure.reset_frames.size())));
            std::printf("%s", core::json::write_line(Value(std::move(o))).c_str());
        } else {
            const UpscalerStatus& s = measure.status;
            std::printf("%s %s: %s runs at %ux%u to %ux%u; E %.3f (bicubic %.3f, native without anti-aliasing %.3f) levels, mean SSIM %.4f (bicubic %.4f), %zu resets, %llu bytes%s%s\n",
                        std::string(aa_scene_kind_name(run.kind)).c_str(), label.c_str(), std::string(upscaler_name(s.active)).c_str(), s.render_width, s.render_height,
                        s.display_width, s.display_height, measure.e, measure.e_bicubic, measure.e_native, measure.mssim, measure.mssim_bicubic, measure.reset_frames.size(),
                        static_cast<unsigned long long>(s.bytes), s.reason.empty() ? "" : "; ", s.reason.c_str());
        }
    }
    return 0;
}

// Check the cut and compare FSR with bicubic against 16 samples.
bool probe_upscaler() {
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return true;
    std::string reason;
    const UpscalerBackend runs = resolve_upscaler(dev->capabilities(), UpscalerBackend::Xess, reason);
    if (runs != UpscalerBackend::Xess && reason.empty()) return probe_failed("renderer/upscaler", "XeSS fell back without a reason");
    if (upscaler_refusal(dev->capabilities(), UpscalerBackend::Fsr).empty() == false || !temporal_capable(dev->capabilities())) return true;
    const bool own_jobs = !jobs::started();
    if (own_jobs) jobs::start();
    struct JobsStop { bool on; ~JobsStop() { if (on && jobs::started()) jobs::stop(); } } jobs_stop{own_jobs};
    UpscalerRun run;
    run.frames = 16;
    run.cut = 9;
    UpscalerMeasure m;
    std::string error;
    if (!measure_upscaler_scene(*dev, run, m, error)) return probe_failed("renderer/upscaler", error);
    if (m.status.active != UpscalerBackend::Fsr) return probe_failed("renderer/upscaler", "FSR did not run: " + m.status.reason);
    if (m.reset_frames != std::vector<std::uint32_t>{1, 9}) return probe_failed("renderer/upscaler", "the history reset on frames other than the first and the cut");
    if (!(m.mssim > m.mssim_bicubic)) return probe_failed("renderer/upscaler", "FSR's frame has a mean SSIM of " + std::to_string(m.mssim) + " against the supersampled picture, the bicubic upscale " + std::to_string(m.mssim_bicubic));
    return true;
}

}  // namespace jage::renderer

JAGE_TEST_SCENE_PROBE("upscaler", "renderer", &jage::renderer::probe_upscaler);

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"render", "upscaler", "[--scene still|edge|pan|character] [--frames N] [--cut N] [--scale S] [--sharpness S] [--out <dir>]", &jage::renderer::cmd_render_upscaler, {.values = "scene cut scale"}});
