// source: own, manual 15 "Auto exposure"

// Exposure (manual 15, "Auto exposure"): the frame camera's EV100 before its camera block, the histogram after its forward passes.
#include "jage/core/saturate.hpp"
#include "jage/renderer/exposure.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>

#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"
#include "jage/renderer/renderer.hpp"
#include "shader_internal.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
constexpr std::uint64_t kHistogramBytes = 2ull * kExposureBins * 4ull;
constexpr double kExposureSettledEv = 0.01;  // a step nobody sees
constexpr double kExposureStillEv = 0.005;  // what an exposure at rest may still move in a second
constexpr double kExposureRestTau = 2;      // the slowest a view that stands adapts, in seconds
constexpr double kExposureStartEv = 1;     // further off, a start by an unfinished picture was no start
constexpr double kMaxHistogramSamples = 600000;  // keeps every 32-bit sum of exposure.slang below overflow

struct HistogramPush { std::uint32_t source, depth, stride, sky_weight; float ev_offset, far_depth; std::uint32_t width, height, groups_x, groups, pad0, pad1; };
static_assert(sizeof(HistogramPush) == 48, "HistogramPush mirrors exposure.slang");
struct MeanExposurePush { std::uint32_t source, depth, src_w, src_h, dst_w, dst_h, sky_weight, use_depth; float ev_offset, far_depth; std::uint32_t stride, pad1; };
static_assert(sizeof(MeanExposurePush) == 48, "MeanExposurePush mirrors exposure_mean.slang");
constexpr std::uint32_t kGroupSamples = 32;  // a histogram group meters 32 x 32 samples (exposure.slang)

float half_to_float_exp(std::uint16_t h) noexcept {
    const std::uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 31u, mant = h & 1023u;
    float v;
    if (exp == 0) v = std::ldexp(static_cast<float>(mant), -24);
    else if (exp == 31) v = mant != 0 ? std::numeric_limits<float>::quiet_NaN() : 1e30f;
    else v = std::ldexp(static_cast<float>(mant | 1024u), static_cast<int>(exp) - 25);
    return sign != 0 ? -v : v;
}

double log2_of(double x) noexcept { return core::detmath::log(x) / core::detmath::log(2.0); }
// stops of the camera's compensation within its range, 0 when not finite
double camera_compensation(const Camera& cam) noexcept { return std::isfinite(cam.exposure_compensation) ? std::clamp(static_cast<double>(cam.exposure_compensation), -15.0, 15.0) : 0.0; }
// a camera's own EV100 within its range, compensation included; one set from code that is not finite renders at the reference
double own_ev100(const Camera& cam) noexcept {
    Camera c = cam;
    c.exposure_compensation = 0;
    const double base = camera_ev100(c);
    return std::clamp(std::isfinite(base) ? base : kReferenceEv100, -10.0, 35.0) - camera_compensation(cam);
}
// the forward passes' scale at `ev`: a power of two exactly where the shift is whole
float pre_exposure_scale(double ev) noexcept { return static_cast<float>(pre_exposure(ev)); }
}  // namespace

ExposureMetering meter_exposure(const ExposureHistogram& histogram, double low_percent, double high_percent) noexcept {
    ExposureMetering m;
    double total = 0;
    for (const std::uint32_t w : histogram.weight) total += static_cast<double>(w) / 16.0;
    m.weight = total;
    if (total <= 0) return m;
    const double low = std::clamp(low_percent, 0.0, 100.0), high = std::clamp(high_percent, low, 100.0);
    const double lo = total * low / 100.0, hi = total * high / 100.0;
    double cum = 0, sum = 0, taken = 0, at_lo = 0;
    for (std::uint32_t b = 0; b < kExposureBins; ++b) {
        const double w = static_cast<double>(histogram.weight[b]) / 16.0;
        if (w <= 0) continue;
        const double inside = static_cast<double>(histogram.position[b]) / (256.0 * static_cast<double>(histogram.weight[b])) + 0.5 / 256.0;
        const double ev = kExposureHistogramMinEv + (static_cast<double>(b) + inside) / kExposureBinsPerEv;
        const double a = std::max(cum, lo), e = std::min(cum + w, hi);
        if (e > a) { sum += (e - a) * ev; taken += e - a; }
        if (cum <= lo && lo <= cum + w) at_lo = ev;
        cum += w;
    }
    m.valid = true;
    m.mean_ev100 = taken > 0 ? sum / taken : at_lo;
    return m;
}

double exposure_target(double metered_ev100, const Exposure& s) noexcept {
    const double a = static_cast<double>(s.min_ev100.value), b = static_cast<double>(s.max_ev100.value);
    return std::clamp(metered_ev100, std::min(a, b), std::max(a, b)) - static_cast<double>(s.compensation.value);
}

Exposure exposure_in_range(const Exposure& settings) noexcept {
    const Exposure d;
    Exposure o = settings;
    auto fit = [](Param<float>& p, const Param<float>& fallback, float lo, float hi) { p.value = std::isfinite(p.value) ? std::clamp(p.value, lo, hi) : fallback.value; };
    fit(o.compensation, d.compensation, -15, 15);
    fit(o.min_ev100, d.min_ev100, -10, 35);
    fit(o.max_ev100, d.max_ev100, -10, 35);
    fit(o.adapt_brighter, d.adapt_brighter, 0, 60);
    fit(o.adapt_darker, d.adapt_darker, 0, 60);
    fit(o.low_percent, d.low_percent, 0, 100);
    fit(o.high_percent, d.high_percent, 0, 100);
    fit(o.sky_weight, d.sky_weight, 0, 1);
    return o;
}

double adapt_exposure(double current_ev100, double target_ev100, double seconds, double tau_brighter, double tau_darker) noexcept {
    if (!(seconds > 0)) return current_ev100;
    const double tau = target_ev100 > current_ev100 ? tau_brighter : tau_darker;
    if (tau <= 0) return target_ev100;
    return target_ev100 + (current_ev100 - target_ev100) * core::detmath::exp(-seconds / tau);
}

std::uint32_t exposure_mean_passes(std::uint32_t width, std::uint32_t height, std::uint32_t stride) noexcept {
    stride = std::max(1u, stride);
    std::uint32_t w = std::max(1u, ((width + stride - 1u) / stride + 3u) / 4u), h = std::max(1u, ((height + stride - 1u) / stride + 3u) / 4u), passes = 2;
    while (w > 1 || h > 1) { w = std::max(1u, (w + 3u) / 4u); h = std::max(1u, (h + 3u) / 4u); ++passes; }
    return passes;
}

bool Renderer::exposure_pipelines_ready(const RenderSettings& settings) {
    const bool use_mean = settings.exposure_metering == ExposureMeteringMode::Mean || !exposure_pipeline_.described();
    if (use_mean) return exposure_mean_log_ != nullptr && exposure_mean_down_ != nullptr && exposure_mean_log_->ready_off_frame() && exposure_mean_down_->ready_off_frame();
    const bool histogram = exposure_pipeline_.ready_off_frame();
    return exposure_reduce_pipeline_.ready_off_frame() && histogram;
}

bool Renderer::exposure_pipelines_failed(const RenderSettings& settings) const noexcept {
    if (settings.exposure_metering == ExposureMeteringMode::Mean || !exposure_pipeline_.described()) return exposure_mean_log_ == nullptr || exposure_mean_down_ == nullptr || exposure_mean_log_->lazy.failed() || exposure_mean_down_->lazy.failed();
    return exposure_pipeline_.failed() || exposure_reduce_pipeline_.failed();
}

bool Renderer::init_exposure(std::string& error) {
    JAGE_PROFILE_ZONE("renderer.init-exposure", "renderer");
    const r::Capabilities& caps = device_.capabilities();
    const r::RecordGroup group(post_pipeline_group());
    if (caps.compute && caps.compute_buffers) {
        exposure_cs_ = std::make_unique<Shader>();
        exposure_reduce_cs_ = std::make_unique<Shader>();
        if (!build_shader(device_, "exposure.slang", "csHistogram", r::ShaderStage::Compute, *exposure_cs_, error)) return false;
        if (!build_shader(device_, "exposure.slang", "csReduce", r::ShaderStage::Compute, *exposure_reduce_cs_, error)) return false;
        slot_exposure_groups_ = exposure_cs_->slot("gGroups");
        slot_exposure_reduce_groups_ = exposure_reduce_cs_->slot("gGroups");
        slot_exposure_reduce_bins_ = exposure_reduce_cs_->slot("gBins");
        r::ComputePipelineDesc cd;
        cd.compute = exposure_cs_->object.get();
        cd.name = "renderer-exposure-histogram";
        exposure_pipeline_.describe(device_, cd);
        cd.compute = exposure_reduce_cs_->object.get();
        cd.name = "renderer-exposure-reduce";
        exposure_reduce_pipeline_.describe(device_, cd);
    }
    if (caps.hdr_targets && device_.supports_format(r::Format::RGBA16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled)) {
        exposure_mean_log_ = fullscreen_program("exposure_mean.slang", "fsLogLuminance", r::Format::RGBA16Float, 1, Blend::None, error);
        exposure_mean_down_ = fullscreen_program("exposure_mean.slang", "fsDownsampleMean", r::Format::RGBA16Float, 1, Blend::None, error);
        if (exposure_mean_log_ == nullptr || exposure_mean_down_ == nullptr) return false;
    }
    return true;
}

void Renderer::destroy_exposure() {
    for (ExposureReadback& rb : exposure_readbacks_) if (rb.buffer.valid()) device_.destroy(rb.buffer);
    exposure_readbacks_.clear();
    exposure_pipeline_.release();
    exposure_reduce_pipeline_.release();
}

void Renderer::restart_exposure() noexcept {
    exposure_started_ = false;
    exposure_start_ = {};
    exposure_place_ = {};
    for (ExposureReadback& rb : exposure_readbacks_) rb.pending = false;
}

MeteredExposure Renderer::exposure_place() const noexcept {
    const auto& m = camera_.world.m;
    return {0, {static_cast<double>(m[12]) + static_cast<double>(render_origin_.x), static_cast<double>(m[13]) + static_cast<double>(render_origin_.y), static_cast<double>(m[14]) + static_cast<double>(render_origin_.z)},
            {static_cast<float>(-m[8]), static_cast<float>(-m[9]), static_cast<float>(-m[10])}, true};
}

void Renderer::note_partial_picture() noexcept {
    for (ExposureReadback& rb : exposure_readbacks_) if (rb.pending && rb.device_frame == device_.frame_index()) rb.partial = true;
}

void Renderer::reset_exposure() noexcept {
    restart_exposure();
    stats_.exposure_ev100 = RenderStats{}.exposure_ev100;
}

void Renderer::reset_history() noexcept {
    reset_gather();
    reset_exposure();
    temporal_cut_ = true;
    cut_reflections();
    for (auto& [entity, lower] : lower_temporal_) lower.cut = true;
    if (contact_shadows_) contact_shadows_->reset_history();
    for (const std::unique_ptr<RendererFeature>& f : features_) f->reset_history();
}

void Renderer::reset_contact_shadows_history() noexcept {
    if (contact_shadows_) contact_shadows_->reset_history();
}

bool Renderer::exposure_wants_depth(const RenderSettings& settings) const noexcept {
    return !capturing_ && !secondary_ && settings.auto_exposure && scene_hdr_active(settings) && (exposure_pipeline_.described() || exposure_mean_log_ != nullptr) && camera_.camera.exposure_mode == ExposureMode::Auto && post_.exposure.sky_weight.value < 1.0f;
}

void Renderer::resolve_frame_exposure(ecs::World& world, const RenderSettings& settings) {
    if (!camera_.valid) return;
    if (!settings.auto_exposure || !scene_hdr_active(settings) || camera_.camera.exposure_mode != ExposureMode::Auto) { resolve_exposure(Exposure{}, settings); return; }
    std::vector<std::uint64_t> unbound;  // record_frame's evaluate reports them
    const PostSettings frame = volumes_.evaluate(world, {camera_.world.m[12] + render_origin_.x, camera_.world.m[13] + render_origin_.y, camera_.world.m[14] + render_origin_.z}, nullptr, [this, &world](std::uint64_t e) { return held_count_.load(std::memory_order_acquire) != 0 && is_entity_held(world.id(), e); }, &unbound);
    resolve_exposure(exposure_in_range(frame.exposure), settings);
}

void Renderer::resolve_exposure(const Exposure& ex, const RenderSettings& settings) {
    JAGE_PROFILE_ZONE("renderer.exposure", "renderer");
    const auto start = std::chrono::steady_clock::now();
    exposure_resolved_ = frame_;
    const Camera& cam = camera_.camera;
    const double own = own_ev100(cam);
    const bool metering = settings.auto_exposure && scene_hdr_active(settings) && (exposure_pipeline_.described() || exposure_mean_log_ != nullptr) && cam.exposure_mode == ExposureMode::Auto;
    if (camera_.entity != exposure_camera_ || extractor_.world_changed()) { exposure_camera_ = camera_.entity; restart_exposure(); }
    if (exposure_started_ && !std::isfinite(exposure_ev100_)) restart_exposure();
    exposure_ruled_ = false;
    if (settings.exposure_seconds >= 0) {
        std::array<double, 25> rule{camera_compensation(cam)};
        std::size_t at = 1;
        for (const Param<float>* p : {&ex.compensation, &ex.min_ev100, &ex.max_ev100, &ex.adapt_brighter, &ex.adapt_darker, &ex.low_percent, &ex.high_percent, &ex.sky_weight}) rule[at++] = static_cast<double>(p->value);
        const auto place = static_cast<std::ptrdiff_t>(at);
        for (const float v : camera_.world.m) rule[at++] = static_cast<double>(v);
        exposure_ruled_ = rule != exposure_rule_ && std::equal(rule.begin() + place, rule.end(), exposure_rule_.begin() + place);
        exposure_rule_ = rule;
    }
    if (!metering) {
        restart_exposure();
    } else {
        const double compensation = camera_compensation(cam);
        const double brighter = static_cast<double>(ex.adapt_brighter.value), darker = static_cast<double>(ex.adapt_darker.value);
        ExposureStart& begun = exposure_start_;
        const MeteredExposure here = exposure_place();
        if (!exposure_started_ && begun.frames == 0 && settings.exposure_known.valid && same_place(settings.exposure_known, here)) {
            exposure_started_ = begun.known = true;
            exposure_ev100_ = settings.exposure_known.ev100;
            exposure_target_ = exposure_metered_ = static_cast<float>(exposure_ev100_);
            exposure_real_ = settings.exposure_seconds >= 0;
            exposure_seconds_ = exposure_real_ ? settings.exposure_seconds : settings.time_seconds;
        }
        // a camera that moves off ends the start, one set to another place starts there
        if (begun.frames != 0 && !same_place(begun.from, here)) { begun.known = false; begun.left = begun.left || !settings.exposure_at_once; }
        if (begun.frames == 0 || settings.exposure_at_once) begun.from = here;
        ++begun.frames;
        bool whole = false;
        ExposureRest& rest = exposure_rest_;
        if (settings.exposure_seconds >= 0 && settings.exposure_since != rest.since) { rest = {}; rest.since = rest.from = settings.exposure_since; rest.ev = exposure_ev100_; }
        const std::uint64_t now = device_.frame_index();
        const std::uint64_t fif = device_.frames_in_flight();
        std::vector<ExposureReadback*> ready;
        // asked once its frame is past, read once the frames in flight are and the device answered
        for (ExposureReadback& rb : exposure_readbacks_) {
            if (!rb.pending || now <= rb.device_frame) continue;
            rb.read.ask(device_, rb.buffer);
            if (now >= rb.device_frame + fif && rb.read.ready(device_)) ready.push_back(&rb);
        }
        std::sort(ready.begin(), ready.end(), [](const ExposureReadback* a, const ExposureReadback* b) { return a->device_frame < b->device_frame; });
        for (ExposureReadback* rb : ready) {
            rb->pending = false;
            rb->read.clear();
            // what still lacks something says nothing against the known value
            if (begun.known && rb->partial) { exposure_seconds_ = rb->seconds; exposure_real_ = rb->real; continue; }
            const bool starts = !begun.whole && !begun.known && !begun.left;
            if (!rb->partial) { begun.whole = true; begun.known = false; }
            ExposureMetering m;
            const void* p = device_.map(rb->buffer);
            if (p == nullptr) continue;
            if (rb->mean_mode) {
                std::uint16_t h[4] = {};
                std::memcpy(h, p, sizeof h);
                device_.unmap(rb->buffer);
                const float ev = half_to_float_exp(h[0]), w = half_to_float_exp(h[1]);
                if (std::isfinite(ev) && std::isfinite(w) && w > 0.0f) {
                    m.valid = true;
                    m.mean_ev100 = static_cast<double>(ev);
                    m.weight = static_cast<double>(w);
                }
            } else {
                ExposureHistogram h;
                std::memcpy(h.weight.data(), p, kExposureBins * 4);
                std::memcpy(h.position.data(), static_cast<const std::uint8_t*>(p) + kExposureBins * 4, kExposureBins * 4);
                device_.unmap(rb->buffer);
                m = meter_exposure(h, static_cast<double>(ex.low_percent.value), static_cast<double>(ex.high_percent.value));
            }
            if (!m.valid) continue;
            const double target = exposure_target(m.mean_ev100, ex) - compensation;
            // two clocks have no time between them
            const double past = rb->real == exposure_real_ ? rb->seconds - exposure_seconds_ : 0;
            const bool stands = rb->real && rb->seconds >= rest.since;
            const double slowest = stands ? kExposureRestTau : std::numeric_limits<double>::infinity();
            if (!exposure_started_ || rb->at_once || (starts && std::fabs(target - exposure_ev100_) > kExposureStartEv)) exposure_ev100_ = target;
            else if (!rb->real || !rest.done) exposure_ev100_ = adapt_exposure(exposure_ev100_, target, past, std::min(brighter, slowest), std::min(darker, slowest));
            // a view that stands ends at the metering itself
            if (rb->real && !rest.done && std::fabs(target - exposure_ev100_) < kExposureSettledEv) exposure_ev100_ = target;
            if (stands) {
                rest.low = rest.metered ? std::min(rest.low, target) : target;
                rest.high = rest.metered ? std::max(rest.high, target) : target;
                rest.metered = true;
            }
            exposure_started_ = true;
            exposure_seconds_ = rb->seconds;
            exposure_real_ = rb->real;
            exposure_metered_ = static_cast<float>(m.mean_ev100);
            exposure_target_ = static_cast<float>(target);
            exposure_latency_ = static_cast<std::uint32_t>(now - rb->device_frame);
            if (!rb->partial) { exposure_place_ = rb->place; exposure_place_.ev100 = target; whole = rb->real; }
        }
        // each second: at rest once it moved nothing one sees, and after five time constants in any case; one metering that holds is taken as it is
        if (settings.exposure_seconds - rest.from >= 1 && rest.metered && !rest.done) {
            rest.done = std::fabs(exposure_ev100_ - rest.ev) < kExposureStillEv || settings.exposure_seconds - rest.since >= 5 * std::min(std::max(brighter, darker), kExposureRestTau);
            if (rest.done) exposure_ev100_ = std::clamp(exposure_ev100_, rest.low, rest.high);
            rest.from = settings.exposure_seconds;
            rest.ev = exposure_ev100_;
            rest.metered = false;
        }
        if (whole && rest.done) exposure_place_.ev100 = exposure_ev100_;
        if (!exposure_started_) {
            const double a = static_cast<double>(ex.min_ev100.value), b = static_cast<double>(ex.max_ev100.value);
            exposure_ev100_ = std::clamp(own, std::min(a, b), std::max(a, b));
            exposure_target_ = static_cast<float>(exposure_ev100_);
        }
    }
    exposure_cpu_ns_ = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
}

double Renderer::camera_frame_ev100(const RenderSettings& settings) const noexcept {
    const Camera& cam = camera_.camera;
    const double own = own_ev100(cam);
    const bool metering = settings.auto_exposure && scene_hdr_active(settings) && (exposure_pipeline_.described() || exposure_mean_log_ != nullptr) && cam.exposure_mode == ExposureMode::Auto;
    if (capturing_) return capture_frame_ev100_;
    if (!metering) return own;
    return secondary_ && !exposure_started_ ? own : exposure_ev100_;
}

double Renderer::probe_frame_ev100(const RenderSettings& settings) const noexcept {
    bool automatic = false, metered = false;
    (void)probe_capture_stops(settings, automatic, metered);
    return metered ? exposure_ev100_ : own_ev100(camera_.camera);
}

void Renderer::prepare_exposure(ecs::World& world, const RenderSettings& settings) {
    (void)world;
    post_.exposure = exposure_in_range(post_.exposure);
    const Camera& cam = camera_.camera;
    const double own = own_ev100(cam);
    const bool metering = settings.auto_exposure && scene_hdr_active(settings) && (exposure_pipeline_.described() || exposure_mean_log_ != nullptr) && cam.exposure_mode == ExposureMode::Auto;
    double ev = own;
    if (capturing_) {
        ev = own;
    } else if (secondary_) {
        ev = metering && exposure_started_ ? exposure_ev100_ : own;
        if (drawing_picture_ != nullptr) drawing_picture_->ev100 = static_cast<float>(ev);
    } else {
        if (exposure_resolved_ != frame_) resolve_exposure(post_.exposure, settings);
        if (metering) ev = exposure_ev100_;
        stats_.exposure_auto = metering;
        if (exposure_comes_) exposure_start_.frames = 0;
        // without a metering under way nothing waits for one
        const bool comes = metering && (exposure_start_.frames <= 1 || std::any_of(exposure_readbacks_.begin(), exposure_readbacks_.end(), [](const ExposureReadback& rb) { return rb.pending; }));
        stats_.exposure_waits = comes && !exposure_start_.whole;
        stats_.exposure_unmetered = comes && !exposure_started_ && !exposure_start_.whole;
        stats_.exposure_known = comes && exposure_start_.known;
        stats_.exposure_place = metering ? exposure_place_ : MeteredExposure{};
        stats_.exposure_settles = metering && settings.exposure_seconds >= 0 && !exposure_rest_.done && static_cast<float>(ev) != exposure_target_;
        stats_.exposure_ev100 = static_cast<float>(ev);
        stats_.exposure_target_ev100 = metering ? exposure_target_ : static_cast<float>(ev);
        stats_.exposure_metered_ev100 = metering ? exposure_metered_ : static_cast<float>(ev);
        stats_.exposure_latency = exposure_latency_;
        stats_.exposure_cpu_ns = exposure_cpu_ns_;
        stats_.exposure_histogram = false;
        stats_.exposure_mean = false;
        stats_.exposure_samples = 0;
    }
    frame_ev100_ = static_cast<float>(ev);
    frame_pre_exposure_ = pre_exposure_scale(ev);
}

float Renderer::unmetered_pre_exposure(const Camera& camera) noexcept { return pre_exposure_scale(own_ev100(camera)); }

void Renderer::add_exposure_passes(rg::Graph& graph, rg::TextureId scene, rg::TextureId depth, const RenderSettings& settings) {
    if (exposure_comes_ || capturing_ || secondary_ || reference_frame_ || !settings.auto_exposure || !scene_hdr_active(settings) || camera_.camera.exposure_mode != ExposureMode::Auto || !scene.valid()) return;
    const bool use_mean = settings.exposure_metering == ExposureMeteringMode::Mean || !exposure_pipeline_.described();
    if (use_mean && (exposure_mean_log_ == nullptr || exposure_mean_down_ == nullptr)) return;
    if (!use_mean && !exposure_pipeline_.described()) return;
    const std::uint32_t w = settings.width, h = settings.height;
    const float sky = std::clamp(post_.exposure.sky_weight.value, 0.0f, 1.0f);
    const bool use_depth = sky < 1.0f && depth.valid();
    ExposureReadback* slot = nullptr;
    for (ExposureReadback& rb : exposure_readbacks_) if (!rb.pending && !rb.read.open(device_)) { slot = &rb; break; }
    if (slot == nullptr) {
        r::BufferDesc bd;
        bd.size = kHistogramBytes;
        bd.memory = r::MemoryKind::Readback;
        bd.usage = r::BufferUsage::CopyDest;
        bd.name = "exposure-readback";
        exposure_readbacks_.emplace_back().buffer = device_.create_buffer(bd);
        slot = &exposure_readbacks_.back();
    }
    slot->pending = true;
    slot->read.clear();
    slot->device_frame = device_.frame_index();
    slot->real = settings.exposure_seconds >= 0;
    slot->seconds = slot->real ? settings.exposure_seconds : settings.time_seconds;
    slot->at_once = !exposure_start_.known && (settings.exposure_at_once || exposure_ruled_);
    slot->partial = false;
    slot->place = exposure_place();
    slot->pre_ev100 = frame_ev100_;
    slot->mean_mode = use_mean;
    const r::BufferHandle readback = slot->buffer;
    const double offset = log2_of(kReferenceLuminance / (0.18 * 1.2)) - (kReferenceEv100 - static_cast<double>(frame_ev100_));
    if (use_mean) {
        const std::uint32_t stride = std::max(1u, settings.exposure_metering_stride);
        const std::uint32_t sw = (w + stride - 1u) / stride, sh = (h + stride - 1u) / stride;
        std::uint32_t cw = std::max(1u, (sw + 3u) / 4u), ch = std::max(1u, (sh + 3u) / 4u);
        auto mean_tex = [&](std::uint32_t tw, std::uint32_t th, std::string_view name, bool copy_src) {
            r::TextureDesc td;
            td.width = std::max(1u, tw); td.height = std::max(1u, th);
            td.format = r::Format::RGBA16Float;
            td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | (copy_src ? r::TextureUsage::CopySource : 0u);
            td.name = name;
            return graph.create_texture(td);
        };
        rg::TextureId cur = mean_tex(cw, ch, "exposure-mean-0", cw == 1u && ch == 1u);
        const std::uint32_t sky_q = use_depth ? jage::core::saturate_cast<std::uint32_t>(std::round(sky * 16.0f)) : 16u;
        const float far_d = camera_.camera.far_plane * 0.9999f;
        const float ev_off = static_cast<float>(offset);
        add_fullscreen_pass(graph, "exposure-mean-log", exposure_mean_log_, {scene, use_depth ? depth : rg::TextureId{}}, cur, cw, ch,
            [w, h, cw, ch, sky_q, use_depth, ev_off, far_d, stride](const std::uint32_t* idx, std::uint32_t, std::uint8_t* out) {
                const MeanExposurePush q{idx[0], use_depth ? idx[1] : idx[0], w, h, cw, ch, sky_q, use_depth ? 1u : 0u, ev_off, far_d, stride, 0};
                std::memcpy(out, &q, sizeof q);
                return sizeof q;
            });
        std::uint32_t step = 1;
        while (cw > 1 || ch > 1) {
            const std::uint32_t pw = cw, ph = ch;
            cw = std::max(1u, (cw + 3u) / 4u);
            ch = std::max(1u, (ch + 3u) / 4u);
            const rg::TextureId next = mean_tex(cw, ch, "exposure-mean", cw == 1u && ch == 1u);
            add_fullscreen_pass(graph, "exposure-mean-" + std::to_string(step++), exposure_mean_down_, {cur}, next, cw, ch,
                [pw, ph, cw, ch](const std::uint32_t* idx, std::uint32_t, std::uint8_t* out) {
                    const MeanExposurePush q{idx[0], idx[0], pw, ph, cw, ch, 16u, 0u, 0.0f, 0.0f, 1u, 0};
                    std::memcpy(out, &q, sizeof q);
                    return sizeof q;
                });
            cur = next;
        }
        rg::PassDesc p;
        p.name = "exposure-mean-readback";
        p.queue = r::QueueType::Copy;
        p.reads = {rg::ResourceUse{cur, rg::Access::CopySource}};
        p.side_effects = true;
        p.execute = [cur, readback](rg::PassContext& ctx) {
            r::TextureRegion all;
            ctx.list.copy_texture_to_buffer(ctx.texture(cur), all, readback, 0, r::texture_copy_pitch(8));
        };
        (void)graph.add_pass(std::move(p));
        stats_.exposure_mean = true;
        stats_.exposure_histogram = false;
        stats_.exposure_samples = sw * sh;
        return;
    }
    const double pixels = static_cast<double>(w) * static_cast<double>(h);
    std::uint32_t stride = std::max(1u, settings.exposure_metering_stride);
    while (pixels / (static_cast<double>(stride) * static_cast<double>(stride)) > kMaxHistogramSamples) ++stride;
    const std::uint32_t sw = (w + stride - 1) / stride, sh = (h + stride - 1) / stride;
    const std::uint32_t gx = (sw + kGroupSamples - 1) / kGroupSamples, gy = (sh + kGroupSamples - 1) / kGroupSamples;
    r::BufferDesc bins_desc;
    bins_desc.size = kHistogramBytes;
    bins_desc.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
    bins_desc.name = "exposure-bins";
    const rg::BufferId bins = graph.create_buffer(bins_desc);
    r::BufferDesc groups_desc;
    groups_desc.size = static_cast<std::uint64_t>(gx) * gy * kHistogramBytes;
    groups_desc.usage = r::BufferUsage::Storage;
    groups_desc.name = "exposure-groups";
    const rg::BufferId groups = graph.create_buffer(groups_desc);
    {
        rg::PassDesc p;
        p.name = "exposure-histogram";
        p.reads = {rg::ResourceUse{scene, rg::Access::ShaderRead}};
        if (use_depth) p.reads.push_back(rg::ResourceUse{depth, rg::Access::ShaderRead});
        p.writes = {rg::ResourceUse{groups, rg::Access::ShaderWrite}};
        HistogramPush push{0, 0, stride, use_depth ? jage::core::saturate_cast<std::uint32_t>(std::round(sky * 16.0f)) : 16u, static_cast<float>(offset), camera_.camera.far_plane * 0.9999f, w, h, gx, gx * gy, 0, 0};
        p.execute = [this, groups, scene, depth, use_depth, push, gx, gy](rg::PassContext& ctx) {
            HistogramPush q = push;
            q.source = device_.bindless_index(ctx.texture(scene));
            q.depth = use_depth ? device_.bindless_index(ctx.texture(depth)) : q.source;
            ctx.list.set_pipeline(exposure_pipeline_.get());
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, slot_exposure_groups_, ctx.buffer(groups), 0);
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&q), sizeof q));
            ctx.list.dispatch(gx, gy, 1);
        };
        (void)graph.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "exposure-reduce";
        p.reads = {rg::ResourceUse{groups, rg::Access::ShaderRead}};
        p.writes = {rg::ResourceUse{bins, rg::Access::ShaderWrite}};
        HistogramPush push{};
        push.groups_x = gx; push.groups = gx * gy;
        p.execute = [this, groups, bins, push](rg::PassContext& ctx) {
            ctx.list.set_pipeline(exposure_reduce_pipeline_.get());
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, slot_exposure_reduce_groups_, ctx.buffer(groups), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, slot_exposure_reduce_bins_, ctx.buffer(bins), 0);
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
            ctx.list.dispatch(2 * kExposureBins, 1, 1);
        };
        (void)graph.add_pass(std::move(p));
    }
    {
        rg::PassDesc p;
        p.name = "exposure-readback";
        p.queue = r::QueueType::Copy;
        p.reads = {rg::ResourceUse{bins, rg::Access::CopySource}};
        p.side_effects = true;
        p.execute = [bins, readback](rg::PassContext& ctx) { ctx.list.copy_buffer(ctx.buffer(bins), 0, readback, 0, kHistogramBytes); };
        (void)graph.add_pass(std::move(p));
    }
    stats_.exposure_histogram = true;
    stats_.exposure_samples = sw * sh;
}

}  // namespace jage::renderer
