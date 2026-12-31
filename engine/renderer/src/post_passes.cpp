// source: yin2014, w3c2026, own, manual 15 "Post-processing volume stack"

// The post-processing passes as render graph passes; every input is declared as a read for Metal hazard ordering.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "jage/core/profiler.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/renderer.hpp"
#include "depth_of_field.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
constexpr float kPi = 3.14159265f;

struct GradingParams {
    float lut[4], color_balance[4], hue_sat_con[4], color_filter[4];
    float mixer_red[4], mixer_green[4], mixer_blue[4];
    float shadows[4], midtones[4], highlights[4], sha_hi_limits[4];
    float lift[4], gamma[4], gain[4];
    float split_shadows[4], split_highlights[4];
    float filmic_abcd[4], filmic_ef_w_bias[4];
};
static_assert(sizeof(GradingParams) == 18 * 16, "GradingParams layout");
struct UberParams { float lut[4], user_lut[4], flags[4], bloom[4], bloom_size[4], dirt[4], vignette1[4], vignette2[4], distortion1[4], distortion2[4], grain[4], filmic_abcd[4], filmic_ef_w_bias[4]; };
static_assert(sizeof(UberParams) == 13 * 16, "UberParams layout");
// the Filmic tonemapper's parameters as post_common.slang's filmic_tonemap reads them
void filmic_parameters(const Tonemapping& t, float* abcd, float* ef_w_bias) {
    abcd[0] = t.shoulder_strength.value; abcd[1] = t.linear_strength.value; abcd[2] = t.linear_angle.value; abcd[3] = t.toe_strength.value;
    ef_w_bias[0] = t.toe_numerator.value; ef_w_bias[1] = t.toe_denominator.value; ef_w_bias[2] = t.white_point.value; ef_w_bias[3] = t.exposure_bias.value;
}

// CAT02 gains relative to the daylight white at the centre of the controls.
// source: moroney2002, w3c2026, own, manual 15 "Grading strip"
void lms_coefficients(float temperature, float tint, float* out) {
    constexpr float cat[3][3] = {{0.7328f, 0.4296f, -0.1624f}, {-0.7036f, 1.6975f, 0.0061f}, {0.0030f, 0.0136f, 0.9834f}};
    constexpr float centre = 0.3127f;
    const auto daylight = [](float x) { return (2.87f - 3 * x) * x - 0.275f; };
    const auto travel = [](float dial) { return std::clamp(dial / 100, -1.0f, 1.0f) / 16; };
    const float x = centre - travel(temperature);
    const float slope = 2.87f - 6 * x;
    const float dy = travel(tint) / std::sqrt(1 + slope * slope);
    for (int i = 0; i < 3; ++i) {
        const auto cone = [&](float u, float v) { return (cat[i][0] * u + cat[i][1] * v + cat[i][2] * (1 - u - v)) / v; };
        out[i] = cone(centre, daylight(centre)) / cone(x - slope * dy, daylight(x) + dy);
    }
}
// source: selan2012
float luminance(float r, float g, float b) { return 0.2126729f * r + 0.7151522f * g + 0.0721750f * b; }

// The three colour axes share one stop of travel about the neutral wheel.
// source: own, manual 15 "Grading strip"
std::array<float, 3> wheel_stops(const schema::Vec4& v) {
    const float mean = (v.x + v.y + v.z) / 3;
    const auto stops = [&](float channel) { return std::clamp(channel - mean + v.w, -1.0f, 1.0f); };
    return {stops(v.x), stops(v.y), stops(v.z)};
}
// Map lift, gamma and gain to the offset, power and slope of the ASC CDL.
// source: brendel2017, own, manual 15 "Grading strip"
void prepare_lgg(const schema::Vec4& in_lift, const schema::Vec4& in_gamma, const schema::Vec4& in_gain, float* lift, float* gamma, float* gain) {
    const auto offsets = wheel_stops(in_lift), powers = wheel_stops(in_gamma), slopes = wheel_stops(in_gain);
    for (std::size_t i = 0; i < 3; ++i) {
        lift[i] = 0.18f * offsets[i];
        gamma[i] = std::exp2(-powers[i]);
        gain[i] = std::exp2(slopes[i]);
    }
}
// source: own, manual 15 "Grading strip"
void smh_prepare(const schema::Vec4& v, float* out) {
    const auto stops = wheel_stops(v);
    for (std::size_t i = 0; i < 3; ++i) out[i] = std::exp2(stops[i]);
}

// Map the buffer's fractional index to an inclusive interval. Hue closes the turn at red.
// source: own, manual 15 "Grading strip"
float texture_curve_sample(const Curve& c, int which, float index_fraction) {
    const float t = index_fraction * 128 / 127;
    if (c.keys.empty()) return which < 4 ? t : 0.5f;
    if ((which != 4 && which != 5) || c.keys.size() == 1) return c.evaluate(t);
    const float hue = t == 1 ? 0 : t;
    const CurveKey& first = c.keys.front();
    const CurveKey& last = c.keys.back();
    if (hue >= first.time && hue <= last.time) return c.evaluate(hue);
    const float gap = (1 - last.time) + first.time;
    if (gap <= 0) return first.value;
    const float u = (hue < first.time ? (1 - last.time) + hue : hue - last.time) / gap;
    return std::lerp(last.value, first.value, u * u * (3 - 2 * u));
}
float srgb_to_linear(float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }
float gamma_to_linear(float v) { return srgb_to_linear(v); }

// source: own, manual 15 "Post-processing volume stack"
constexpr float grain_quarters(FilmGrainType type) {
    return 4.0f + static_cast<float>(type);
}
static_assert(grain_quarters(FilmGrainType::Thin1) == 4 && grain_quarters(FilmGrainType::Medium1) == 6 && grain_quarters(FilmGrainType::Large02) == 13);

// source: own, manual 15 "Post-processing volume stack"
constexpr std::uint32_t bloom_levels(std::uint32_t width, std::uint32_t height, int requested) {
    // Keep the first level and halve while a five-texel span and two rows fit.
    const auto footprints = std::min(std::max(width, height) / 5u, std::min(width, height) / 2u);
    const int available = std::max(1, static_cast<int>(std::bit_width(footprints)));
    return static_cast<std::uint32_t>(std::clamp(requested, 1, available));
}
static_assert(bloom_levels(160, 90, 8) == 6 && bloom_levels(9, 64, 6) == 3 && bloom_levels(1, 1, 0) == 1);
}  // namespace

namespace {
struct PostDef { const char* name; const char* file; const char* fs; r::Format format; };
constexpr PostDef kPostDefs[] = {
    {"bloom_prefilter", "post_bloom.slang", "fsPrefilter", r::Format::RGBA16Float}, {"bloom_blur_h", "post_bloom.slang", "fsBlurH", r::Format::RGBA16Float}, {"bloom_blur_v", "post_bloom.slang", "fsBlurV", r::Format::RGBA16Float}, {"bloom_up", "post_bloom.slang", "fsUpsample", r::Format::RGBA16Float}, {"bloom_kawase", "post_bloom.slang", "fsKawase", r::Format::RGBA16Float}, {"bloom_dual_down", "post_bloom.slang", "fsDualDownsample", r::Format::RGBA16Float}, {"bloom_dual_up", "post_bloom.slang", "fsDualUpsample", r::Format::RGBA16Float}, {"panini", "post_panini.slang", "fsMain", r::Format::RGBA16Float}, {"flare_prefilter", "post_lens_flare.slang", "fsPrefilter", r::Format::RGBA16Float}, {"flare_down", "post_lens_flare.slang", "fsDownsample", r::Format::RGBA16Float}, {"flare_up", "post_lens_flare.slang", "fsUpsample", r::Format::RGBA16Float}, {"flare_composition", "post_lens_flare.slang", "fsComposition", r::Format::RGBA16Float}, {"flare_write", "post_lens_flare.slang", "fsWrite", r::Format::RGBA16Float},
    {"lut", "post_lut.slang", "fsMain", r::Format::RGBA16Float}, {"uber", "post_uber.slang", "fsMain", r::Format::RGBA16Float},
    {"dof_coc", "post_dof.slang", "fsCoc", r::Format::RGBA16Float}, {"dof_h", "post_dof.slang", "fsBlurH", r::Format::RGBA16Float}, {"dof_v", "post_dof.slang", "fsBlurV", r::Format::RGBA16Float}, {"dof_half", "post_dof.slang", "fsHalf", r::Format::RGBA16Float}, {"dof_bokeh", "post_dof.slang", "fsBokeh", r::Format::RGBA16Float}, {"dof_composite", "post_dof.slang", "fsComposite", r::Format::RGBA16Float},
    {"motion", "post_motion.slang", "fsMain", r::Format::RGBA16Float}, {"fxaa", "post_fxaa.slang", "fsMain", r::Format::RGBA16Float}, {"motion_view", "temporal.slang", "fsMotionView", r::Format::RGBA16Float}, {"reactive_view", "temporal.slang", "fsReactiveView", r::Format::RGBA16Float},
    {"exposure_debug", "post_exposure.slang", "fsDebug", r::Format::RGBA16Float}};
}  // namespace

void Renderer::collect_post_init_shaders(std::vector<shaders::CompileRequest>& out) const {
    const std::source_location where = std::source_location::current();
    const bool hdr_ok = device_.capabilities().hdr_targets && device_.supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled);
    if (hdr_ok) {
        for (const PostDef& d : kPostDefs) {
            out.push_back(shader_request(device_, fullscreen_vertex_file(d.file), "vsMain", r::ShaderStage::Vertex, {}, {}, where));
            out.push_back(shader_request(device_, d.file, d.fs, r::ShaderStage::Fragment, {}, {}, where));
        }
    }
    out.push_back(shader_request(device_, fullscreen_vertex_file("post_fxaa.slang"), "vsMain", r::ShaderStage::Vertex, {}, {}, where));
    out.push_back(shader_request(device_, "post_fxaa.slang", "fsMain", r::ShaderStage::Fragment, {}, {}, where));
}

bool Renderer::init_post(std::string& error) {
    JAGE_PROFILE_ZONE("renderer.init-post", "renderer");
    const r::RecordGroup group(post_pipeline_group());
    const bool hdr_ok = device_.capabilities().hdr_targets && device_.supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled);
    if (hdr_ok) {
        for (const PostDef& d : kPostDefs) {
            std::unique_ptr<PostProgram> p = make_post_program(device_, d.file, d.fs, d.format, 1, Blend::None, error);
            if (p == nullptr) return false;
            post_programs_[d.name] = std::move(p);
        }
    }
    if (std::unique_ptr<PostProgram> p = make_post_program(device_, "post_fxaa.slang", "fsMain", r::Format::RGBA8Srgb, 1, Blend::None, error)) {
        post_programs_["fxaa_ldr"] = std::move(p);
    } else {
        return false;
    }
    r::SamplerDesc sd;
    sd.min = sd.mag = r::Filter::Linear; sd.mip = r::Filter::Nearest;
    sd.u = sd.v = sd.w = r::AddressMode::ClampToEdge;
    sd.name = "post-linear-clamp";
    post_sampler_ = device_.create_sampler(sd);
    post_sampler_index_ = device_.bindless_index(post_sampler_);
    return true;
}

void Renderer::destroy_post() {
    if (scale_job_ != nullptr && jobs::started()) jobs::wait(*scale_job_);
    scale_job_.reset();
    trim_grading_strips(true);
    for (auto& [name, p] : post_programs_) { p->stages.reset(); p->lazy.release(); }
    post_programs_.clear();
    if (post_sampler_.valid()) device_.destroy(post_sampler_);
}

rg::TextureId Renderer::post_texture(rg::Graph& graph, std::uint32_t width, std::uint32_t height, std::string_view name, r::Format format) {
    r::TextureDesc td;
    td.width = std::max(1u, width); td.height = std::max(1u, height);
    td.format = format;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    td.name = name;
    return graph.create_texture(td);
}

void Renderer::fullscreen_pass(rg::Graph& graph, std::string name, const char* program, std::vector<rg::TextureId> inputs, rg::TextureId output, std::uint32_t width, std::uint32_t height, PostPushBuilder build, rg::BufferId grading, rg::BufferId curves) {
    // the engine's post programs are created with the renderer; an unknown name is a renderer bug, reported and skipped (never .at())
    const auto it = post_programs_.find(program);
    if (it == post_programs_.end()) { core::emit(core::Severity::Error, "renderer", "fullscreen pass " + name + " names the unknown post program " + program); return; }
    add_fullscreen_pass(graph, std::move(name), it->second.get(), std::move(inputs), output, width, height, std::move(build), grading, false, curves);
}

rg::TextureId Renderer::add_depth_of_field(rg::Graph& graph, rg::TextureId scene, rg::TextureId depth, const DepthOfField& dof, std::uint32_t w, std::uint32_t h) {
    const std::uint32_t hw = w / 2, hh = h / 2;
    // by value: the push builders run at graph execution, after this function returned
    const auto pass = [&](const char* name, const char* program, std::vector<rg::TextureId> inputs, rg::TextureId output, std::uint32_t width, std::uint32_t height) {
        fullscreen_pass(graph, name, program, std::move(inputs), output, width, height, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) { DofPush d = dof_push(dof, h, width, height); d.source = idx[0]; d.depth = idx[1]; d.sampler = sampler; d.coc = idx[2]; std::memcpy(out, &d, sizeof d); return sizeof d; });
    };
    const rg::TextureId coc = post_texture(graph, w, h, "dof-coc", r::Format::RGBA16Float);
    pass("dof-coc", "dof_coc", {scene, depth}, coc, w, h);
    const rg::TextureId half = post_texture(graph, hw, hh, "dof-half", r::Format::RGBA16Float);
    rg::TextureId blurred;
    if (dof.mode.value == DepthOfFieldMode::Gaussian) {
        fullscreen_pass(graph, "dof-down", "bloom_prefilter", {scene}, half, hw, hh, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) { struct P { std::uint32_t source, sampler, low, hq; float texel[4]; float params[4]; float params2[4]; } p{}; p.source = idx[0]; p.sampler = sampler; p.texel[0] = 1.0f / static_cast<float>(w); p.texel[1] = 1.0f / static_cast<float>(h); p.params[2] = 65504.0f; std::memcpy(out, &p, sizeof p); return sizeof p; });  // threshold 0: a plain half-resolution bilinear downsample
        const rg::TextureId blur_h = post_texture(graph, hw, hh, "dof-blur-h", r::Format::RGBA16Float);
        blurred = post_texture(graph, hw, hh, "dof-blur-v", r::Format::RGBA16Float);
        pass("dof-blur-h", "dof_h", {half, depth, coc}, blur_h, hw, hh);
        pass("dof-blur-v", "dof_v", {blur_h, depth, coc}, blurred, hw, hh);
    } else {
        blurred = post_texture(graph, hw, hh, "dof-bokeh", r::Format::RGBA16Float);
        pass("dof-down", "dof_half", {scene, depth, coc}, half, hw, hh);
        pass("dof-bokeh", "dof_bokeh", {half, depth, coc}, blurred, hw, hh);
    }
    const rg::TextureId composed = post_texture(graph, w, h, "dof-out", r::Format::RGBA16Float);
    pass("dof-composite", "dof_composite", {scene, coc, blurred}, composed, w, h);
    return composed;
}

struct Renderer::GradingStrip {
    r::TextureHandle texture;
    r::PipelineHandle pipeline;
    std::uint64_t refused = 0;
    std::uint32_t used = 0;
    std::array<std::uint8_t, sizeof(GradingParams)> parameters;
    std::array<Curve, 8> curves;

    bool matches(const GradingParams& gp, const std::array<const Curve*, 8>& inputs) const {
        static_assert(sizeof(CurveKey) == 4 * sizeof(float));
        if (std::memcmp(parameters.data(), &gp, sizeof gp) != 0) return false;
        for (std::size_t i = 0; i < curves.size(); ++i) {
            const Curve& a = curves[i];
            const Curve& b = *inputs[i];
            if (a.override != b.override || a.keys.size() != b.keys.size()) return false;
            if (!a.keys.empty() && std::memcmp(a.keys.data(), b.keys.data(), a.keys.size() * sizeof(CurveKey)) != 0) return false;
        }
        return true;
    }
};

void Renderer::trim_grading_strips(bool all) {
    const bool clear = all || !device_.lost_reason().empty();
    std::erase_if(grading_strips_, [&](const auto& entry) {
        const GradingStrip& strip = *entry.second;
        if (!clear && frame_ - strip.used <= grading_keep_frames_) return false;
        device_.destroy(strip.texture);
        return true;
    });
}

rg::TextureId Renderer::grading_lut(FeatureFrame& frame, const PostSettings& ps, const RenderSettings& settings, std::uint32_t lut_h) {
    rg::Graph& graph = frame.graph;
    const std::uint32_t lut_w = lut_h * lut_h;
    GradingParams gp{};
    gp.lut[0] = static_cast<float>(lut_h); gp.lut[1] = 0.5f / static_cast<float>(lut_w); gp.lut[2] = 0.5f / static_cast<float>(lut_h); gp.lut[3] = static_cast<float>(lut_h) / (static_cast<float>(lut_h) - 1);
    lms_coefficients(ps.white_balance.temperature.value, ps.white_balance.tint.value, gp.color_balance);
    gp.color_balance[3] = static_cast<float>(ps.tonemapping.mode.value);
    filmic_parameters(ps.tonemapping, gp.filmic_abcd, gp.filmic_ef_w_bias);
    gp.hue_sat_con[0] = ps.color_adjustments.hue_shift.value / 360; gp.hue_sat_con[1] = ps.color_adjustments.saturation.value / 100 + 1; gp.hue_sat_con[2] = ps.color_adjustments.contrast.value / 100 + 1; gp.hue_sat_con[3] = settings.grading_hdr ? 1.0f : 0.0f;
    gp.color_filter[0] = srgb_to_linear(ps.color_adjustments.color_filter.value.r); gp.color_filter[1] = srgb_to_linear(ps.color_adjustments.color_filter.value.g); gp.color_filter[2] = srgb_to_linear(ps.color_adjustments.color_filter.value.b); gp.color_filter[3] = 1;
    const ChannelMixer& cm = ps.channel_mixer;
    gp.mixer_red[0] = cm.red_out_red.value / 100; gp.mixer_red[1] = cm.red_out_green.value / 100; gp.mixer_red[2] = cm.red_out_blue.value / 100;
    gp.mixer_green[0] = cm.green_out_red.value / 100; gp.mixer_green[1] = cm.green_out_green.value / 100; gp.mixer_green[2] = cm.green_out_blue.value / 100;
    gp.mixer_blue[0] = cm.blue_out_red.value / 100; gp.mixer_blue[1] = cm.blue_out_green.value / 100; gp.mixer_blue[2] = cm.blue_out_blue.value / 100;
    smh_prepare(ps.shadows_midtones_highlights.shadows.value, gp.shadows); smh_prepare(ps.shadows_midtones_highlights.midtones.value, gp.midtones); smh_prepare(ps.shadows_midtones_highlights.highlights.value, gp.highlights);
    gp.sha_hi_limits[0] = ps.shadows_midtones_highlights.shadows_start.value; gp.sha_hi_limits[1] = ps.shadows_midtones_highlights.shadows_end.value; gp.sha_hi_limits[2] = ps.shadows_midtones_highlights.highlights_start.value; gp.sha_hi_limits[3] = ps.shadows_midtones_highlights.highlights_end.value;
    prepare_lgg(ps.lift_gamma_gain.lift.value, ps.lift_gamma_gain.gamma.value, ps.lift_gamma_gain.gain.value, gp.lift, gp.gamma, gp.gain);
    gp.split_shadows[0] = ps.split_toning.shadows.value.r; gp.split_shadows[1] = ps.split_toning.shadows.value.g; gp.split_shadows[2] = ps.split_toning.shadows.value.b; gp.split_shadows[3] = ps.split_toning.balance.value / 100;
    gp.split_highlights[0] = ps.split_toning.highlights.value.r; gp.split_highlights[1] = ps.split_toning.highlights.value.g; gp.split_highlights[2] = ps.split_toning.highlights.value.b; gp.split_highlights[3] = 0;
    const std::array<const Curve*, 8> curves = {&ps.color_curves.master, &ps.color_curves.red, &ps.color_curves.green, &ps.color_curves.blue, &ps.color_curves.hue_vs_hue, &ps.color_curves.hue_vs_sat, &ps.color_curves.sat_vs_sat, &ps.color_curves.lum_vs_sat};
    const GradingView view{frame.world.id(), camera_.entity, camera_.entity ? 0 : reinterpret_cast<std::uintptr_t>(settings.view)};
    const auto found = post_programs_.find("lut");
    const PostProgram* program = found == post_programs_.end() ? nullptr : found->second.get();
    const auto previous = grading_strips_.find(view);
    if (previous != grading_strips_.end() && program && !program->stages.pending() && program->lazy.made()) {
        GradingStrip& strip = *previous->second;
        if (strip.pipeline == program->lazy.get() && device_.alive(strip.pipeline) && device_.alive(strip.texture) &&
            strip.refused == device_.refused_submits() && strip.matches(gp, curves)) {
            strip.used = frame_;
            return graph.import_texture(strip.texture, r::ResourceState::ShaderRead, "grading-lut");
        }
    }

    std::array<float, 8 * 128> samples;
    for (int c = 0; c < 8; ++c) for (int i = 0; i < 128; ++i) samples[static_cast<std::size_t>(c * 128 + i)] = texture_curve_sample(*curves[static_cast<std::size_t>(c)], c, static_cast<float>(i) / 128.0f);
    const r::BufferHandle grading_buffer = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&gp), sizeof gp), r::BufferUsage::Constant, "grading");
    const r::BufferHandle curves_buffer = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(samples.data()), samples.size() * 4), r::BufferUsage::Storage, "curves");
    const rg::BufferId grading_id = graph.import_buffer(grading_buffer, r::ResourceState::Common, "grading");
    const rg::BufferId curves_id = graph.import_buffer(curves_buffer, r::ResourceState::Common, "curves");
    // Give each bake its own texture while earlier frames can still sample the previous one.
    r::TextureDesc td;
    td.width = lut_w;
    td.height = lut_h;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    td.name = "grading-lut";
    rg::TextureId lut;
    std::shared_ptr<GradingStrip> strip;
    const auto texture = grading_keep_frames_ && program ? device_.create_texture(td) : r::TextureHandle{};
    if (texture.valid()) {
        strip = std::make_shared<GradingStrip>();
        strip->texture = texture;
        strip->used = frame_;
        strip->refused = device_.refused_submits();
        std::memcpy(strip->parameters.data(), &gp, sizeof gp);
        for (std::size_t i = 0; i < curves.size(); ++i) strip->curves[i] = *curves[i];
        if (previous != grading_strips_.end()) device_.destroy(previous->second->texture);
        grading_strips_.insert_or_assign(view, strip);
        lut = graph.import_texture(texture, r::ResourceState::Undefined, "grading-lut");
        graph.export_resource(lut, r::ResourceState::ShaderRead);
    } else {
        lut = graph.create_texture(td);
    }
    fullscreen_pass(graph, "grading-lut", "lut", {}, lut, lut_w, lut_h, [strip, program](const std::uint32_t*, std::uint32_t, std::uint8_t* out) {
        // Only a recorded draw with a ready pipeline can supply the next frame's strip.
        if (strip) strip->pipeline = program->lazy.get();
        std::memset(out, 0, 16);
        return static_cast<std::size_t>(16);
    }, grading_id, curves_id);
    ++stats_.post_passes;
    return lut;
}

rg::TextureId Renderer::add_post_passes(FeatureFrame& frame, rg::TextureId velocity, rg::TextureId depth, const RenderSettings& settings) {
    post_pass_names_.clear();
    rg::Graph& graph = frame.graph;
    rg::TextureId scene = frame.color;
    std::uint32_t w = settings.width, h = settings.height;  // the display size after an upscaler
    const auto after_reconstruction = [&](rg::TextureId color) {
        const rg::TextureId was = frame.color;
        const std::uint32_t was_width = frame.width, was_height = frame.height;
        frame.color = color; frame.width = w; frame.height = h;
        run_features(frame, static_cast<int>(RenderPassEvent::BeforeRenderingPostProcessing), static_cast<int>(RenderPassEvent::AfterReconstruction));
        color = frame.color;
        frame.color = was; frame.width = was_width; frame.height = was_height;
        return color;
    };
    const bool post_on = settings.post && camera_.camera.post_processing;
    if (!frame_scene_hdr_) {
        scene = after_reconstruction(scene);
        if (post_on && settings.aa_method == AaMethod::Fxaa && post_programs_.contains("fxaa_ldr") && post_programs_ready({"fxaa_ldr"})) {
            r::TextureDesc aad;
            aad.width = std::max(1u, w); aad.height = std::max(1u, h);
            aad.format = r::Format::RGBA8Srgb;
            aad.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource;
            aad.name = "fxaa";
            const rg::TextureId aa = graph.create_texture(aad);
            UberParams u{};
            const r::BufferHandle uber_buffer = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&u), sizeof u), r::BufferUsage::Constant, "fxaa-ldr-uber");
            const rg::BufferId uber_id = graph.import_buffer(uber_buffer, r::ResourceState::Common, "fxaa-ldr-uber");
            fullscreen_pass(graph, "fxaa", "fxaa_ldr", {scene}, aa, w, h, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) { struct Q { std::uint32_t source, sampler, final_flags, grain; float texel[4]; } q{}; q.source = idx[0]; q.sampler = sampler; q.texel[0] = 1.0f / static_cast<float>(w); q.texel[1] = 1.0f / static_cast<float>(h); std::memcpy(out, &q, sizeof q); return sizeof q; }, uber_id);
            ++stats_.post_passes;
            return aa;
        }
        return scene;
    }
    add_exposure_passes(graph, scene, depth, settings);
    PostSettings displayed = post_;
    if (!displayed.tonemapping.mode.override) displayed.tonemapping.mode.value = settings.display_transform;
    const PostSettings& ps = displayed;
    rg::TextureId current = scene;
    const bool effects = post_on && settings.post_effects;  // exposure, tonemap and grading run without them
    // 1. depth of field; off the frame an effect whose programs the worker still makes stays out (manual 15, "Pipelines at first use")
    const bool dof_gaussian = ps.depth_of_field.mode.value == DepthOfFieldMode::Gaussian;
    if (effects && ps.dof_active() && (dof_gaussian ? post_programs_ready({"dof_coc", "bloom_prefilter", "dof_h", "dof_v", "dof_composite"}) : post_programs_ready({"dof_coc", "dof_half", "dof_bokeh", "dof_composite"}))) {
        current = add_depth_of_field(graph, current, depth, ps.depth_of_field, w, h);
        ++stats_.post_passes;
    }
    // Reconstruct once, before the display-size effects.
    if (frame_upscaler_ != UpscalerBackend::None) {
        current = add_upscaler(graph, current, velocity, depth, settings);
        if (frame_upscaled_) { w = graph.texture_desc(current).width; h = graph.texture_desc(current).height; }
    } else {
        current = add_temporal_resolve(graph, current, velocity, depth, settings);
    }
    const bool resolved = !post_pass_names_.empty() && post_pass_names_.back() == "aa-temporal";
    current = after_reconstruction(current);
    // its sharpening is the stack's last pass and takes film grain and dithering from the uber pass, as FXAA does
    const bool sharpen = resolved && settings.aa_sharpness > 0.0f && post_programs_ready({"aa_sharpen"});
    const bool fxaa = post_on && settings.aa_method == AaMethod::Fxaa && frame_upscaler_ == UpscalerBackend::None && post_programs_ready({"fxaa"});
    // 2. motion blur
    if (effects && ps.motion_blur_active() && velocity.valid() && (ps.motion_blur.mode.value == MotionBlurMode::CameraAndObjects || depth.valid()) && post_programs_ready({"motion"})) {
        const rg::TextureId blurred = post_texture(graph, w, h, "motion-blur", r::Format::RGBA16Float);
        const std::uint32_t taps = ps.motion_blur.quality.value == MotionBlurQuality::High ? 13 : ps.motion_blur.quality.value == MotionBlurQuality::Medium ? 9 : 5;
        const float intensity = ps.motion_blur.intensity.value, clamp = ps.motion_blur.clamp.value;
        // Camera Only: the velocity of the depth reprojected by the last frame's camera, objects moving or not
        const bool camera_only = ps.motion_blur.mode.value == MotionBlurMode::CameraOnly;
        const Mat4 reproject = frame_prev_view_projection_ * frame_view_.inverse();  // the last view projection moved with an origin move
        const Mat4 proj = frame_projection_;
        const float far = camera_.camera.far_plane;
        const bool ortho = camera_.camera.orthographic;
        struct MotionPush { std::uint32_t source, velocity, sampler, taps; float params[4]; std::uint32_t depth, camera_only, ortho, pad; float projection[4]; float reproject[16]; };
        static_assert(sizeof(MotionPush) <= r::kMaxPushConstantBytes);
        fullscreen_pass(graph, "motion-blur", "motion", {current, velocity, camera_only ? depth : velocity}, blurred, w, h, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) {
            MotionPush p{};
            p.source = idx[0]; p.velocity = idx[1]; p.depth = idx[2]; p.sampler = sampler; p.taps = taps;
            p.params[0] = intensity; p.params[1] = clamp; p.params[2] = 1.0f / static_cast<float>(w); p.params[3] = far;
            p.camera_only = camera_only ? 1u : 0u; p.ortho = ortho ? 1u : 0u;
            p.projection[0] = proj.m[0]; p.projection[1] = proj.m[5]; p.projection[2] = ortho ? proj.m[12] : proj.m[8]; p.projection[3] = ortho ? proj.m[13] : proj.m[9];
            std::memcpy(p.reproject, reproject.m, 64);
            std::memcpy(out, &p, sizeof p);
            return sizeof p;
        });
        current = blurred;
        ++stats_.post_passes;
    }
    // 3. Panini projection, before bloom
    if (effects && ps.panini_projection.distance.value > 0 && post_programs_ready({"panini"})) {
        // View extents at distance 1 and the crop that keeps the projected edge on screen.
        const float d = ps.panini_projection.distance.value;
        const float ext_y = std::tan(camera_.camera.fov * kPi / 360.0f);
        const float ext_x = static_cast<float>(w) / static_cast<float>(h) * ext_y;
        const float edge = 1.0f / std::sqrt(ext_x * ext_x + 1.0f);
        const float fit = edge * (1.0f + d) / (edge + d);
        const float panini_s = 1.0f + (std::clamp(fit, 0.0f, 1.0f) - 1.0f) * ps.panini_projection.crop_to_fit.value;
        const rg::TextureId projected = post_texture(graph, w, h, "panini", r::Format::RGBA16Float);
        fullscreen_pass(graph, "panini", "panini", {current}, projected, w, h, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) { struct P { std::uint32_t source, sampler, pad0, pad1; float params[4]; } p{}; p.source = idx[0]; p.sampler = sampler; p.params[0] = ext_x; p.params[1] = ext_y; p.params[2] = d; p.params[3] = panini_s; std::memcpy(out, &p, sizeof p); return sizeof p; });
        current = projected;
        ++stats_.post_passes;
    }
    // 4. Bloom: prefilter and a Gaussian, dual or Kawase chain.
    rg::TextureId bloom;
    std::pair<std::uint32_t, std::uint32_t> bloom_size{1, 1};
    // An active flare needs a bloom source even with bloom off.
    float bloom_intensity = ps.bloom.intensity.value;
    const BloomFilter bloom_filter = ps.bloom.filter.value;
    const bool bloom_ok = bloom_filter == BloomFilter::Kawase ? post_programs_ready({"bloom_prefilter", "bloom_kawase"})
                        : bloom_filter == BloomFilter::Dual  ? post_programs_ready({"bloom_prefilter", "bloom_dual_down", "bloom_dual_up"})
                                                             : post_programs_ready({"bloom_prefilter", "bloom_blur_h", "bloom_blur_v", "bloom_up"});
    const bool flare_ok = ps.lens_flare_active() && post_programs_ready({"flare_prefilter", "flare_down", "flare_up", "flare_composition", "flare_write"});
    if (effects && (ps.bloom_active() || flare_ok) && bloom_ok) {
        if (!ps.bloom_active()) bloom_intensity = ps.lens_flare.intensity.value;
        const std::uint32_t divisor = ps.bloom.downscale.value == BloomDownscale::Quarter ? 4u : 2u;
        std::uint32_t tw = std::max(1u, w / divisor), th = std::max(1u, h / divisor);
        const auto mip_count = bloom_levels(tw, th, ps.bloom.max_iterations.value);
        const float scatter = std::clamp(ps.bloom.scatter.value, 0.0f, 1.0f);
        const float threshold = gamma_to_linear(std::max(0.0f, ps.bloom.threshold.value));
        const float inverse_width = threshold > 0 ? (4.0f / 3.0f) / threshold : 0.0f;
        const float clampv = ps.bloom.clamp.value;
        struct BloomPush { std::uint32_t source, sampler, low, hq; float texel[4]; float params[4]; float params2[4]; };
        const std::uint32_t hq = ps.bloom.high_quality_filtering.value ? 1u : 0u;
        const BloomFilter filter = ps.bloom.filter.value;
        std::vector<rg::TextureId> down(mip_count), up(mip_count);
        bloom_size = {tw, th};
        std::vector<std::pair<std::uint32_t, std::uint32_t>> sizes(mip_count);
        down[0] = post_texture(graph, tw, th, "bloom-mip-down", r::Format::RGBA16Float);
        sizes[0] = {tw, th};
        {
            const float tx = 1.0f / static_cast<float>(w), ty = 1.0f / static_cast<float>(h);
            fullscreen_pass(graph, "bloom-prefilter", "bloom_prefilter", {current}, down[0], tw, th, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) {
                BloomPush p{};
                p.source = idx[0]; p.sampler = sampler; p.hq = hq;
                p.texel[0] = tx; p.texel[1] = ty;
                p.params[0] = threshold; p.params[1] = inverse_width; p.params[2] = clampv;
                std::memcpy(out, &p, sizeof p); return sizeof p;
            });
        }
        if (filter == BloomFilter::Kawase) {
            const rg::TextureId other = post_texture(graph, sizes[0].first, sizes[0].second, "bloom-kawase", r::Format::RGBA16Float);
            const float tx = 1.0f / static_cast<float>(sizes[0].first), ty = 1.0f / static_cast<float>(sizes[0].second);
            rg::TextureId src = down[0];
            for (std::uint32_t i = 0; i < mip_count; ++i) {
                const float dist = 0.5f * scatter * static_cast<float>(i + 1);
                const rg::TextureId dst = (i & 1) == 0 ? other : down[0];
                fullscreen_pass(graph, "bloom-kawase-" + std::to_string(i), "bloom_kawase", {src}, dst, sizes[0].first, sizes[0].second, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) {
                    BloomPush p{};
                    p.source = idx[0]; p.sampler = sampler; p.texel[0] = tx; p.texel[1] = ty;
                    p.params2[0] = dist;
                    std::memcpy(out, &p, sizeof p); return sizeof p;
                });
                src = dst;
            }
            bloom = src;
            stats_.post_passes += 1 + mip_count;
        } else if (filter == BloomFilter::Dual) {
            for (std::uint32_t i = 1; i < mip_count; ++i) {
                tw = std::max(1u, tw / 2); th = std::max(1u, th / 2);
                sizes[i] = {tw, th};
                down[i] = post_texture(graph, tw, th, "bloom-mip-down", r::Format::RGBA16Float);
                const float px = 1.0f / static_cast<float>(sizes[i - 1].first), py = 1.0f / static_cast<float>(sizes[i - 1].second);
                fullscreen_pass(graph, "bloom-dual-down-" + std::to_string(i), "bloom_dual_down", {down[i - 1]}, down[i], tw, th, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) { BloomPush p{}; p.source = idx[0]; p.sampler = sampler; p.texel[0] = px; p.texel[1] = py; std::memcpy(out, &p, sizeof p); return sizeof p; });
            }
            for (int i = static_cast<int>(mip_count) - 2; i >= 0; --i) {
                const std::size_t ui = static_cast<std::size_t>(i);
                const rg::TextureId src = ui + 2 == mip_count ? down[ui + 1] : up[ui + 1];
                up[ui] = post_texture(graph, sizes[ui].first, sizes[ui].second, "bloom-mip-up", r::Format::RGBA16Float);
                const float lx = 1.0f / static_cast<float>(sizes[ui + 1].first), ly = 1.0f / static_cast<float>(sizes[ui + 1].second);
                fullscreen_pass(graph, "bloom-dual-up-" + std::to_string(i), "bloom_dual_up", {src}, up[ui], sizes[ui].first, sizes[ui].second, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) {
                    BloomPush p{};
                    p.source = idx[0]; p.sampler = sampler; p.texel[0] = lx; p.texel[1] = ly;
                    p.params2[2] = scatter; p.params2[3] = 0.5f * scatter;
                    std::memcpy(out, &p, sizeof p); return sizeof p;
                });
            }
            bloom = mip_count > 1 ? up[0] : down[0];
            stats_.post_passes += 1 + 2 * (mip_count - 1);
        } else {
        for (std::uint32_t i = 1; i < mip_count; ++i) {
            const std::uint32_t pw = sizes[i - 1].first, ph = sizes[i - 1].second;
            tw = std::max(1u, tw / 2); th = std::max(1u, th / 2);
            sizes[i] = {tw, th};
            up[i] = post_texture(graph, tw, th, "bloom-mip-up", r::Format::RGBA16Float);
            down[i] = post_texture(graph, tw, th, "bloom-mip-down", r::Format::RGBA16Float);
            const float px = 1.0f / static_cast<float>(pw), py = 1.0f / static_cast<float>(ph), cx = 1.0f / static_cast<float>(tw), cy = 1.0f / static_cast<float>(th);
            fullscreen_pass(graph, "bloom-blur-h-" + std::to_string(i), "bloom_blur_h", {down[i - 1]}, up[i], tw, th, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) { BloomPush p{}; p.source = idx[0]; p.sampler = sampler; p.texel[0] = px; p.texel[1] = py; std::memcpy(out, &p, sizeof p); return sizeof p; });
            fullscreen_pass(graph, "bloom-blur-v-" + std::to_string(i), "bloom_blur_v", {up[i]}, down[i], tw, th, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) { BloomPush p{}; p.source = idx[0]; p.sampler = sampler; p.texel[0] = cx; p.texel[1] = cy; std::memcpy(out, &p, sizeof p); return sizeof p; });
        }
        for (int i = static_cast<int>(mip_count) - 2; i >= 0; --i) {
            const std::size_t ui = static_cast<std::size_t>(i);
            const rg::TextureId low = ui + 2 == mip_count ? down[ui + 1] : up[ui + 1];
            const rg::TextureId high = down[ui];
            const rg::TextureId dst = post_texture(graph, sizes[ui].first, sizes[ui].second, "bloom-mip-up", r::Format::RGBA16Float);
            const float lx = 1.0f / static_cast<float>(sizes[ui + 1].first), ly = 1.0f / static_cast<float>(sizes[ui + 1].second);
            fullscreen_pass(graph, "bloom-upsample-" + std::to_string(i), "bloom_up", {high, low}, dst, sizes[ui].first, sizes[ui].second, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) { BloomPush p{}; p.source = idx[0]; p.sampler = sampler; p.low = idx[1]; p.hq = hq; p.texel[0] = lx; p.texel[1] = ly; p.params[3] = scatter; std::memcpy(out, &p, sizeof p); return sizeof p; });
            up[ui] = dst;
        }
        bloom = mip_count > 1 ? up[0] : down[0];
        stats_.post_passes += 1 + 2 * (mip_count - 1) + (mip_count - 1);
        }
        if (flare_ok) {
            const ScreenSpaceLensFlare& lf = ps.lens_flare;
            // source: own, manual 15 "Post-processing volume stack"
            const std::uint32_t flare_level = std::min(static_cast<std::uint32_t>(std::max(0, lf.bloom_mip.value)), mip_count - 1);
            rg::TextureId mip_tex = bloom;
            std::pair<std::uint32_t, std::uint32_t> mip_size = sizes[0];
            if (filter != BloomFilter::Kawase) {
                const bool lowest = flare_level + 1 == mip_count;
                mip_tex = lowest ? down[flare_level] : up[flare_level];
                mip_size = sizes[flare_level];
            }
            const std::uint32_t ratio = std::max(1u, static_cast<std::uint32_t>(lf.resolution.value));
            const std::uint32_t fw = std::max(1u, w / ratio), fh = std::max(1u, h / ratio);
            constexpr int max_samples = 3;
            struct Ghost { float inv_scale, radius, inv_width, weight; };
            struct FlareBlock { float strength[4], field[4], lens[4], streak[4], grid[4], tint[4]; Ghost ghosts[max_samples]; };
            static_assert(sizeof(FlareBlock) == (6 + max_samples) * 16, "FlareParams layout");
            const int samples = std::clamp(lf.samples.value, 0, max_samples);
            const float width = static_cast<float>(fw), height = static_cast<float>(fh);
            const float radius = 0.5f * std::min(width, height);
            const float sx = std::abs(lf.warped_scale.value.x), sy = std::abs(lf.warped_scale.value.y);
            const float coverage = std::min(sx * radius, 1.0f) * std::min(sy * radius, 1.0f);
            const float fringe = lf.chromatic_aberration.value;
            const float angle = lf.streaks_orientation.value * (kPi / 180.0f);
            const float dx = std::cos(angle), dy = -std::sin(angle);
            const auto levels = static_cast<std::uint32_t>(std::bit_width((fw - 1u) / 4u + 1u));
            const float step = std::clamp(lf.streaks_length.value, 0.0f, 1.0f) / (4.0f * static_cast<float>((1u << levels) - 1u));
            FlareBlock fp{
                {lf.intensity.value, lf.first_intensity.value, lf.secondary_intensity.value, lf.warped_intensity.value * coverage},
                {width / radius, height / radius, std::clamp(lf.vignette.value, 0.0f, 1.0f), static_cast<float>(samples)},
                {1.0f / std::max(sx, 1.0f / radius), 1.0f / std::max(sy, 1.0f / radius),
                 fringe / static_cast<float>(mip_size.first), fringe / static_cast<float>(mip_size.second)},
                {lf.streaks_intensity.value, std::max(lf.streaks_threshold.value, 0.0f), dx * step, dy * step * width / height},
                {width, height, -0.5f * dy / width, 0.5f * dx / height},
                {gamma_to_linear(lf.tint.value.r), gamma_to_linear(lf.tint.value.g), gamma_to_linear(lf.tint.value.b), fringe}, {}};
            const float scale = std::abs(lf.scale.value);
            const float spacing = scale / (1.0f + scale);
            const float dimmer = std::min(std::abs(lf.sample_dimmer.value), 1.0f);
            float total = 0.0f, weight = 1.0f;
            for (int k = 0; k < samples; ++k) {
                const float magnification = 1.0f + spacing * (std::abs(lf.starting_position.value) + static_cast<float>(k));
                const float halo = magnification / (1.0f + magnification);
                fp.ghosts[k] = {1.0f / magnification, halo, 2.0f / halo, weight};
                total += weight;
                weight *= dimmer;
            }
            constexpr float families = 3.0f, stops = 8.0f;
            for (int k = 0; k < samples; ++k) fp.ghosts[k].weight /= families * stops * total;
            const r::BufferHandle flare_buffer = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&fp), sizeof fp), r::BufferUsage::Constant, "lens-flare");
            const rg::BufferId flare_id = graph.import_buffer(flare_buffer, r::ResourceState::Common, "lens-flare");
            auto push = [](std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t smp, std::uint32_t level, std::uint8_t* out) { const std::uint32_t p[8] = {a, b, c, smp, level, 0, 0, 0}; std::memcpy(out, p, sizeof p); return sizeof p; };
            rg::TextureId streak;
            if (lf.streaks_intensity.value > 0) {
                rg::TextureId read = post_texture(graph, fw, fh, "flare-streak-a", r::Format::RGBA16Float);
                rg::TextureId write = post_texture(graph, fw, fh, "flare-streak-b", r::Format::RGBA16Float);
                fullscreen_pass(graph, "flare-streak-prefilter", "flare_prefilter", {mip_tex}, read, fw, fh, [=](const std::uint32_t* idx, std::uint32_t smp, std::uint8_t* out) { return push(idx[0], 0, 0, smp, 0, out); }, flare_id);
                const auto streak_pass = [&](const char* program, const std::string& name, std::uint32_t level) {
                    fullscreen_pass(graph, name, program, {read}, write, fw, fh, [=](const std::uint32_t* idx, std::uint32_t smp, std::uint8_t* out) { return push(0, idx[0], 0, smp, level, out); }, flare_id);
                    std::swap(read, write);
                };
                for (std::uint32_t i = 0; i < levels; ++i) streak_pass("flare_down", "flare-streak-down-" + std::to_string(i), i);
                streak_pass("flare_up", "flare-streak-up", 0);
                streak = read;
                stats_.post_passes += levels + 2;
            }
            const rg::TextureId result = post_texture(graph, fw, fh, "flare-result", r::Format::RGBA16Float);
            std::vector<rg::TextureId> comp_inputs = {mip_tex, streak.valid() ? streak : mip_tex};
            fullscreen_pass(graph, "flare-composition", "flare_composition", comp_inputs, result, fw, fh, [=](const std::uint32_t* idx, std::uint32_t smp, std::uint8_t* out) { return push(idx[0], idx[1], 0, smp, 0, out); }, flare_id);
            const rg::TextureId with_flare = post_texture(graph, bloom_size.first, bloom_size.second, "bloom-with-flare", r::Format::RGBA16Float);
            fullscreen_pass(graph, "flare-write", "flare_write", {bloom, result}, with_flare, bloom_size.first, bloom_size.second, [=](const std::uint32_t* idx, std::uint32_t smp, std::uint8_t* out) { return push(0, idx[0], idx[1], smp, 0, out); }, flare_id);
            bloom = with_flare;
            stats_.post_passes += 2;
        }
    }
    rg::BufferId final_uber;
    std::uint32_t final_flags = 0, final_grain_index = 0;
    rg::TextureId final_grain_read;  // the custom grain as a pass read of the final passes on a texture slots device
    // 5. grading LUT for the resolved volume stack
    rg::TextureId lut;
    const bool uber_on = post_on;
    // The public k_MinLutSize and k_MaxLutSize range caps an RGBA16F strip at 2.2 MB (manual 15, "Grading strip").
    const std::uint32_t lut_h = std::clamp<std::uint32_t>(settings.lut_size, 16, 65), lut_w = lut_h * lut_h;
    if (uber_on) lut = grading_lut(frame, ps, settings, lut_h);
    // 6. Uber runs whenever camera post-processing is on.
    if (uber_on) {
        const rg::TextureId ubered = post_texture(graph, w, h, "post-uber", r::Format::RGBA16Float);
        UberParams u{};
        const bool lens = ps.lens_distortion.intensity.value != 0;
        const PostTexture* dirt = ps.bloom.dirt_texture.value.empty() ? nullptr : post_texture_binding(ps.bloom.dirt_texture.value);
        const PostTexture* user = ps.color_lookup.texture.value.empty() ? nullptr : post_texture_binding(ps.color_lookup.texture.value);
        const bool custom = ps.film_grain.type.value == FilmGrainType::Custom;
        const PostTexture* grain_tex = custom && !ps.film_grain.texture.value.empty() ? post_texture_binding(ps.film_grain.texture.value) : nullptr;
        const bool grain = effects && ps.film_grain.intensity.value > 0 && (!custom || grain_tex != nullptr);
        const std::uint32_t flags = (bloom.valid() ? 1u : 0u) | (ps.bloom.high_quality_filtering.value ? 2u : 0u) | (grain ? 4u : 0u) | (lens ? 8u : 0u) | (camera_.camera.dithering ? 16u : 0u) | (grain && custom ? 32u : 0u);
        // Grain and dithering go on after FXAA or sharpening.
        const std::uint32_t final_bits = fxaa || sharpen ? (flags & (4u | 16u | 32u)) : 0u;
        const float aspect = static_cast<float>(w) / static_cast<float>(h);
        u.lut[0] = 1.0f / static_cast<float>(lut_w); u.lut[1] = 1.0f / static_cast<float>(lut_h); u.lut[2] = static_cast<float>(lut_h) - 1; u.lut[3] = std::pow(2.0f, ps.color_adjustments.post_exposure.value);
        if (user != nullptr && ps.color_lookup.contribution.value > 0) { u.user_lut[0] = 1.0f / static_cast<float>(user->width); u.user_lut[1] = 1.0f / static_cast<float>(user->height); u.user_lut[2] = static_cast<float>(user->height) - 1; u.user_lut[3] = ps.color_lookup.contribution.value; }
        u.flags[0] = static_cast<float>(flags & ~final_bits);
        u.flags[1] = std::clamp(ps.chromatic_aberration.intensity.value, 0.0f, 1.0f) / 32.0f;
        u.flags[2] = static_cast<float>(ps.tonemapping.mode.value); u.flags[3] = settings.grading_hdr ? 1.0f : 0.0f;
        filmic_parameters(ps.tonemapping, u.filmic_abcd, u.filmic_ef_w_bias);
        // Keep bloom luminance under a tint and centre the dirt texture.
        const float tint[3] = {gamma_to_linear(ps.bloom.tint.value.r), gamma_to_linear(ps.bloom.tint.value.g), gamma_to_linear(ps.bloom.tint.value.b)};
        const float tint_luminance = luminance(tint[0], tint[1], tint[2]);
        u.bloom[0] = bloom_intensity;
        for (int k = 0; k < 3; ++k) u.bloom[k + 1] = tint_luminance > 0 ? tint[k] / tint_luminance : 1.0f;
        u.bloom_size[0] = static_cast<float>(bloom_size.first); u.bloom_size[1] = static_cast<float>(bloom_size.second);
        u.bloom_size[2] = dirt != nullptr ? ps.bloom.dirt_intensity.value : 0.0f;
        if (dirt != nullptr) {
            const float dirt_aspect = static_cast<float>(dirt->width) / static_cast<float>(std::max(1u, dirt->height));
            const bool wider = dirt_aspect > aspect;
            u.dirt[0] = wider ? aspect / dirt_aspect : 1.0f;
            u.dirt[1] = wider ? 1.0f : dirt_aspect / aspect;
            u.dirt[2] = (1.0f - u.dirt[0]) * 0.5f;
            u.dirt[3] = (1.0f - u.dirt[1]) * 0.5f;
        }
        const Vignette& vig = ps.vignette;
        u.vignette1[0] = vig.color.value.r; u.vignette1[1] = vig.color.value.g; u.vignette1[2] = vig.color.value.b;
        u.vignette1[3] = vig.rounded.value ? aspect : 1.0f;
        u.vignette2[0] = vig.center.value.x; u.vignette2[1] = vig.center.value.y;
        u.vignette2[2] = std::clamp(vig.intensity.value, 0.0f, 1.0f);
        u.vignette2[3] = std::clamp(vig.smoothness.value, 0.0f, 1.0f);
        if (lens) {
            const LensDistortion& ld = ps.lens_distortion;
            const float strength = std::min(std::fabs(ld.intensity.value), 1.0f);
            const float zoom = std::lerp(1.0f, 1.0f / std::max(ld.scale.value, 1e-4f), strength);
            u.distortion1[0] = ld.center.value.x; u.distortion1[1] = ld.center.value.y;
            u.distortion1[2] = std::max(ld.x_multiplier.value, 1e-4f);
            u.distortion1[3] = std::max(ld.y_multiplier.value, 1e-4f);
            // Limit the angle at the farthest corner and at the model's half-width.
            const float rx = (0.5f * zoom + std::fabs(0.5f - ld.center.value.x)) * u.distortion1[2];
            const float ry = (0.5f * zoom + std::fabs(0.5f - ld.center.value.y)) * u.distortion1[3];
            const float field = strength * (kPi / 3.0f) / std::max(0.5f, std::sqrt(rx * rx + ry * ry));
            u.distortion2[0] = field;
            u.distortion2[1] = 2.0f * std::tan(field * 0.5f);
            u.distortion2[2] = zoom;
            u.distortion2[3] = ld.intensity.value;
        }
        u.grain[0] = ps.film_grain.intensity.value;
        u.grain[1] = std::clamp(ps.film_grain.response.value, 0.0f, 1.0f);
        u.grain[2] = grain_tex != nullptr ? static_cast<float>(grain_tex->width) : grain_quarters(ps.film_grain.type.value);
        u.grain[3] = settings.post_time;
        const r::BufferHandle uber_buffer = frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&u), sizeof u), r::BufferUsage::Constant, "uber");
        const rg::BufferId uber_id = graph.import_buffer(uber_buffer, r::ResourceState::Common, "uber");
        const std::uint32_t user_index = user != nullptr ? user->index : 0, dirt_index = dirt != nullptr ? dirt->index : 0, grain_index = grain_tex != nullptr ? grain_tex->index : 0;
        std::vector<rg::TextureId> inputs = {current, bloom.valid() ? bloom : current, lut};
        // a texture slots device gives units only to declared reads: the lookup, the dirt and the grain are read by the pass
        if (device_.capabilities().binding == r::BindingModel::TextureSlots) {
            const std::pair<const PostTexture*, const std::string*> own[] = {{user, &ps.color_lookup.texture.value}, {dirt, &ps.bloom.dirt_texture.value}, {grain_tex, &ps.film_grain.texture.value}};
            for (const auto& [t, key] : own) {
                if (t == nullptr) continue;
                if (const r::TextureHandle own_handle = textures_->texture(*key); own_handle.valid()) {
                    inputs.push_back(graph.import_texture(own_handle, r::ResourceState::ShaderRead, "post-texture"));
                    if (t == grain_tex && final_bits != 0) final_grain_read = inputs.back();
                }
            }
        }
        const auto headroom = settings.output_headroom > 1.0f ? std::bit_cast<std::uint32_t>(settings.output_headroom) : 0u;
        fullscreen_pass(graph, "post-uber", "uber", inputs, ubered, w, h, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) { const std::uint32_t p[8] = {idx[0], sampler, idx[1], idx[2], user_index, dirt_index, grain_index, headroom}; std::memcpy(out, p, sizeof p); return sizeof p; }, uber_id);
        current = ubered;
        ++stats_.post_passes;
        final_uber = uber_id;
        final_flags = final_bits;
        final_grain_index = grain_index;
    }
    // 7. FXAA
    if (fxaa) {
        const rg::TextureId aa = post_texture(graph, w, h, "fxaa", r::Format::RGBA16Float);
        fullscreen_pass(graph, "fxaa", "fxaa", {current, final_grain_read}, aa, w, h, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) { struct Q { std::uint32_t source, sampler, final_flags, grain; float texel[4]; } q{}; q.source = idx[0]; q.sampler = sampler; q.final_flags = final_flags; q.grain = final_grain_index; q.texel[0] = 1.0f / static_cast<float>(w); q.texel[1] = 1.0f / static_cast<float>(h); std::memcpy(out, &q, sizeof q); return sizeof q; }, final_uber);
        current = aa;
        ++stats_.post_passes;
    }
    // 8. the temporal method's sharpening
    if (sharpen) {
        rg::BufferId uber = final_uber;
        if (!uber_on) {
            // no uber pass: no grain and no dithering either
            const UberParams none{};
            uber = graph.import_buffer(frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&none), sizeof none), r::BufferUsage::Constant, "aa-sharpen-uber"), r::ResourceState::Common, "aa-sharpen-uber");
        }
        const rg::TextureId sharpened = post_texture(graph, w, h, "aa-sharpen", r::Format::RGBA16Float);
        const float sharpness = std::min(settings.aa_sharpness, 1.0f);
        fullscreen_pass(graph, "aa-sharpen", "aa_sharpen", {current, velocity, final_grain_read}, sharpened, w, h, [=](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) {
            struct Q { std::uint32_t source, sampler, final_flags, grain; float params[4]; std::uint32_t more[4]; } q{};
            q.source = idx[0]; q.more[0] = idx[1]; q.sampler = sampler; q.final_flags = final_flags; q.grain = final_grain_index;
            q.params[0] = sharpness; q.params[1] = static_cast<float>(std::max(1u, w) - 1u); q.params[2] = static_cast<float>(std::max(1u, h) - 1u);
            std::memcpy(out, &q, sizeof q);
            return sizeof q;
        }, uber);
        current = sharpened;
        ++stats_.post_passes;
    }
    // the exposure debug view: the exposed scene before grading and the display transform, in false colour by stops from middle grey
    if (settings.exposure_debug && !capturing_ && post_programs_ready({"exposure_debug"})) {
        const rg::TextureId shown = post_texture(graph, w, h, "exposure-debug", r::Format::RGBA16Float);
        fullscreen_pass(graph, "exposure-debug", "exposure_debug", {scene}, shown, w, h, [](const std::uint32_t* idx, std::uint32_t sampler, std::uint8_t* out) { const std::uint32_t p[4] = {idx[0], sampler, 0, 0}; std::memcpy(out, p, sizeof p); return sizeof p; });
        current = shown;
        ++stats_.post_passes;
    }
    return current;
}

}  // namespace jage::renderer
