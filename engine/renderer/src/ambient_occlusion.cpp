// source: own, manual 15 "Ambient occlusion"

// Ground truth ambient occlusion (manual 15, "Ambient occlusion"): horizon search over the depth pyramid, edge-aware filters, history.
#include "jage/renderer/ambient_occlusion.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <span>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/renderer/renderer_settings.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;
using core::json::Value;

namespace {
const char* const kShader = "ambient_occlusion.slang";
const char* const kEntries[] = {"fsHorizon", "fsSpatialH", "fsSpatialV", "fsTemporal", "fsUpsample"};
bool searches(const char* entry) { return entry == kEntries[0] || entry == kEntries[4]; }  // the entries that read the depth pyramid
constexpr float kTemporalBlend = 0.1f;      // the new frame's weight over the history
constexpr float kDepthTolerance = 0.01f;    // of the view depth: a texel farther from the surface's plane lies on another one
constexpr float kMaxRadiusShare = 0.25f;    // the search radius at most this share of the prepass height in pixels

static_assert(sizeof(AmbientOcclusionParameters) == 16 * 16 + sizeof(DepthPyramidInfo));

void put(float (&dst)[4], float x, float y, float z, float w) { dst[0] = x; dst[1] = y; dst[2] = z; dst[3] = w; }

bool read_bool(const Value* v, bool& out) {
    if (v == nullptr) return true;
    if (v->type() == core::json::Type::Bool) { out = v->as_bool(); return true; }
    if (v->type() == core::json::Type::Int || v->type() == core::json::Type::Double) { out = v->as_double() != 0; return true; }
    return false;
}
bool read_float(const Value* v, float& out) {
    if (v == nullptr) return true;
    if (v->type() != core::json::Type::Int && v->type() != core::json::Type::Double) return false;
    const double d = v->as_double();
    if (!std::isfinite(d)) return false;
    out = static_cast<float>(std::clamp(d, -1.0e30, 1.0e30));
    return true;
}
float length3(const float (&v)[4]) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
}  // namespace

bool parse_ambient_occlusion_form(std::string_view name, AmbientOcclusionForm& out) noexcept {
    if (name == "off") out = AmbientOcclusionForm::Off;
    else if (name == "half") out = AmbientOcclusionForm::Half;
    else if (name == "full") out = AmbientOcclusionForm::Full;
    else return false;
    return true;
}

std::string_view ambient_occlusion_form_name(AmbientOcclusionForm form) noexcept {
    switch (form) {
        case AmbientOcclusionForm::Off: return "off";
        case AmbientOcclusionForm::Half: return "half";
        case AmbientOcclusionForm::Full: return "full";
    }
    return "full";
}

AmbientOcclusionBudget ambient_occlusion_budget(AmbientOcclusionForm form) noexcept {
    switch (form) {
        case AmbientOcclusionForm::Off: return {0, 0, 1};
        case AmbientOcclusionForm::Half: return {1, 8, 2};  // one slice a frame, the history gathers the others
        case AmbientOcclusionForm::Full: return {2, 8, 2};
    }
    return {0, 0, 1};
}

float ambient_occlusion_multi_bounce(float visibility, float albedo) noexcept {
    const float a = 2.0404f * albedo - 0.3324f, b = -4.7951f * albedo + 0.6417f, c = 2.7552f * albedo + 0.6903f;
    return std::max(visibility, ((visibility * a + b) * visibility + c) * visibility);
}

bool ambient_occlusion_settings_from_json(const Value& v, AmbientOcclusionSettings& s, std::string& error) {
    // Read aliases first so an explicit lower-case setting takes precedence.
    if (!read_float(v.find("Intensity"), s.intensity)) { error = "Intensity"; return false; }
    if (!read_float(v.find("Radius"), s.radius)) { error = "Radius"; return false; }
    if (!read_float(v.find("Falloff"), s.max_distance)) { error = "Falloff"; return false; }
    if (const Value* x = v.find("Downsample")) { bool d = false; if (!read_bool(x, d)) { error = "Downsample"; return false; } if (d) s.max_form = AmbientOcclusionForm::Half; }
    if (!read_float(v.find("intensity"), s.intensity)) { error = "intensity"; return false; }
    if (!read_float(v.find("radius"), s.radius)) { error = "radius"; return false; }
    if (!read_float(v.find("falloff"), s.falloff)) { error = "falloff"; return false; }
    if (!read_float(v.find("max_distance"), s.max_distance)) { error = "max_distance"; return false; }
    if (!read_bool(v.find("temporal"), s.temporal)) { error = "temporal"; return false; }
    if (const Value* x = v.find("max_form")) { if (x->type() != core::json::Type::String || !parse_ambient_occlusion_form(x->as_string(), s.max_form)) { error = "max_form"; return false; } }
    s.intensity = std::clamp(s.intensity, 0.0f, 16.0f);
    s.radius = std::clamp(s.radius, 0.01f, 1000.0f);
    s.falloff = std::clamp(s.falloff, 0.01f, 1.0f);
    s.max_distance = std::clamp(s.max_distance, 0.1f, 1.0e7f);
    return true;
}

Value ambient_occlusion_settings_to_json(const AmbientOcclusionSettings& s) {
    core::json::Object o;
    o.emplace_back("intensity", Value(static_cast<double>(s.intensity)));
    o.emplace_back("radius", Value(static_cast<double>(s.radius)));
    o.emplace_back("falloff", Value(static_cast<double>(s.falloff)));
    o.emplace_back("max_distance", Value(static_cast<double>(s.max_distance)));
    o.emplace_back("temporal", Value(s.temporal));
    o.emplace_back("max_form", Value(std::string(ambient_occlusion_form_name(s.max_form))));
    return Value(std::move(o));
}

static float thickness_at_three_metres(const RenderSettings& settings) noexcept {
    const float t = settings.ao_thickness;
    return t > 0 && std::isfinite(t) ? t : kAoThickness;
}

AmbientOcclusionParameters ambient_occlusion_parameters(const AmbientOcclusionSettings& s, AmbientOcclusionForm form, const FeatureFrame& frame, const DepthPyramidLayout& pyramid, bool history, std::uint32_t phase) noexcept {
    AmbientOcclusionParameters b{};
    const AmbientOcclusionBudget budget = ambient_occlusion_budget(form);
    const Camera& cam = frame.camera.camera;
    Mat4 turn = frame.view;
    turn.at(0, 3) = turn.at(1, 3) = turn.at(2, 3) = 0;
    const Mat4& p = frame.projection;
    const float n = cam.near_plane, f = cam.far_plane;
    schema::Vec3 corner, across, down;
    if (cam.orthographic) {
        corner = {(-1 - p.at(0, 3)) / p.at(0, 0), (1 - p.at(1, 3)) / p.at(1, 1), 0};
        across = {2 / p.at(0, 0), 0, 0};
        down = {0, -2 / p.at(1, 1), 0};
    } else {
        corner = {n * (p.at(0, 2) - 1) / p.at(0, 0), n * (p.at(1, 2) + 1) / p.at(1, 1), -n};
        across = {2 * n / p.at(0, 0), 0, 0};
        down = {0, -2 * n / p.at(1, 1), 0};
    }
    auto to_world = [&turn](float (&dst)[4], const schema::Vec3& v) {
        for (int j = 0; j < 3; ++j) dst[j] = turn.at(0, j) * v.x + turn.at(1, j) * v.y + turn.at(2, j) * v.z;
        dst[3] = 0;
    };
    to_world(b.top_left, corner);
    to_world(b.x_extent, across);
    to_world(b.y_extent, down);
    to_world(b.z_extent, {0, 0, -f});
    const float lx = length3(b.x_extent), ly = length3(b.y_extent);
    put(b.right, b.x_extent[0] / lx, b.x_extent[1] / lx, b.x_extent[2] / lx, 0);
    put(b.down, b.y_extent[0] / ly, b.y_extent[1] / ly, b.y_extent[2] / ly, 0);
    const std::uint32_t w = frame.width, h = frame.height;
    const std::uint32_t aw = (w + budget.divider - 1) / budget.divider, ah = (h + budget.divider - 1) / budget.divider;
    put(b.proj, 1 / n, 1 / f, cam.orthographic ? 1.0f : 0.0f, f);
    put(b.target, static_cast<float>(aw), static_cast<float>(ah), 1.0f / static_cast<float>(aw), 1.0f / static_cast<float>(ah));
    put(b.source, static_cast<float>(w), static_cast<float>(h), 1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h));
    const float pixels_per_metre = 0.5f * static_cast<float>(h) * p.at(1, 1);
    put(b.ao, s.radius, s.falloff, pixels_per_metre, kMaxRadiusShare * static_cast<float>(h));
    b.shape[0] = s.intensity; b.shape[1] = s.max_distance; b.shape[2] = static_cast<float>(budget.divider);
    b.steps = budget.steps;
    // the rotation and step offsets walk the golden ratio and the plastic number per frame while the history accumulates them
    const bool moving_noise = s.temporal && (history || frame.temporal);
    const double i = moving_noise ? static_cast<double>(phase % 4096u) : 0.0;
    b.noise[0] = static_cast<float>(std::fmod(i * 0.6180339887498949, 1.0));
    b.noise[1] = static_cast<float>(std::fmod(i * 0.7548776662466927, 1.0));
    b.slices = budget.slices;
    b.thickness = thickness_at_three_metres(frame.settings);
    if (history && !cam.orthographic) {
        const Mat4 inv = frame.view.inverse_rigid();
        const Mat4 to_prev = frame.prev_raster_view_projection * Mat4::translation(inv.at(0, 3), inv.at(1, 3), inv.at(2, 3));
        for (int c = 0; c < 4; ++c) { b.prev_row0[c] = to_prev.at(0, c); b.prev_row1[c] = to_prev.at(1, c); b.prev_row3[c] = to_prev.at(3, c); }
    }
    put(b.temporal, kTemporalBlend, kDepthTolerance, history && !cam.orthographic ? 1.0f : 0.0f, 0);
    b.pyramid = depth_pyramid_info(pyramid);
    return b;
}

AmbientOcclusionFeature::~AmbientOcclusionFeature() { release_history(); }

void AmbientOcclusionFeature::report(std::string_view message) {
    if (error_ == message) return;
    error_ = message;
    core::emit(core::Severity::Error, "renderer", "ambient occlusion: " + error_);
}

void AmbientOcclusionFeature::release_history() {
    if (device_ != nullptr) for (r::TextureHandle& t : history_) if (t.valid()) device_->destroy(t);
    history_[0] = history_[1] = r::TextureHandle{};
    history_valid_ = false;
    history_width_ = history_height_ = 0;
}

void AmbientOcclusionFeature::prepare(Renderer& renderer, const RenderSettings& settings) {
    device_ = &renderer.device();
    form_ = settings_.intensity > 0.0f ? std::min(settings.ambient_occlusion, settings_.max_form) : AmbientOcclusionForm::Off;  // no prepass either
    if (form_ != AmbientOcclusionForm::Off && !renderer.ao_pyramid_supported()) form_ = AmbientOcclusionForm::Off;
    if (form_ != AmbientOcclusionForm::Off) renderer.set_ao_max_distance(settings_.max_distance);
    // the history is the frame camera's: another camera that leaves the occlusion out keeps it
    if (form_ == AmbientOcclusionForm::Off && history_[0].valid() && renderer.advances_history()) release_history();
}

void AmbientOcclusionFeature::census(Renderer& renderer, const RenderSettings& settings, FeatureCensus&) {
    const bool chain = renderer.depth_pyramid_uses_texture();
    for (const char* entry : kEntries) {
        if (searches(entry) && chain) (void)renderer.ask_fullscreen(kShader, entry, {"JAGE_PYRAMID_TEXTURE=1"});
        else (void)renderer.ask_fullscreen(kShader, entry);
    }
    renderer.ask_depth_pyramid();
    if (settings.ambient_occlusion != AmbientOcclusionForm::Off && renderer.ao_pyramid_supported()) {
        std::string error;
        const bool tex_pyr = renderer.depth_pyramid_uses_texture();
        for (int k = 0; k < 5; ++k) {
            if (searches(kEntries[k]) && tex_pyr) (void)renderer.fullscreen_program_defined(kShader, kEntries[k], {"JAGE_PYRAMID_TEXTURE=1"}, r::Format::RGBA16Float, 1, Renderer::Blend::None, error);
            else (void)renderer.fullscreen_program(kShader, kEntries[k], r::Format::RGBA16Float, 1, Renderer::Blend::None, error);
        }
    }
}

void AmbientOcclusionFeature::record(FeatureFrame& frame) {
    JAGE_PROFILE_ZONE("renderer.ambient_occlusion", "renderer");
    Renderer& renderer = frame.renderer;
    if (form_ == AmbientOcclusionForm::Off) return;
    if (!frame.prepass_depth.valid() || frame.depth_pyramid == nullptr) { if (frame.prepass_depth.valid() && renderer.depth_pyramid_deferred()) return; report("no depth-normals prepass or depth pyramid"); return; }
    AmbientOcclusionSettings s = settings_;
    if (frame.post != nullptr) {
        const float fi = frame.post->ambient_occlusion.intensity.value, fr = frame.post->ambient_occlusion.radius.value;
        s.intensity = std::isfinite(fi) ? std::clamp(s.intensity * std::max(0.0f, fi), 0.0f, 16.0f) : s.intensity;
        s.radius = std::isfinite(fr) ? std::clamp(s.radius * fr, 0.01f, 1000.0f) : s.radius;
    }
    if (!(s.intensity > 0.0f)) return;  // nothing occludes: the material's occlusion alone
    const AmbientOcclusionBudget budget = ambient_occlusion_budget(form_);
    const std::uint32_t w = frame.width, h = frame.height;
    const std::uint32_t aw = (w + budget.divider - 1) / budget.divider, ah = (h + budget.divider - 1) / budget.divider;
    // only the frame camera owns the history; a secondary or target camera neither reads nor moves it
    // a reference-offset frame reads the history the frame it draws again read and advances none of it
    const bool reference = frame.history && !frame.advance_history;
    if (frame.history && !reference) orthographic_ = frame.camera.camera.orthographic;
    const bool temporal = settings_.temporal && frame.history && !frame.camera.camera.orthographic && (!reference || (history_width_ == aw && history_height_ == ah));
    if (frame.history && !reference && !temporal && history_[0].valid()) release_history();
    if (temporal && !reference && (history_width_ != aw || history_height_ != ah)) {
        release_history();
        for (r::TextureHandle& t : history_) {
            r::TextureDesc td;
            td.width = aw; td.height = ah;
            td.format = r::Format::RGBA16Float;
            td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            td.name = "ao-history";
            t = renderer.device().create_texture(td);
        }
        history_state_[0] = history_state_[1] = r::ResourceState::Undefined;
        history_width_ = aw; history_height_ = ah;
    }
    const std::uint64_t world = frame.world.id();
    const float thickness = thickness_at_three_metres(frame.settings);
    if (temporal && !reference && thickness != history_thickness_) reset_history();
    const bool use_history = reference ? temporal && thickness == history_thickness_ && history_used_ && history_valid_ && history_frame_ == frame.frame_index && history_world_ == world && history_camera_ == frame.camera.entity
                                       : temporal && history_valid_ && history_frame_ + 1 == frame.frame_index && history_world_ == world && history_camera_ == frame.camera.entity;
    if (temporal && !reference && !use_history) history_phase_ = 0;
    if (frame.history && !reference) history_used_ = use_history;
    const std::uint32_t phase = reference && history_phase_ > 0 ? history_phase_ - 1 : history_phase_;
    const AmbientOcclusionParameters block = ambient_occlusion_parameters(s, form_, frame, frame.depth_pyramid->layout, use_history, frame.temporal ? frame.jitter.phase : phase);
    const rg::BufferId params = renderer.frame_constants(frame.graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&block), sizeof block), "ao-params");
    const std::uint32_t point = renderer.sampler_index(false, false), linear = renderer.sampler_index(true, false);
    const bool tex_pyramid = frame.depth_pyramid->is_texture();
    auto push = [point, linear](const std::uint32_t* idx, std::uint32_t, std::uint8_t* out) { const std::uint32_t q[8] = {idx[0], idx[1], idx[2], idx[3], point, linear, 0, 0}; std::memcpy(out, q, sizeof q); return sizeof q; };
    auto push_horizon = [point, linear, tex_pyramid](const std::uint32_t* idx, std::uint32_t, std::uint8_t* out) { const std::uint32_t q[8] = {idx[0], idx[1], 0, 0, point, linear, tex_pyramid ? idx[2] : 0u, 0}; std::memcpy(out, q, sizeof q); return sizeof q; };
    auto texture = [&](std::uint32_t tw, std::uint32_t th, std::string_view name) {
        r::TextureDesc td; td.width = tw; td.height = th; td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless; td.name = name;
        return frame.graph.create_texture(td);
    };
    if (programs_owner_ != &renderer || programs_texture_ != tex_pyramid) {
        std::string error;
        for (int k = 0; k < 5; ++k) {
            programs_[k] = (searches(kEntries[k]) && tex_pyramid)
                ? renderer.fullscreen_program_defined(kShader, kEntries[k], {"JAGE_PYRAMID_TEXTURE=1"}, r::Format::RGBA16Float, 1, Renderer::Blend::None, error)
                : renderer.fullscreen_program(kShader, kEntries[k], r::Format::RGBA16Float, 1, Renderer::Blend::None, error);
            if (programs_[k] == nullptr) { report(error); return; }
        }
        programs_owner_ = &renderer;
        programs_texture_ = tex_pyramid;
        error_.clear();
    }
    Renderer::PostProgram* const* programs = programs_;
    bool ready = renderer.program_ready_off_frame(*programs[0]);
    ready = renderer.program_ready_off_frame(*programs[1]) && ready;
    ready = renderer.program_ready_off_frame(*programs[2]) && ready;
    if (temporal) ready = renderer.program_ready_off_frame(*programs[3]) && ready;
    if (budget.divider > 1) ready = renderer.program_ready_off_frame(*programs[4]) && ready;
    if (!ready) return;
    const rg::TextureId depth = frame.prepass_depth, normals = frame.normals;
    const rg::TextureId raw = texture(aw, ah, "ao-horizon"), across = texture(aw, ah, "ao-spatial-h"), filtered = texture(aw, ah, "ao-spatial");
    renderer.add_fullscreen_pass(frame.graph, "ao-horizon", programs[0], {depth, normals, tex_pyramid ? frame.depth_pyramid->texture : rg::TextureId{}, rg::TextureId{}}, raw, aw, ah, push_horizon, params, false, tex_pyramid ? rg::BufferId{} : frame.depth_pyramid->buffer);
    renderer.add_fullscreen_pass(frame.graph, "ao-spatial-h", programs[1], {depth, normals, raw, rg::TextureId{}}, across, aw, ah, push, params);
    renderer.add_fullscreen_pass(frame.graph, "ao-spatial-v", programs[2], {depth, normals, across, rg::TextureId{}}, filtered, aw, ah, push, params);
    rg::TextureId result = filtered;
    if (temporal && reference) {
        // the slot the frame it draws again read; the result is this frame's alone
        const rg::TextureId out = texture(aw, ah, "ao-reference");
        const rg::TextureId old = use_history ? frame.graph.import_texture(history_[history_write_], history_state_[history_write_], "ao-history-previous") : rg::TextureId{};
        renderer.add_fullscreen_pass(frame.graph, "ao-temporal", programs[3], {depth, normals, filtered, use_history ? old : filtered}, out, aw, ah, push, params);
        if (use_history) { frame.graph.export_resource(old, r::ResourceState::ShaderRead); history_state_[history_write_] = r::ResourceState::ShaderRead; }
        result = out;
    } else if (temporal) {
        const std::uint32_t write = history_write_, read = 1u - history_write_;
        const rg::TextureId out = frame.graph.import_texture(history_[write], history_state_[write], "ao-history");
        const rg::TextureId old = use_history ? frame.graph.import_texture(history_[read], history_state_[read], "ao-history-previous") : rg::TextureId{};
        renderer.add_fullscreen_pass(frame.graph, "ao-temporal", programs[3], {depth, normals, filtered, use_history ? old : filtered}, out, aw, ah, push, params);
        frame.graph.export_resource(out, r::ResourceState::ShaderRead);
        history_state_[write] = r::ResourceState::ShaderRead;
        if (use_history) { frame.graph.export_resource(old, r::ResourceState::ShaderRead); history_state_[read] = r::ResourceState::ShaderRead; }
        history_write_ = read;
        history_valid_ = true;
        history_thickness_ = thickness;
        history_frame_ = frame.frame_index;
        history_world_ = world;
        history_camera_ = frame.camera.entity;
        ++history_phase_;
        result = out;
    }
    if (budget.divider > 1) {
        const rg::TextureId full = texture(w, h, "ao-result");
        auto push_upsample = [point, linear, tex_pyramid](const std::uint32_t* idx, std::uint32_t, std::uint8_t* out) { const std::uint32_t q[8] = {idx[0], idx[1], idx[2], 0, point, linear, tex_pyramid ? idx[3] : 0u, 0}; std::memcpy(out, q, sizeof q); return sizeof q; };
        renderer.add_fullscreen_pass(frame.graph, "ao-upsample", programs[4], {depth, normals, result, tex_pyramid ? frame.depth_pyramid->texture : rg::TextureId{}}, full, w, h, push_upsample, params, false, tex_pyramid ? rg::BufferId{} : frame.depth_pyramid->buffer);
        result = full;
    }
    renderer.set_screen_space_occlusion(result, form_);
    error_.clear();
}

namespace {
std::unique_ptr<RendererFeature> make_ambient_occlusion(const Value& d, std::string_view type, std::string& error) {
    AmbientOcclusionSettings s;
    const Value* settings = d.find("settings");
    if (!ambient_occlusion_settings_from_json(settings != nullptr ? *settings : d, s, error)) { error = std::string(type) + ": bad " + error; return nullptr; }
    return std::make_unique<AmbientOcclusionFeature>(s);
}
const FeatureRegistration kAmbientOcclusion{"AmbientOcclusion", [](const Value& d, std::string_view, std::string& error) { return make_ambient_occlusion(d, "AmbientOcclusion", error); }};
const FeatureRegistration kScreenSpaceAmbientOcclusion{"ScreenSpaceAmbientOcclusion", [](const Value& d, std::string_view, std::string& error) { return make_ambient_occlusion(d, "ScreenSpaceAmbientOcclusion", error); }};
}  // namespace

}  // namespace jage::renderer
