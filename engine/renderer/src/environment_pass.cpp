// source: ramamoorthi2001, cigolle2014, eastlake2026, own, manual 15 "The ambient probe beside the frames"

// The environment of a frame: the Environment component or JAGE's default sky, the sky bake, the skybox pass.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <numbers>

#include "jage/renderer/camera_depth.hpp"
#include "shader_internal.hpp"
#include "jage/rhi/webgpu.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/sky_tables.hpp"
#include "jage/weather/weather.hpp"
#include "jage/core/detmath.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
// a presenter's display-scaled values in the shaders' units: 2^(its EV100 - the reference's)
double presented_scale(const FrameOverride& o) { return std::exp2(static_cast<double>(o.exposure_ev100) - kReferenceEv100); }
// mirrors BakePush in environment_bake.slang
struct BakePush {
    std::uint32_t target_size = 0, source = 0, source_size = 0, source_mips = 0, mip = 0, origin_x = 0, origin_y = 0, ambient_mode = 0;
    float intensity = 1;
    std::uint32_t scale = 0, scale_at = 0, pad2 = 0;
    float sky[4] = {}, equator[4] = {}, ground[4] = {};
};
static_assert(sizeof(BakePush) == 96, "BakePush mirrors environment_bake.slang");

constexpr std::uint32_t kMaxReflectionMips = 7;  // levels of a reflection chain: roughness 0 to 1 in six steps

float env_half_to_float(std::uint16_t h) noexcept {
    const std::uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 31u, mant = h & 1023u;
    const float v = exp == 0 ? std::ldexp(static_cast<float>(mant), -24) : exp == 31 ? 0.0f : std::ldexp(static_cast<float>(mant | 1024u), static_cast<int>(exp) - 25);
    return sign != 0 ? -v : v;
}

std::array<float, 3> env_read_texel(const std::uint8_t* pixels, std::uint32_t size, std::uint32_t pitch, bool half, int x, int y) noexcept {
    const std::uint32_t cx = static_cast<std::uint32_t>(std::clamp(x, 0, static_cast<int>(size) - 1));
    const std::uint32_t cy = static_cast<std::uint32_t>(std::clamp(y, 0, static_cast<int>(size) - 1));
    const std::uint8_t* p = pixels + static_cast<std::size_t>(cy) * pitch + static_cast<std::size_t>(cx) * (half ? 8u : 4u);
    std::array<float, 3> rgb{};
    if (half) {
        for (int c = 0; c < 3; ++c) { std::uint16_t h; std::memcpy(&h, p + c * 2, 2); rgb[static_cast<std::size_t>(c)] = env_half_to_float(h); }
    } else {
        for (int c = 0; c < 3; ++c) rgb[static_cast<std::size_t>(c)] = assets::srgb_to_linear(static_cast<float>(p[c]) / 255.0f);
    }
    return rgb;
}

// Ramamoorthi-Hanrahan SH projection matching environment_bake.slang:173-207 from a read-back octahedral mip.
void project_skybox_sh_cpu(const std::uint8_t* pixels, std::uint32_t mip_size, std::uint32_t pitch, bool half, float intensity, float (&out)[7][4]) noexcept {
    std::memset(out, 0, sizeof out);
    out[6][3] = 1.0f;
    if (pixels == nullptr || mip_size == 0) return;
    constexpr std::uint32_t kDirections = 2048u;
    float c[9][3] = {};
    for (std::uint32_t n = 0; n < kDirections; ++n) {
        const float y = 1.0f - (static_cast<float>(n) + 0.5f) * 2.0f / static_cast<float>(kDirections);
        const float r = std::sqrt(std::max(1.0f - y * y, 0.0f));
        const float phi = static_cast<float>(n) * 2.39996323f;
        const float dx = static_cast<float>(core::detmath::cos(static_cast<double>(phi))) * r, dy = y, dz = static_cast<float>(core::detmath::sin(static_cast<double>(phi))) * r;
        const float l1 = std::fabs(dx) + std::fabs(dy) + std::fabs(dz);
        float px = dx / l1, py = dz / l1;
        if (dy < 0.0f) {
            const float ox = (1.0f - std::fabs(py)) * (px >= 0.0f ? 1.0f : -1.0f);
            const float oy = (1.0f - std::fabs(px)) * (py >= 0.0f ? 1.0f : -1.0f);
            px = ox; py = oy;
        }
        const float u = std::clamp(px * 0.5f + 0.5f, 0.0f, 1.0f) * static_cast<float>(mip_size) - 0.5f;
        const float v = std::clamp(py * 0.5f + 0.5f, 0.0f, 1.0f) * static_cast<float>(mip_size) - 0.5f;
        const int x0 = core::saturate_cast<int>(std::floor(u)), y0 = core::saturate_cast<int>(std::floor(v));
        const float fx = u - static_cast<float>(x0), fy = v - static_cast<float>(y0);
        const auto t00 = env_read_texel(pixels, mip_size, pitch, half, x0, y0);
        const auto t10 = env_read_texel(pixels, mip_size, pitch, half, x0 + 1, y0);
        const auto t01 = env_read_texel(pixels, mip_size, pitch, half, x0, y0 + 1);
        const auto t11 = env_read_texel(pixels, mip_size, pitch, half, x0 + 1, y0 + 1);
        float L[3];
        for (int ch = 0; ch < 3; ++ch) {
            const float a = t00[static_cast<std::size_t>(ch)] * (1.0f - fx) + t10[static_cast<std::size_t>(ch)] * fx;
            const float b = t01[static_cast<std::size_t>(ch)] * (1.0f - fx) + t11[static_cast<std::size_t>(ch)] * fx;
            L[ch] = (a * (1.0f - fy) + b * fy) * intensity;
        }
        const float basis[9] = {
            0.282095f,
            0.488603f * dy, 0.488603f * dz, 0.488603f * dx,
            1.092548f * dx * dy, 1.092548f * dy * dz, 0.315392f * (3.0f * dz * dz - 1.0f), 1.092548f * dx * dz, 0.546274f * (dx * dx - dy * dy)
        };
        for (int k = 0; k < 9; ++k) for (int ch = 0; ch < 3; ++ch) c[k][ch] += L[ch] * basis[k];
    }
    const float w = 4.0f * 3.14159265f / static_cast<float>(kDirections);
    for (int k = 0; k < 9; ++k) {
        const float band = w * (k == 0 ? 1.0f : (k < 4 ? 2.0f / 3.0f : 0.25f));
        for (int ch = 0; ch < 3; ++ch) c[k][ch] *= band;
    }
    for (int ch = 0; ch < 3; ++ch) {
        out[ch][0] = c[3][ch] * 0.488603f;
        out[ch][1] = c[1][ch] * 0.488603f;
        out[ch][2] = c[2][ch] * 0.488603f;
        out[ch][3] = c[0][ch] * 0.282095f - c[6][ch] * 0.315392f;
        out[ch + 3][0] = c[4][ch] * 1.092548f;
        out[ch + 3][1] = c[5][ch] * 1.092548f;
        out[ch + 3][2] = c[6][ch] * 0.315392f * 3.0f;
        out[ch + 3][3] = c[7][ch] * 1.092548f;
        out[6][ch] = c[8][ch] * 0.546274f;
    }
    out[6][3] = 1.0f;
}

struct Hash {
    std::uint64_t h = 1469598103934665603ull;
    void bytes(const void* p, std::size_t n) { const auto* b = static_cast<const std::uint8_t*>(p); for (std::size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; } }
    template <typename T> void add(const T& v) { bytes(&v, sizeof v); }
};

std::uint32_t log2_floor(std::uint32_t v) { std::uint32_t l = 0; while (v > 1) { v >>= 1; ++l; } return l; }
}  // namespace

namespace {
// 1 - cos of an angle without its cancellation at small angles
double versine(double angle) { const double s = std::sin(0.5 * angle); return 2.0 * s * s; }
// whether a light out of `towards` comes from inside the disc of `radius` around `axis`
bool from_disc(const float* towards, const float* axis, float radius) {
    double d[3], t = 0, a = 0, v = 0;
    for (int i = 0; i < 3; ++i) { d[i] = static_cast<double>(axis[i]); a += d[i] * d[i]; t += static_cast<double>(towards[i]) * static_cast<double>(towards[i]); }
    if (!(a > 0) || !(t > 0)) return false;
    for (int i = 0; i < 3; ++i) { const double e = d[i] / std::sqrt(a) - static_cast<double>(towards[i]) / std::sqrt(t); v += 0.5 * e * e; }
    return v <= versine(static_cast<double>(radius));
}
// A disc's terms of the frame for the low tier's map (mapped_disc in sky.slang): sky_disc's versines and its radiance per irradiance
void sky_map_terms(const float* axis_in, float radius, const float* irradiance, float through, float axis[4], float scale[4], float& inv) {
    const float l = std::sqrt(axis_in[0] * axis_in[0] + axis_in[1] * axis_in[1] + axis_in[2] * axis_in[2]);
    for (int i = 0; i < 3; ++i) axis[i] = l > 0 ? axis_in[i] / l : 0.0f;
    const double r = static_cast<double>(radius), v_r = std::max(versine(r), 1e-12);
    axis[3] = static_cast<float>(versine(r * 1.08));
    scale[3] = static_cast<float>(versine(r * 0.94));
    const double k = 1.0 / (2.0 * v_r) / 0.8 * static_cast<double>(through);
    for (int i = 0; i < 3; ++i) scale[i] = static_cast<float>(static_cast<double>(irradiance[i]) * k);
    inv = static_cast<float>(1.0 / v_r);
}
}  // namespace

bool Renderer::init_environment(std::string& error) {
    JAGE_PROFILE_ZONE("renderer.init-environment", "renderer");
    sky_vs_ = std::make_unique<Shader>(); sky_fs_ = std::make_unique<Shader>();
    if (!build_shader(device_, "skybox.slang", "vsSky", r::ShaderStage::Vertex, *sky_vs_, error)) return false;
    if (!build_shader(device_, "skybox.slang", "fsSky", r::ShaderStage::Fragment, *sky_fs_, error)) return false;
    slot_sky_params_ = sky_fs_->slot("gSky");
    slot_sky_camera_ = sky_fs_->slot("gCamera");
    const std::uint32_t need = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled;
    env_float_targets_ = device_.supports_format(r::Format::RGBA32Float, need);
    const bool half_ok = device_.supports_format(r::Format::RGBA16Float, need);
    env_raster_format_ = env_float_targets_ ? r::Format::RGBA32Float : half_ok ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
    env_half_format_ = half_ok ? r::Format::RGBA16Float : r::Format::RGBA8Srgb;
    bake_raster_ = fullscreen_program("environment_bake.slang", "fsSkyRaster", env_raster_format_, 1, Blend::None, error);
    bake_sky_ = fullscreen_program("environment_bake.slang", "fsSky", env_half_format_, 1, Blend::None, error);
    bake_convolve_ = fullscreen_program("environment_bake.slang", "fsConvolve", env_half_format_, 1, Blend::None, error);
    env_fade_.program = fullscreen_program("environment_bake.slang", "fsFade", env_half_format_, 1, Blend::Alpha, error);
    if (bake_raster_ == nullptr || bake_sky_ == nullptr || bake_convolve_ == nullptr || env_fade_.program == nullptr) return false;
    if (env_float_targets_) {
        bake_sh_ = fullscreen_program("environment_bake.slang", "fsProjectSH", r::Format::RGBA32Float, 1, Blend::None, error);
        bake_scale_blocks_ = fullscreen_program("environment_bake.slang", "fsScaleBlocks", r::Format::RGBA32Float, 1, Blend::None, error);
        bake_scale_ = fullscreen_program("environment_bake.slang", "fsScale", r::Format::RGBA32Float, 1, Blend::None, error);
        if (bake_sh_ == nullptr || bake_scale_blocks_ == nullptr || bake_scale_ == nullptr) return false;
    }
    slot_bake_raster_sky_ = bake_raster_->fs->slot("gSky");
    sky_map_program_ = fullscreen_program("skybox.slang", "fsSkyMap", env_half_format_, 1, Blend::None, error);
    if (sky_map_program_ == nullptr) return false;
    slot_map_sky_ = sky_map_program_->fs->slot("gSky");
    slot_map_camera_ = sky_map_program_->fs->slot("gCamera");
    r::TextureDesc sd;
    sd.width = 8; sd.height = 1;
    sd.format = env_float_targets_ ? r::Format::RGBA32Float : r::Format::RGBA8Unorm;
    sd.usage = env_float_targets_
        ? (r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless)
        : (r::TextureUsage::Sampled | r::TextureUsage::Bindless);
    sd.name = "environment-sh";
    if (env_float_targets_) {
        env_sh_[0] = device_.create_texture(sd);
    } else {
        const std::array<std::uint8_t, 32> ones = {
            255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
            255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
        sd.upload_state = r::ResourceState::ShaderRead;
        env_sh_[0] = device_.create_texture(sd, ones);
        env_sh_state_[0] = r::ResourceState::ShaderRead;
    }
    if (!env_sh_[0].valid()) { error = "environment probe texture failed"; return false; }
    if (env_float_targets_) {
        sd.width = 64; sd.height = 32;
        sd.name = "environment-scale-blocks";
        env_scale_[0] = device_.create_texture(sd);
        sd.width = 2; sd.height = 1;
        sd.name = "environment-scale";
        env_scale_[1] = device_.create_texture(sd);
        if (!env_scale_[0].valid() || !env_scale_[1].valid()) { error = "environment probe texture failed"; return false; }
    }
    return true;
}

void Renderer::destroy_environment() {
    for (auto& [k, p] : skybox_pipelines_) device_.destroy(p);
    skybox_pipelines_.clear();
    for (r::TextureHandle& t : env_source_) if (t.valid()) device_.destroy(t);
    for (r::TextureHandle& t : env_raster_) if (t.valid()) device_.destroy(t);
    for (r::TextureHandle& t : env_atlas_) if (t.valid()) device_.destroy(t);
    for (r::TextureHandle& t : env_sh_) if (t.valid()) device_.destroy(t);
    for (r::TextureHandle& t : env_scale_) if (t.valid()) device_.destroy(t);
    if (sky_map_.valid()) device_.destroy(sky_map_);
    if (env_probe_readback_.valid()) device_.destroy(env_probe_readback_);
    drop_ambient_probe();
}

bool Renderer::ensure_sky_motion() {
    if (sky_fs_motion_ != nullptr) return true;
    if (sky_motion_failed_) return false;
    auto s = std::make_unique<Shader>();
    std::string error;
    if (build_shader(device_, "skybox.slang", "fsSky", r::ShaderStage::Fragment, {"JAGE_FORWARD_MOTION=1"}, *s, error)) {
        sky_fs_motion_ = std::move(s);
        return true;
    }
    sky_motion_failed_ = true;
    core::emit(core::Severity::Error, "renderer", "the sky with the velocity and depth targets: " + error);
    return false;
}

bool Renderer::ensure_clear_fog(std::size_t form) {
    if (clear_fs_[form] != nullptr) return true;
    std::string error;
    if (clear_vs_ == nullptr) {
        auto vs = std::make_unique<Shader>();
        if (!build_shader(device_, "fog_lights_clear.slang", "vsClear", r::ShaderStage::Vertex, *vs, error)) {
            core::emit(core::Severity::Error, "renderer", "the clear colour behind the lamps' fog: " + error);
            return false;
        }
        clear_vs_ = std::move(vs);
    }
    auto s = std::make_unique<Shader>();
    const std::vector<std::string> defines = form == 2 ? std::vector<std::string>{"JAGE_SCENE_LDR=1"} : form == 1 ? std::vector<std::string>{"JAGE_FORWARD_MOTION=1"} : std::vector<std::string>{};
    if (!build_shader(device_, "fog_lights_clear.slang", "fsClear", r::ShaderStage::Fragment, defines, *s, error)) {
        core::emit(core::Severity::Error, "renderer", "the clear colour behind the lamps' fog: " + error);
        return false;
    }
    clear_fs_[form] = std::move(s);
    return true;
}

void Renderer::prepare_clear_fog() {
    if (low_profile_ || !fog_lights_capable(device_)) return;
    for (std::size_t form = 0; form < std::size(clear_fs_); ++form) if (!ensure_clear_fog(form)) return;
}

r::PipelineHandle Renderer::skybox_pipeline(std::uint32_t samples, std::uint8_t form, bool ldr, bool clear) {
    const std::tuple<std::uint32_t, std::uint8_t, bool, bool> key{samples, form, ldr, clear};
    const auto it = skybox_pipelines_.find(key);
    if (it != skybox_pipelines_.end()) {
        // one the worker makes is taken by the warm-up of a later frame, never by the pass
        if (!it->second.valid() && warming_) if (const auto p = pending_skybox_.find(key); p != pending_skybox_.end() && take_made(p->second, it->second)) pending_skybox_.erase(p);
        return it->second;
    }
    if (pipeline_maker_ != nullptr && !warming_ && !capture_waits()) return {};
    count_pipeline_build();
    r::GraphicsPipelineDesc pd;
    const bool motion = !ldr && form == kFormMotion;
    const std::size_t clear_form = ldr ? 2 : motion ? 1 : 0;
    if (clear && !ensure_clear_fog(clear_form)) { skybox_pipelines_[key] = r::PipelineHandle{}; return {}; }
    if (!clear && ldr && sky_fs_ldr_ == nullptr) {
        auto s = std::make_unique<Shader>();
        std::string error;
        if (build_shader(device_, "skybox.slang", "fsSky", r::ShaderStage::Fragment, {"JAGE_SCENE_LDR=1"}, *s, error)) sky_fs_ldr_ = std::move(s);
        else core::emit(core::Severity::Error, "renderer", "the sky in LDR form: " + error);
    }
    if (motion && !clear) (void)ensure_sky_motion();
    pd.vertex = (clear ? clear_vs_ : sky_vs_)->object.get();
    const bool targets = motion && (clear || sky_fs_motion_ != nullptr);
    if (!device_.capabilities().independent_blend && !ldr && form != kFormColor && !targets) { skybox_pipelines_[key] = r::PipelineHandle{}; return {}; }
    pd.fragment = (clear ? clear_fs_[clear_form] : ldr && sky_fs_ldr_ != nullptr ? sky_fs_ldr_ : targets ? sky_fs_motion_ : sky_fs_)->object.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_count = ldr ? 1 : (motion ? 3 : form == kFormDepth ? 2 : 1);
    pd.color_formats[0] = ldr ? r::Format::RGBA8Srgb : r::Format::RGBA16Float;
    pd.color_formats[1] = form == kFormDepth ? r::Format::R32Float : motion_format(samples);
    pd.color_formats[2] = r::Format::R32Float;
    // the sky's linear depth is the far plane, the target's clear value; without its motion form (not in the pack) it writes no velocity either
    if (!targets) pd.blend[1].write_mask = pd.blend[2].write_mask = 0;
    pd.depth_format = scene_depth_format();
    pd.depth.test = true;
    pd.depth.write = false;
    pd.depth.compare = camera_depth(device_).nearer_equal();  // the far plane passes where no opaque wrote depth
    pd.samples = samples;
    pd.name = clear ? "renderer-clear-fog" : ldr ? "renderer-skybox-ldr" : "renderer-skybox";
    // off the frame (manual 15, "Pipelines off the frame"): the sky is drawn from the frame whose warm-up finds it made
    // one the device keeps ahead (the start's replay) is taken now, without the frame's wait behind the material jobs
    const r::PipelineHandle p = device_.holds_ahead(pd) && !census_running_ ? create_on_frame(pd, pd.name) : make_pipeline(pd, pd.name, pending_skybox_[key], scene_pipeline_group());
    if (pending_skybox_[key] == nullptr) pending_skybox_.erase(key);
    skybox_pipelines_[key] = p;
    return p;
}

namespace {
// the sun a physical sky's table is built for: 0.25 degree steps of azimuth and elevation, as the weather's table
constexpr double kTableQuantumDegrees = 0.25;
constexpr double kTablePi = 3.14159265358979323846;
// the sun of a physical sky without a light: 40 degrees up, 30 degrees right of -z
constexpr float kDefaultSun[3] = {0.38302222f, 0.64278761f, -0.66341395f};

schema::Vec3 quantized_sun(const float d[3], double& az_steps, double& el_steps) {
    const double az = core::detmath::atan2(static_cast<double>(d[2]), static_cast<double>(d[0])) * 180.0 / kTablePi;
    const double el = core::detmath::asin(std::clamp(static_cast<double>(d[1]), -1.0, 1.0)) * 180.0 / kTablePi;
    az_steps = std::round(az / kTableQuantumDegrees);
    el_steps = std::round(el / kTableQuantumDegrees);
    const double a = az_steps * kTableQuantumDegrees * kTablePi / 180.0, e = el_steps * kTableQuantumDegrees * kTablePi / 180.0;
    return {static_cast<float>(core::detmath::cos(e) * core::detmath::cos(a)), static_cast<float>(core::detmath::sin(e)), static_cast<float>(core::detmath::cos(e) * core::detmath::sin(a))};
}
}  // namespace

namespace {
bool authored_physical(const SkyboxMaterial& sky) { return sky.shader == kPhysicalSky && !sky.textures.contains("_SkyView"); }

weather::Atmosphere authored_air(const SkyboxMaterial& sky) {
    weather::Sky authored;
    authored.turbidity = std::clamp(sky.number("turbidity"), 0.0f, 10.0f);
    authored.rayleigh = std::clamp(sky.number("rayleigh"), 0.0f, 10.0f);
    authored.ozone = std::clamp(sky.number("ozone"), 0.0f, 10.0f);
    const std::array<float, 4> albedo = sky.color("ground_albedo");
    authored.ground_albedo = {std::clamp(albedo[0], 0.0f, 1.0f), std::clamp(albedo[1], 0.0f, 1.0f), std::clamp(albedo[2], 0.0f, 1.0f), 1};
    return weather::atmosphere_of(authored, weather::ResolvedWeather{});
}

// The CPU path's table: pi times the luminance per lux of sun above the atmosphere, 2 m up, the moon opposite and dark.
weather::SkyView physical_view(const weather::AtmosphereTables& tables, schema::Vec3 sun) {
    return weather::build_sky_view(tables, 2.0f, sun, 1.0f, schema::Vec3{-sun.x, -sun.y, -sun.z}, 0.0f);
}
std::vector<schema::Color> view_pixels(const weather::SkyView& view) {
    const float k = static_cast<float>(kTablePi);
    std::vector<schema::Color> pixels(view.luminance.size());
    for (std::size_t i = 0; i < view.luminance.size(); ++i) pixels[i] = schema::Color{view.luminance[i].x * k, view.luminance[i].y * k, view.luminance[i].z * k, 1.0f};
    return pixels;
}
}  // namespace

void prefetch_physical_sky(const SkyboxMaterial& sky) {
    if (authored_physical(sky)) weather::prefetch_tables(authored_air(sky));
}

void Renderer::make_physical_sky() {
    physical_air_ = weather::cached_tables(authored_air(default_sky()));
    if (!physical_gpu_) physical_gpu_ = std::make_unique<GpuSkyTables>(*this, "physical", true);
    physical_gpu_->make();
}

void Renderer::end_physical_view() {
    if (physical_view_) jobs::wait(physical_view_->done);
    physical_view_.reset();
}

// Frames that follow each other keep the air they show while the changed one builds; a picture, the first frame and a program without workers wait.
const weather::AtmosphereTables& Renderer::physical_air(const SkyboxMaterial& sky, bool follows) {
    const weather::Atmosphere wanted = authored_air(sky);
    const bool shown = physical_air_ && weather::atmosphere_cache_key(physical_air_->atmosphere) == weather::atmosphere_cache_key(wanted);
    if (std::shared_ptr<const weather::AtmosphereTables> now = shown ? physical_air_ : follows ? weather::ready_tables(wanted) : weather::cached_tables(wanted)) {
        physical_air_ = std::move(now);
        physical_asked_.reset();
        return *physical_air_;
    }
    // one build at a time, then the newest: a dragged value is never ready itself
    if (physical_asked_) if (std::shared_ptr<const weather::AtmosphereTables> done = weather::ready_tables(*physical_asked_)) {
        physical_air_ = std::move(done);
        physical_asked_.reset();
    }
    if (!physical_asked_) {
        physical_asked_ = std::make_shared<const weather::Atmosphere>(wanted);
        physical_asks_.fetch_add(1, std::memory_order_relaxed);
    }
    weather::prefetch_tables(*physical_asked_);
    physical_waits_.store(true, std::memory_order_relaxed);
    return *physical_air_;
}

void Renderer::show_physical_view(const weather::SkyView& view, schema::Vec3 sun, std::uint64_t key) {
    RuntimeTexture* t = runtime_texture(physical_table_);
    if (t == nullptr || !t->set_pixels(view_pixels(view)) || !apply_texture(physical_table_)) return;
    submit_uploads();  // the bake of this frame reads it
    ++stats_.physical_table_builds;
    physical_table_cpu_ = key;
    physical_cpu_sun_[0] = sun.x; physical_cpu_sun_[1] = sun.y; physical_cpu_sun_[2] = sun.z;
    physical_cpu_horizon_ = view.horizon;
}

// The table holds pi times the luminance per lux of sun above the atmosphere; the shader scales it by the sun's illuminance.
void Renderer::prepare_physical_table(const SkyboxMaterial& sky, SkyInputs& in, const RenderSettings& settings) {
    const float* towards = in.has_sun ? in.sun_direction : kDefaultSun;
    double az = 0, el = 0;
    const schema::Vec3 sun = quantized_sun(towards, az, el);
    const bool follows = sky_beside_.load(std::memory_order_relaxed) && physical_air_ && jobs::started() && !settings.fixed_frames && !capture_waits();
    const weather::AtmosphereTables& tables = physical_air(sky, follows);
    Hash h;
    h.add(az); h.add(el); h.add(weather::atmosphere_cache_key(tables.atmosphere));
    // the sun's illuminance above the atmosphere is the light's (its luminance), 1 without a light
    in.physical_illuminance = std::max(in.has_sun ? 0.2126f * in.sun_color[0] + 0.7152f * in.sun_color[1] + 0.0722f * in.sun_color[2] : 1.0f, 0.0f);
    // on the GPU (manual 15, "The physical sky without a presenter"): the exact sun, a table whenever it moves; a failed build stays on the CPU
    if (!settings.sky_gpu_tables) physical_gpu_failed_ = false;
    if (settings.sky_gpu_tables && !physical_gpu_failed_ && !physical_gpu_) physical_gpu_ = std::make_unique<GpuSkyTables>(*this, "physical", true);
    if (settings.sky_gpu_tables && !physical_gpu_failed_ && physical_gpu_->available()) {
        const double tx = static_cast<double>(towards[0]), ty = static_cast<double>(towards[1]), tz = static_cast<double>(towards[2]);
        const double l = std::sqrt(tx * tx + ty * ty + tz * tz);
        const schema::Vec3 exact = l > 0 ? schema::Vec3{static_cast<float>(tx / l), static_cast<float>(ty / l), static_cast<float>(tz / l)} : sun;
        Hash g = h;
        g.add(exact.x); g.add(exact.y); g.add(exact.z);
        bool ready = physical_gpu_key_ != 0;
        if (g.h != physical_gpu_key_) {
            JAGE_PROFILE_ZONE("physical-sky-table-gpu", "renderer");
            GpuSkyTables::Request q;
            q.tables = physical_air_;
            q.frame = weather::sky_view_frame(*q.tables, 2.0f, exact, schema::Vec3{-exact.x, -exact.y, -exact.z}, 0.0f);
            q.first_illuminance = 1;
            q.scale = static_cast<float>(kTablePi);
            ready = physical_gpu_->build(q);
            if (ready) {
                physical_gpu_key_ = g.h;
                ++stats_.physical_table_gpu_builds;
                physical_table_sun_[0] = exact.x; physical_table_sun_[1] = exact.y; physical_table_sun_[2] = exact.z;
                physical_table_horizon_ = q.frame.horizon;
            } else {
                physical_gpu_key_ = 0;
                physical_gpu_failed_ = true;
                core::emit(core::Severity::Warning, "renderer", "the physical sky's table did not build on the GPU: it is built on the CPU while sky_gpu_tables stays on");
            }
        }
        if (ready) {
            physical_table_key_ = h.h;
            stats_.physical_table_gpu = true;
            const std::uint32_t index = texture_index(physical_gpu_->view());
            in.physical_table = index == 0 ? 0u : device_.bindless_alias(index, r::kBindlessGlobalWindow);
            note_sky_texture(in.physical_table, texture_handle(physical_gpu_->view()));
            in.physical_sampler = sampler_index(true, false);
            for (int i = 0; i < 3; ++i) in.physical_sun[i] = physical_table_sun_[i];
            in.physical_horizon = physical_table_horizon_;
            return;
        }
    }
    physical_gpu_key_ = 0;
    if (physical_table_ == 0) {
        physical_table_ = create_internal_texture("physical-sky-view", weather::AtmosphereTables::kViewW, weather::AtmosphereTables::kViewH, TextureFormat::RGBAFloat, true, false);
        if (RuntimeTexture* t = runtime_texture(physical_table_)) {
            t->sampler.filter = assets::TextureFilter::Bilinear;
            t->sampler.wrap_u = t->sampler.wrap_v = assets::TextureWrap::Clamp;
        }
        physical_table_key_ = 0;
    }
    if (physical_table_ != 0 && physical_table_cpu_ != h.h) {
        JAGE_PROFILE_ZONE("physical-sky-table", "renderer");
        if (!follows || physical_table_cpu_ == 0) show_physical_view(physical_view(tables, sun), sun, h.h);
        else if (physical_view_ && physical_view_->ready()) {
            show_physical_view(physical_view_->view, physical_view_sun_, physical_view_key_);
            physical_view_.reset();
        }
        // the rows on the workers, one table at a time, then the newest sun and air
        if (physical_table_cpu_ != h.h && follows) {
            if (!physical_view_) {
                physical_view_ = weather::start_sky_view(physical_air_, 2.0f, sun, 1.0f, schema::Vec3{-sun.x, -sun.y, -sun.z}, 0.0f);
                physical_view_sun_ = sun;
                physical_view_key_ = h.h;
                physical_asks_.fetch_add(1, std::memory_order_relaxed);
                weather::submit_sky_view(*physical_view_, weather::AtmosphereTables::kViewH);
            }
            physical_waits_.store(true, std::memory_order_relaxed);
        }
    }
    physical_table_key_ = physical_table_cpu_;
    const std::uint32_t index = physical_table_ != 0 ? texture_index(physical_table_) : 0u;
    in.physical_table = index == 0 ? 0u : device_.bindless_alias(index, r::kBindlessGlobalWindow);
    note_sky_texture(in.physical_table, texture_handle(physical_table_));
    in.physical_sampler = sampler_index(true, false);
    for (int i = 0; i < 3; ++i) in.physical_sun[i] = physical_cpu_sun_[i];
    in.physical_horizon = physical_cpu_horizon_;
}

bool Renderer::read_physical_sky_table(std::vector<float>& gpu, std::vector<float>& cpu) {
    if (!physical_gpu_ || physical_gpu_key_ == 0 || !physical_gpu_->read(gpu)) return false;
    // the CPU path's own table for the sun the GPU's was built for
    const weather::SkyView own = physical_view(*physical_gpu_->last().tables, schema::Vec3{physical_table_sun_[0], physical_table_sun_[1], physical_table_sun_[2]});
    const std::vector<schema::Color> px = view_pixels(own);
    cpu.assign(px.size() * 3, 0.0f);
    for (std::size_t i = 0; i < px.size(); ++i) { cpu[i * 3] = px[i].r; cpu[i * 3 + 1] = px[i].g; cpu[i * 3 + 2] = px[i].b; }
    return own.horizon == physical_table_horizon_;
}

void set_fog_medium(FrameOverride& o, const weather::Atmosphere& medium) noexcept {
    o.fog_medium = true;
    o.fog_air[0] = medium.rayleigh_scattering.x; o.fog_air[1] = medium.rayleigh_scattering.y; o.fog_air[2] = medium.rayleigh_scattering.z;
    o.fog_air[3] = static_cast<float>(medium.mie_scattering + medium.mie_absorption);
    o.fog_heights[0] = static_cast<float>(medium.rayleigh_height); o.fog_heights[1] = static_cast<float>(medium.mie_height);
    o.fog_layer[0] = static_cast<float>(medium.fog_layer);
    o.fog_layer[1] = static_cast<float>(medium.fog_layer_height);
}

SceneWind scene_wind(const FrameOverride& o) noexcept {
    if (!o.wind) return kDefaultSceneWind;
    SceneWind w;
    w.velocity[0] = std::isfinite(o.wind_velocity[0]) ? o.wind_velocity[0] : 0.0f;
    w.velocity[2] = std::isfinite(o.wind_velocity[2]) ? o.wind_velocity[2] : 0.0f;
    const float xx = w.velocity[0] * w.velocity[0], zz = w.velocity[2] * w.velocity[2];
    w.speed = std::sqrt(xx + zz);
    return w;
}

double scene_wind_way(const FrameOverride& o, double seconds) noexcept {
    return o.wind && o.wind_way >= 0 ? o.wind_way : static_cast<double>(scene_wind(o).speed) * seconds;
}

float FrameOverride::GustGround::at(double x, double z) const noexcept {
    if (!present) return 1.0f;
    constexpr double last = kSide - 1;
    const double px = (x - first[0]) / static_cast<double>(weather::kExposureNode), pz = (z - first[1]) / static_cast<double>(weather::kExposureNode);
    const double rim = std::clamp(0.5 * std::min(std::min(px, pz), std::min(last - px, last - pz)), 0.0, 1.0);
    if (!(rim > 0)) return 1.0f;
    const auto nx = std::min(static_cast<std::uint32_t>(px), kSide - 2), nz = std::min(static_cast<std::uint32_t>(pz), kSide - 2);
    const double fx = px - nx, fz = pz - nz;
    const auto node = [&](std::uint32_t i, std::uint32_t k) { return static_cast<double>(exposure[k * kSide + i]) / 170.0; };
    const double low = node(nx, nz) + (node(nx + 1, nz) - node(nx, nz)) * fx, high = node(nx, nz + 1) + (node(nx + 1, nz + 1) - node(nx, nz + 1)) * fx;
    return static_cast<float>(1.0 + (low + (high - low) * fz - 1.0) * rim);
}

weather::GustRows scene_gusts(const FrameOverride& o) {
    if (o.wind && o.gusts.active) return weather::gust_rows(o.gusts, o.gusts, 0, 0);
    const SceneWind air = scene_wind(o);
    weather::GustRows rows;
    if (air.speed > 0) { rows.wind[0] = air.velocity[0] / air.speed; rows.wind[1] = air.velocity[2] / air.speed; }
    rows.wind[2] = air.speed;
    return rows;
}

SceneWind scene_wind_at(const FrameOverride& o, double x, double z) {
    SceneWind w = scene_wind(o);
    if (!o.wind || !o.gusts.active) return w;
    const float share = weather::gust_share(o.gusts, x, z, o.gust_ground.at(x, z));
    const float scale = 1.0f + static_cast<float>(o.gusts.gustiness) * (2.0f * share - 1.0f);
    for (float& v : w.velocity) v *= scale;
    w.speed *= scale;
    return w;
}

namespace {
// Neutral light: shares of what renders a white surface as 1 at the frame camera's exposure.
constexpr float kNeutralKey = 0.62f, kNeutralFill = 0.18f, kNeutralAmbient = 0.2f;
constexpr std::uint64_t kNeutralSun = ~std::uint64_t{0};  // no entity of a world
constexpr schema::Vec3 kNeutralKeyAlong{0.399f, -0.766f, -0.503f}, kNeutralFillAlong{-0.588f, -0.342f, 0.733f};  // where they shine to, unturned
// Key and fill go as one piece: first to the key's height, then around the up axis. Unmoved, every bit stays.
schema::Vec3 neutral_along(schema::Vec3 d, const RenderSettings& settings) {
    constexpr float kDegree = std::numbers::pi_v<float> / 180;
    const float up = (settings.neutral_height - kNeutralHeight) * kDegree, turn = settings.neutral_turn * kDegree;
    const float level = std::hypot(kNeutralKeyAlong.x, kNeutralKeyAlong.z), fx = -kNeutralKeyAlong.x / level, fz = -kNeutralKeyAlong.z / level;  // level ground, towards the key
    const float a = d.x * fx + d.z * fz, b = d.y, c = std::cos(up), s = std::sin(up), by = (a * c - b * s) - a;
    const schema::Vec3 lifted{d.x + fx * by, a * s + b * c, d.z + fz * by};
    const float tc = std::cos(turn), ts = std::sin(turn);
    return {lifted.x * tc + lifted.z * ts, lifted.y, lifted.z * tc - lifted.x * ts};
}
ExtractedLight neutral_light(float share, float scale, schema::Vec3 direction) {
    ExtractedLight l;
    l.light.kind = LightKind::Directional;
    l.light.intensity = static_cast<float>(static_cast<double>(share) * static_cast<double>(scale) * kReferenceIlluminance);
    l.light.shadows = false;
    l.direction = direction;
    return l;
}
Environment neutral_environment(float scale) {
    Environment env;
    env.ambient_mode = AmbientMode::Flat;
    const float flat = kNeutralAmbient * scale;
    env.ambient_sky_color = env.ambient_equator_color = env.ambient_ground_color = {flat, flat, flat, 1};
    return env;
}
}  // namespace

// The neutral light takes the place of every light of the world; its directional ones stay known to the sky.
void Renderer::apply_neutral_light(const RenderSettings& settings) {
    extractor_.clear_ambient();
    world_suns_.clear();
    for (const ExtractedLight& l : lights_) if (l.light.kind == LightKind::Directional) world_suns_.push_back(l);
    world_sun_entity_ = sun_entity_;
    neutral_scale_ = 1.0f / unmetered_pre_exposure(settings.view != nullptr ? settings.view->camera : camera_.valid ? camera_.camera : Camera{});
    lights_.assign({neutral_light(kNeutralKey, neutral_scale_, neutral_along(kNeutralKeyAlong, settings)), neutral_light(kNeutralFill, neutral_scale_, neutral_along(kNeutralFillAlong, settings))});
    lights_.front().entity = sun_entity_ = kNeutralSun;
}

// The frame's sun light: the presenter's, the Environment's, else the brightest directional light.
void Renderer::apply_frame_override(const RenderSettings& settings) {
    present_sun_light();
    if (settings.neutral_light) apply_neutral_light(settings);
}

void Renderer::present_sun_light() {
    const FrameOverride& o = frame_override_;
    sun_entity_ = 0;
    if (!o.active || !o.light) return;
    // the light the frame's sun is: the override's, the Environment's, else the brightest directional light
    const ExtractedEnvironment& extracted = extractor_.environment;
    ExtractedLight* sun = nullptr;
    auto named = [&](std::uint64_t id) -> ExtractedLight* {
        if (id == 0) return nullptr;
        for (ExtractedLight& l : lights_) if (l.light.kind == LightKind::Directional && l.entity == id) return &l;
        return nullptr;
    };
    sun = named(o.sun_entity);
    if (sun == nullptr && extracted.valid) sun = named(extracted.environment.sun.id);
    if (sun == nullptr) for (ExtractedLight& l : lights_) if (l.light.kind == LightKind::Directional && (sun == nullptr || l.light.intensity > sun->light.intensity)) sun = &l;
    if (sun == nullptr) return;
    sun_entity_ = sun->entity;
    sun->direction = {o.light_direction[0], o.light_direction[1], o.light_direction[2]};
    sun->light.color = {o.light_color[0], o.light_color[1], o.light_color[2], 1};
    sun->light.intensity = static_cast<float>(static_cast<double>(o.light_intensity) * kReferenceIlluminance * presented_scale(o));
    sun->light.color_temperature = 0;
    sun->light.shadow_strength = o.shadow_strength;
}

void Renderer::prepare_environment(const RenderSettings& settings) {
    const ExtractedEnvironment& extracted = extractor_.environment;
    const bool neutral = settings.neutral_light;
    // under the neutral light a camera that shows no sky reads none
    const bool reads_sky = !neutral || camera_.camera.clear_flags == CameraClearFlags::Skybox;
    Environment env = extracted.valid ? extracted.environment : Environment{};
    const SkyboxMaterial fallback = default_sky();
    const SkyboxMaterial* sky = nullptr;
    // a sky comes off the frame: until then the last one stays, and without one the light before it
    bool sky_waits = false;
    if (reads_sky && extracted.valid && env.skybox.id != 0) {
        if (!skyboxes_.contains(env.skybox.id) && awaits_now() && !await_settled(env.skybox.id, false, &camera_.world, true)) {
            env.skybox.id = skyboxes_.contains(shown_sky_) ? shown_sky_ : 0;
            sky_waits = env.skybox.id == 0;
            physical_waits_.store(true, std::memory_order_relaxed);
        } else {
            shown_sky_ = env.skybox.id;
        }
    }
    if (!extracted.valid) sky = reads_sky ? &fallback : nullptr;
    else if (reads_sky && env.skybox.id != 0) {
        if (const auto it = skyboxes_.find(env.skybox.id); it != skyboxes_.end()) sky = &it->second;
        else if (non_skybox_env_warned_.insert(env.skybox.id).second) {
            std::string shader_name;
            if (const auto rm = runtime_materials_.find(env.skybox.id); rm != runtime_materials_.end()) shader_name = std::string(rm->second.material.shader());
            else if (const auto am = asset_materials_.find(env.skybox.id); am != asset_materials_.end()) shader_name = am->second.shared->material.shader();
            else if (graph_asset_materials_.contains(env.skybox.id)) shader_name = "ShaderGraph";
            else if (const auto mb = material_binding_.find(env.skybox.id); mb != material_binding_.end()) shader_name = std::string(materials_->shader_of(mb->second));
            char hex[17];
            std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(env.skybox.id));
            if (shader_name.empty()) core::emit(core::Severity::Warning, "renderer", std::string("Environment.skybox material ") + hex + " is not bound");
            else core::emit(core::Severity::Warning, "renderer", std::string("Environment.skybox material ") + hex + " (" + shader_name + "): only a sky material can be assigned as Environment.skybox");
        }
    }
    const SkyboxMaterial* custom = nullptr;
    if (!neutral && env.reflection_mode == ReflectionMode::Custom && env.custom_reflection.id != 0) { const auto it = skyboxes_.find(env.custom_reflection.id); if (it != skyboxes_.end()) custom = &it->second; }
    // a presented sky replaces the skybox and feeds the ambient probe and the reflections; its fog replaces the Environment's
    view_ev100_ = static_cast<float>(camera_frame_ev100(settings));
    if (frame_override_.active) for (ProceduralSource* src : procedural_sources_) src->prepare_view(*this, camera_);
    const FrameOverride& presented = frame_override_;
    const bool presented_sky = reads_sky && presented.active && presented.sky;
    sky_waits = sky_waits && !presented_sky;
    env_presented_ = presented_sky && !neutral;
    SkyboxMaterial presented_skybox;
    if (presented_sky) {
        presented_skybox = presented.skybox;
        presented_skybox.floats["exposure"] = static_cast<float>(static_cast<double>(presented_skybox.number("exposure")) * presented_scale(presented));
        sky = &presented_skybox;
        custom = nullptr;
        env.ambient_intensity *= presented.ambient_scale;
        env.ambient_mode = AmbientMode::Skybox;  // the scene's ambient_intensity stays: a look value over the sky's light
        env.reflection_mode = ReflectionMode::Skybox;
    }
    env_fog_lit_ = presented.active && presented.fog && presented.fog_scene_light;
    if (presented.active && presented.fog) {
        env.fog = true;
        env.fog_mode = FogMode::Exponential;
        const float k = static_cast<float>(presented_scale(presented));
        env.fog_color = {presented.fog_color[0] * k, presented.fog_color[1] * k, presented.fog_color[2] * k, 1};
        env.fog_density = presented.fog_density;
        env.fog_height_scale = 0.0f;
        env.fog_sun_inscatter = 0.0f;
    }
    if (env_fog_lit_) std::copy_n(presented.fog_albedo, 3, env_fog_albedo_);
    if (!settings.effects.fog && !capturing_) env.fog = false;
    const Environment surfaces = neutral ? neutral_environment(neutral_scale_) : env;  // what the surfaces are lit by

    // the sky's sun: the frame's, the Environment's, else the brightest directional light
    SkyInputs in;
    const ExtractedLight* sun = nullptr;
    const std::uint64_t frame_sun = neutral ? world_sun_entity_ : sun_entity_, sun_id = frame_sun != 0 ? frame_sun : env.sun.id;
    for (const ExtractedLight& l : neutral ? world_suns_ : lights_) {
        if (l.light.kind != LightKind::Directional) continue;
        if (sun_id != 0) { if (l.entity == sun_id) { sun = &l; break; } continue; }
        if (sun == nullptr || l.light.intensity > sun->light.intensity) sun = &l;
    }
    if (sun != nullptr) {
        in.has_sun = true;
        in.sun_direction[0] = -sun->direction.x; in.sun_direction[1] = -sun->direction.y; in.sun_direction[2] = -sun->direction.z;
        const float sun_intensity = light_shader_intensity(sun->light);
        in.sun_color[0] = sun->light.color.r * sun_intensity; in.sun_color[1] = sun->light.color.g * sun_intensity; in.sun_color[2] = sun->light.color.b * sun_intensity;
    }
    in.sampler = textures_->sampler();
    if (presented_sky && sky_deck_.texture.valid()) {
        in.cloud_deck = device_.bindless_alias(device_.bindless_index(sky_deck_.texture), r::kBindlessGlobalWindow);
        in.cloud_deck_sampler = sampler_index(true, true);  // the azimuth wraps, the rows stop short of the edges
        in.cloud_deck_scale = sky_deck_.scale;
        note_sky_texture(in.cloud_deck, sky_deck_.texture, samplers_.at(3));
    }
    in.clear_color[0] = camera_.camera.clear_color.r; in.clear_color[1] = camera_.camera.clear_color.g; in.clear_color[2] = camera_.camera.clear_color.b; in.clear_color[3] = 1;
    auto resolve_textures = [&](const SkyboxMaterial* m, SkyInputs& out) {
        out.textures.clear();
        out.sizes.clear();
        out.samplers.clear();
        if (m == nullptr) return;
        for (const auto& [prop, key] : m->textures) { const std::uint32_t index = textures_->find(key); out.textures[prop] = index == 0 ? 0u : device_.bindless_alias(index, r::kBindlessGlobalWindow); out.sizes[prop] = textures_->size(key); if (index != 0) { out.samplers[prop] = textures_->material_sampler(textures_->sampler_settings(key), key); note_sky_texture(out.textures[prop], textures_->texture(key), textures_->sampler_handle(out.samplers[prop])); } }  // skies draw in any window: their textures read from the global range; each texture samples with its own sampler state
    };
    resolve_textures(sky, in);
    const bool own_table = sky != nullptr && authored_physical(*sky);
    if (own_table) prepare_physical_table(*sky, in, settings);
    sky_gpu_ = sky_params(sky, in);
    if (!settings.sky_night) sky_gpu_.flags &= ~static_cast<std::uint32_t>(kSkyNight | kSkyMilkyWay);
    sky_seen_gpu_ = sky_gpu_;
    if (!settings.effects.clouds && !capturing_ && sky_gpu_.kind == kSkyPhysical) {
        sky_seen_gpu_.flags &= ~static_cast<std::uint32_t>(kSkyCloudLayer);
        sky_seen_gpu_.physical[3][1] = 0;  // the cirrus
    }
    // the body whose light shines on the scene stays out of a probe's picture (manual 15, "The sun and the moon in a probe")
    if (capturing_ && sky_seen_gpu_.kind == kSkyPhysical && sun != nullptr && light_shader_intensity(sun->light) > 0) {
        if (from_disc(in.sun_direction, sky_seen_gpu_.sun_direction, sky_seen_gpu_.physical[3][3])) sky_seen_gpu_.flags &= ~static_cast<std::uint32_t>(kSkySunDisc);
        if (from_disc(in.sun_direction, sky_seen_gpu_.physical[4], sky_seen_gpu_.physical[4][3])) for (int i = 0; i < 3; ++i) sky_seen_gpu_.physical[5][i] = 0;
    }
    if (neutral) {
        // what metal reflects
        SkyInputs flat;
        flat.sampler = in.sampler;
        flat.clear_color[0] = flat.clear_color[1] = flat.clear_color[2] = kNeutralAmbient * neutral_scale_;
        flat.clear_color[3] = 1;
        sky_gpu_ = sky_params(nullptr, flat);
    }
    // with the weather map and the relief's tile the cloud layer under its base is the pixels' own (manual 38)
    if (sky_seen_gpu_.kind == kSkyPhysical && (sky_seen_gpu_.flags & (kSkyCloudLayer | kSkyCloudsOff)) == kSkyCloudLayer && sky_seen_gpu_.cloud_map[3] == 1.0f && sky_seen_gpu_.texture[2] != 0 &&
        sky_seen_gpu_.texture[3] != 0 && sky_seen_gpu_.physical[1][3] > sky_seen_gpu_.physical[1][1] + sky_seen_gpu_.render_origin[1])
        sky_seen_gpu_.flags |= kSkyLayerPixels;
    // the low tier draws the physical sky from its map: one read per pixel, the bodies on top
    const bool low_tier = settings.water_weather_tier == WaterWeatherTier::Auto ? low_forms(settings) : settings.water_weather_tier == WaterWeatherTier::Low;
    sky_map_active_ = sky_seen_gpu_.kind == kSkyPhysical && low_tier && (capture_waits() || (sky_map_program_ != nullptr && sky_map_program_->ready_off_frame()));
    if (sky_map_active_ && !sky_map_.valid()) {
        r::TextureDesc d;
        d.width = kSkyMapWidth;
        d.height = kSkyMapHeight;
        d.format = env_half_format_;
        d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        d.name = "sky-map";
        sky_map_ = device_.create_texture(d);
        sky_map_state_ = r::ResourceState::Common;
        sky_map_key_ = 0;
    }
    if (sky_map_active_ && !sky_map_.valid()) sky_map_active_ = false;
    if (sky_map_active_) {
        sky_display_gpu_ = sky_seen_gpu_;
        sky_display_gpu_.flags |= kSkyMap;
        sky_display_gpu_.map_width = static_cast<float>(kSkyMapWidth);
        sky_display_gpu_.map_height = static_cast<float>(kSkyMapHeight);
        sky_display_gpu_.texture[7] = device_.bindless_index(sky_map_);
        sky_display_gpu_.sampler[7] = sampler_index(true, true);  // the longitude wraps, the rows stop short of the edges
        note_sky_texture(sky_display_gpu_.texture[7], sky_map_, samplers_.at(3));
        // the map path reads the camera and cloud slots as the bodies' terms: the map holds what they fed
        GpuSkyParams& shown = sky_display_gpu_;
        const float sun_axis[3] = {sky_seen_gpu_.sun_direction[0], sky_seen_gpu_.sun_direction[1], sky_seen_gpu_.sun_direction[2]};
        const float moon_axis[3] = {sky_seen_gpu_.physical[4][0], sky_seen_gpu_.physical[4][1], sky_seen_gpu_.physical[4][2]};
        const float moon_irr[3] = {sky_seen_gpu_.physical[5][0], sky_seen_gpu_.physical[5][1], sky_seen_gpu_.physical[5][2]};
        sky_map_terms(sun_axis, sky_seen_gpu_.physical[3][3], sky_seen_gpu_.physical[8], std::exp(-sky_seen_gpu_.physical[6][0]), shown.physical[1], shown.physical[2], shown.physical[7][0]);
        sky_map_terms(moon_axis, sky_seen_gpu_.physical[4][3], moon_irr, std::exp(-sky_seen_gpu_.physical[6][1]), shown.physical[4], shown.physical[5], shown.physical[7][1]);
        auto lit = [](const float* rgb) { return rgb[0] > 0 || rgb[1] > 0 || rgb[2] > 0 ? 1.0f : 0.0f; };
        shown.physical[7][2] = lit(shown.physical[2]);
        shown.physical[7][3] = lit(shown.physical[5]);
        // the stars' fog layer column, whose slot the sun's terms took
        shown.physical[6][0] = sky_seen_gpu_.physical[7][0];
        if ((shown.flags & kSkyLayerPixels) != 0) {
            // the layer's terms where the map path reads nothing: its sky light, the camera in the map's window and under the base, cover and density
            const auto light = sky->colors.find("_LayerAmbient");
            for (std::size_t c = 0; c < 3; ++c) shown.physical[0][c] = light == sky->colors.end() ? 0.0f : light->second[c] * shown.exposure;
            for (std::size_t c = 0; c < 2; ++c) shown.physical[8][c] = sky_seen_gpu_.physical[1][c * 2] + shown.render_origin[c * 2] + sky_seen_gpu_.physical[2][c + 2] - shown.cloud_map[c];
            shown.physical[8][2] = sky_seen_gpu_.physical[1][3] - sky_seen_gpu_.physical[1][1] - shown.render_origin[1];
            shown.physical[3][0] = sky_seen_gpu_.physical[2][0];
            shown.physical[3][1] = sky_seen_gpu_.physical[2][1];
        }
    }
    sky_visible_ = camera_.camera.clear_flags == CameraClearFlags::Skybox && sky != nullptr;
    env_custom_ = custom != nullptr;
    if (env_custom_) { SkyInputs cin = in; resolve_textures(custom, cin); reflection_gpu_ = sky_params(custom, cin); }
    // a presented sky with a table of its own for the ground's light: the probe from that one, the reflections from the shown one
    const auto ambient_table = in.textures.find("_SkyViewAmbient");
    const bool ambient_apart = env_presented_ && sky_gpu_.kind == kSkyPhysical && ambient_table != in.textures.end() && ambient_table->second != 0;
    if (ambient_apart) {
        reflection_gpu_ = sky_gpu_;
        sky_gpu_.texture[0] = ambient_table->second;
        if (const auto s = in.samplers.find("_SkyViewAmbient"); s != in.samplers.end()) sky_gpu_.sampler[0] = s->second;
        env_custom_ = true;
    }

    // the bake inputs: ambient mode and colours, intensities, the reflection size and both skies
    bake_ambient_mode_ = static_cast<std::uint32_t>(surfaces.ambient_mode);
    bake_intensity_ = surfaces.ambient_intensity;
    const schema::Color cols[3] = {surfaces.ambient_sky_color, surfaces.ambient_equator_color, surfaces.ambient_ground_color};
    for (int c = 0; c < 3; ++c) { bake_colors_[c][0] = cols[c].r; bake_colors_[c][1] = cols[c].g; bake_colors_[c][2] = cols[c].b; bake_colors_[c][3] = 1; }
    const std::uint32_t resolution = std::clamp<std::uint32_t>(std::bit_floor(std::max<std::uint32_t>(surfaces.reflection_resolution, 16)), 16, 2048);
    Hash h;
    std::uint64_t sky_hash = 0;
    h.add(bake_ambient_mode_); h.add(bake_intensity_); h.bytes(bake_colors_, sizeof bake_colors_); h.add(resolution);
    {
        // what the raster reads has a hash of its own
        Hash read;
        if (env_presented_) read.add(presented.sky_key);  // the frame's sun and camera move continuously: the presenter names the steps that matter
        else read.add(sky_gpu_);
        if (own_table) read.add(physical_table_key_);  // a table that came after its material's change
        read.add(env_custom_);
        if (custom != nullptr) read.add(reflection_gpu_);  // the presenter's key names a sky apart from its ambient table
        h.add(read.h);
        sky_hash = read.h;
    }
    // A bake spread over frames follows one camera a frame: the frame camera, or the first one rendered when none draws to the screen.
    env_owner_ = env_in_frame_ && !capturing_ && (!secondary_ || (!screen_camera_ && env_owner_frame_ != env_frame_));
    if (env_owner_) env_owner_frame_ = env_frame_;
    const bool spread = (settings.environment_amortised || settings.environment_beside) && env_valid_;
    if (env_sky_waits_ && !sky_waits && !env_valid_) env_dirty_ = true;  // the light without the sky was not the first one
    env_sky_waits_ = sky_waits;
    const bool keeps = sky_waits && env_valid_ && resolution == env_resolution_;
    if ((!spread || env_owner_) && !keeps) env_sky_hash_ = sky_hash;
    if ((!spread || env_owner_) && !keeps && (h.h != env_hash_ || resolution != env_resolution_)) { env_hash_ = h.h; env_dirty_ = true; ++env_change_; }
    env_asked_change_ = env_change_ + (h.h != env_hash_ && !presented_sky && !keeps ? 1u : 0u);  // the owner counts it later in this frame

    // Textures recreated on a resolution change: the octahedral source at four times the reflection's resolution, chain atlas.
    if (resolution != env_resolution_ || !env_atlas_[env_front_].valid()) {
        for (r::TextureHandle& t : env_source_) if (t.valid()) { device_.destroy(t); t = {}; }
        for (r::TextureHandle& t : env_raster_) if (t.valid()) { device_.destroy(t); t = {}; }
        for (r::TextureHandle& t : env_atlas_) if (t.valid()) { device_.destroy(t); t = {}; }
        // a bake in flight ends with its textures: the next one is whole and at once
        env_stage_ = 0;
        env_fade_.left = 0;
        env_valid_ = false;
        env_resolution_ = resolution;
        env_source_size_ = resolution * 4;
        env_source_mips_ = log2_floor(env_source_size_) + 1;
        env_mips_ = std::min(kMaxReflectionMips, log2_floor(resolution) + 1);
        const std::uint32_t p0 = resolution + 2, p1 = (resolution >> 1) + 2;
        std::uint32_t column = 0;
        for (std::uint32_t m = 1; m < env_mips_; ++m) column += (resolution >> m) + 2;
        env_atlas_width_ = env_mips_ > 1 ? p0 + p1 : p0;
        env_atlas_height_ = std::max(p0, column);
        std::uint32_t y = 0;
        for (std::uint32_t m = 0; m < env_mips_; ++m) {
            const std::uint32_t inner = resolution >> m;
            const std::uint32_t x0 = m == 0 ? 0 : p0, y0 = m == 0 ? 0 : y;
            if (m > 0) y += inner + 2;
            env_mip_[m][0] = static_cast<float>(inner) / static_cast<float>(env_atlas_width_);
            env_mip_[m][1] = static_cast<float>(inner) / static_cast<float>(env_atlas_height_);
            env_mip_[m][2] = static_cast<float>(x0 + 1) / static_cast<float>(env_atlas_width_);
            env_mip_[m][3] = static_cast<float>(y0 + 1) / static_cast<float>(env_atlas_height_);
        }
        r::TextureDesc d;
        d.width = d.height = env_source_size_;
        d.mips = env_source_mips_;
        d.format = env_half_format_;
        d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | (env_float_targets_ ? 0u : r::TextureUsage::CopySource);
        d.name = "environment-source";
        env_source_[0] = device_.create_texture(d);
        d.name = "environment-custom-source";
        env_source_[1] = device_.create_texture(d);
        d.mips = 1;
        d.format = env_raster_format_;
        d.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        d.name = "environment-sky-raster";
        env_raster_[0] = device_.create_texture(d);
        d.name = "environment-custom-sky-raster";
        env_raster_[1] = device_.create_texture(d);
        r::TextureDesc a;
        a.width = env_atlas_width_; a.height = env_atlas_height_;
        a.format = env_half_format_;
        a.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        a.name = "environment-reflection";
        env_atlas_[env_front_] = device_.create_texture(a);
        env_source_state_[0] = env_source_state_[1] = r::ResourceState::Common;
        env_raster_state_[0] = env_raster_state_[1] = r::ResourceState::Common;
        for (auto& state : env_atlas_state_) state = r::ResourceState::Common;
        env_dirty_ = true;
    }

    // source: sgi2006, own, manual 15 "Fog on surfaces"
    env_fog_mode_ = env.fog ? static_cast<std::uint32_t>(env.fog_mode) : 0u;
    env_fog_color_[0] = env.fog_color.r; env_fog_color_[1] = env.fog_color.g; env_fog_color_[2] = env.fog_color.b; env_fog_color_[3] = env.fog_color.a;
    const float range = env.fog_end - env.fog_start;
    const float inv_range = std::abs(range) > 1e-4f ? 1.0f / range : 0.0f;
    env_fog_params_[0] = env.fog_density * 1.2011224087f;  // density / sqrt(ln 2)
    env_fog_params_[1] = env.fog_density * std::numbers::log2e_v<float>;
    env_fog_params_[2] = -inv_range;
    env_fog_params_[3] = env.fog_end * inv_range;
    const float inv_h = (std::isfinite(env.fog_height_scale) && env.fog_height_scale > 1e-4f) ? 1.0f / env.fog_height_scale : 0.0f;
    env_fog_linear_[0] = std::isfinite(inv_h) ? inv_h : 0.0f;
    env_fog_linear_[1] = (!neutral && std::isfinite(env.fog_sun_inscatter) && env.fog_sun_inscatter > 0.0f) ? env.fog_sun_inscatter : 0.0f;
    env_fog_linear_[2] = std::isfinite(env.fog_sun_anisotropy) ? std::clamp(env.fog_sun_anisotropy, 0.0f, 0.95f) : 0.6f;
    env_fog_linear_[3] = env_fog_mode_ == 1u && env.fog_display_mix ? 1.0f : 0.0f;
    // a Weather's medium: one extinction for the opaques, the clouds and the sky (manual 38, "The medium")
    env_fog_sky_view_ = 0xFFFFFFFFu;
    env_fog_zone_count_ = 0;
    env_fog_shafts_ = 0;
    env_fog_layer_[0] = 0; env_fog_layer_[1] = 150; env_fog_layer_[2] = 0; env_fog_layer_[3] = 1;
    if (env.fog && frame_override_.active && frame_override_.fog && frame_override_.fog_medium) {
        env_fog_mode_ = 4;
        env_fog_zone_count_ = std::min(frame_override_.fog_zone_count, kWeatherZones);
        env_fog_zone_base_ = frame_override_.fog_zone_base;
        std::memcpy(env_fog_zones_, frame_override_.fog_zones, sizeof env_fog_zones_);
        std::memcpy(env_fog_air_, frame_override_.fog_air, 16);
        env_fog_heights_[0] = frame_override_.fog_heights[0]; env_fog_heights_[1] = frame_override_.fog_heights[1]; env_fog_heights_[2] = frame_override_.fog_sky_horizon; env_fog_heights_[3] = 0;
        env_fog_sky_sun_[0] = frame_override_.fog_sky_sun[0]; env_fog_sky_sun_[1] = frame_override_.fog_sky_sun[1]; env_fog_sky_sun_[2] = frame_override_.fog_sky_sun[2];
        env_fog_sky_sun_[3] = static_cast<float>(presented_scale(frame_override_));  // the table's display units to scene units
        std::memcpy(env_fog_layer_, frame_override_.fog_layer, 16);
        env_fog_shafts_ = frame_override_.fog_shafts;
        for (int k = 0; k < 3; ++k) env_fog_sun_share_[k] = frame_override_.fog_sun_share[k];
        const std::uint32_t table = frame_override_.fog_sky_view != 0 ? texture_index(frame_override_.fog_sky_view) : 0u;
        if (table != 0) env_fog_sky_view_ = device_.bindless_alias(table, r::kBindlessGlobalWindow);  // the lit draws read it in any window
    }
    env_intensity_ = surfaces.reflection_intensity;
}

bool Renderer::run_environment_parts(std::uint32_t first, std::uint32_t last, std::uint32_t target) {
    JAGE_PROFILE_ZONE("environment-bake", "renderer");
    rg::Graph& graph = next_camera_graph();
    wait_for_cameras(graph);
    add_environment_bake(graph, first, last, target);
    if (!graph.compile()) { core::emit(core::Severity::Error, "renderer", "environment bake: the graph did not compile"); return false; }
    graph.execute();
    for (int q = 0; q < 3; ++q) camera_submitted_[q] = std::max(camera_submitted_[q], graph.submitted(static_cast<r::QueueType>(q)));
    if (last == env_parts_.size() && target != env_front_) {
        // the copy is its texture's last user, so the graph may move it to the queue that can leave the texture readable
        env_probe_queue_ = graph.submitted(r::QueueType::Copy) != 0 ? r::QueueType::Copy : r::QueueType::Graphics;
        env_probe_fence_ = graph.submitted(env_probe_queue_);
        env_probe_read_.clear();
        env_probe_read_.ask(device_, env_probe_readback_);
    }
    if (env_baked_at_ != frame_) { env_baked_work_ = 0; env_baked_texels_ = 0; env_baked_passes_ = 0; env_baked_start_ = false; }
    env_baked_start_ = env_baked_start_ || first == 0;
    for (std::uint32_t i = first; i < last; ++i) {
        env_baked_work_ += env_parts_[i].work;
        env_baked_texels_ += static_cast<std::uint64_t>(env_parts_[i].col1 - env_parts_[i].col0) * (env_parts_[i].row1 - env_parts_[i].row0);
    }
    env_baked_passes_ += last - first;
    env_baked_at_ = frame_;
    stats_.environment_baked = true;
    stats_.environment_bake_work = env_baked_work_;
    stats_.environment_bake_passes = env_baked_passes_;
    stats_.environment_bake_texels = env_baked_texels_;
    stats_.environment_bake_started = env_baked_start_;
    return true;
}

// The bake's passes for the latched inputs, at once or spread; a pass over a frame's work is cut into bands of its target's rows, a row over it into columns.
void Renderer::list_environment_bake() {
    env_parts_.clear();
    const std::uint32_t sources = env_flight_custom_ ? 2u : 1u;
    const std::uint64_t room = kEnvironmentFrameWork - kEnvironmentPassWork;
    const auto add = [&](EnvPart kind, std::uint32_t source, std::uint32_t mip, std::uint64_t texel_work, std::uint32_t cols, std::uint32_t rows) {
        EnvBakePart p;
        p.kind = kind; p.source = source; p.mip = mip;
        p.col1 = cols; p.row1 = rows;
        const std::uint64_t row_work = texel_work * cols;
        p.work = row_work * rows + kEnvironmentPassWork;
        if (row_work * rows <= room) { env_parts_.push_back(p); return; }
        // fsSkyRaster takes screen derivatives: its bands end on even rows and columns
        const std::uint32_t quad = kind == EnvPart::Raster ? 2u : 1u;
        const auto step_of = [&](std::uint64_t work) { return std::max(static_cast<std::uint32_t>(std::min<std::uint64_t>(room / work, 0x7FFFFFFFu)) / quad, 1u) * quad; };
        const bool by_columns = row_work * quad > room;
        const std::uint32_t row_step = by_columns ? quad : step_of(row_work), col_step = by_columns ? step_of(texel_work * quad) : cols;
        p.banded = true;
        for (std::uint32_t row = 0; row < rows; row += row_step) {
            for (std::uint32_t col = 0; col < cols; col += col_step, ++p.band) {
                p.row0 = row; p.row1 = std::min(row + row_step, rows);
                p.col0 = col; p.col1 = std::min(col + col_step, cols);
                p.work = texel_work * (p.col1 - p.col0) * (p.row1 - p.row0) + kEnvironmentPassWork;
                env_parts_.push_back(p);
            }
        }
    };
    for (std::uint32_t s = 0; s < sources; ++s) add(EnvPart::Raster, s, 0, kEnvironmentSkyWork, env_source_size_, env_source_size_);
    env_raster_parts_ = static_cast<std::uint32_t>(env_parts_.size());
    if (env_float_targets_) {
        const std::uint64_t block = (env_source_size_ + 31) / 32;
        for (std::uint32_t s = 0; s < sources; ++s) {
            add(EnvPart::ScaleBlocks, s, 0, block * block, 32, 32);
            add(EnvPart::Scale, s, 0, 1024, 1, 1);
        }
    }
    for (std::uint32_t s = 0; s < sources; ++s) {
        for (std::uint32_t m = 0; m < env_source_mips_; ++m) {
            // fsSky's loop: up to 16 by 16 texels of the raster a texel
            const std::uint32_t size = std::max(env_source_size_ >> m, 1u);
            const std::uint64_t n = std::min(1u << std::min(m, 4u), 16u);
            add(EnvPart::Sky, s, m, n * n, size, size);
        }
    }
    constexpr std::uint64_t kConvolveSamples = 256;  // fsConvolve's; its mip 0 reads the source once
    for (std::uint32_t m = 0; m < env_mips_; ++m) {
        const std::uint32_t padded = (env_resolution_ >> m) + 2;
        add(EnvPart::Convolve, 0, m, m == 0 ? 1 : kConvolveSamples, padded, padded);
    }
    add(EnvPart::Probe, 0, 0, env_float_targets_ ? 1024 : 0, 8, 1);
}

// A bake keeps the inputs of the frame it starts in, also when its last pass runs frames later.
void Renderer::latch_environment_inputs() {
    env_flight_change_ = env_sky_waits_ ? 0 : env_change_;
    env_flight_sky_hash_ = env_sky_hash_;
    env_flight_custom_ = env_custom_;
    env_fade_.flight_presented = env_presented_;
    env_fade_.flight_cuts = frame_override_.sky_cuts;
    env_flight_ambient_mode_ = bake_ambient_mode_;
    env_flight_intensity_ = bake_intensity_;
    std::memcpy(env_flight_colors_, bake_colors_, sizeof env_flight_colors_);
}

// Every bake binds all 3 non-float or all 6 float programs across its parts; checking all up front queues them together.
bool Renderer::env_bake_pipelines_ready() const {
    if (capture_waits()) return true;
    bool ok = bake_raster_ != nullptr && bake_raster_->ready_off_frame();
    ok = (bake_sky_ != nullptr && bake_sky_->ready_off_frame()) && ok;
    ok = (bake_convolve_ != nullptr && bake_convolve_->ready_off_frame()) && ok;
    ok = (env_fade_.program != nullptr && env_fade_.program->ready_off_frame()) && ok;
    if (env_float_targets_) {
        ok = (bake_scale_blocks_ != nullptr && bake_scale_blocks_->ready_off_frame()) && ok;
        ok = (bake_scale_ != nullptr && bake_scale_->ready_off_frame()) && ok;
        ok = (bake_sh_ != nullptr && bake_sh_->ready_off_frame()) && ok;
    }
    return ok;
}

void Renderer::bake_environment(const RenderSettings& settings) {
    const bool beside = settings.environment_beside && !env_fade_.whole;  // a frame that asked for a whole bake shades with it
    if (!settle_ambient_probe(!settings.environment_amortised && !beside)) core::emit(core::Severity::Error, "renderer", "environment bake: the ambient probe did not read back");
    // the graphs of one frame share its bake, its parts and its switch
    stats_.environment_baked = env_baked_at_ == frame_;
    stats_.environment_bake_work = stats_.environment_baked ? env_baked_work_ : 0;
    stats_.environment_bake_passes = stats_.environment_baked ? env_baked_passes_ : 0;
    stats_.environment_bake_texels = stats_.environment_baked ? env_baked_texels_ : 0;
    stats_.environment_bake_started = stats_.environment_baked && env_baked_start_;
    stats_.environment_bake_left = env_stage_ == 1 ? static_cast<std::uint32_t>(env_parts_.size()) - env_part_ : 0;
    stats_.environment_switched = env_switched_at_ == frame_;
    const bool whole = !settings.environment_amortised;
    const bool follows = env_presented_ && env_fade_.shown_presented && frame_override_.sky_cuts == env_fade_.shown_cuts;
    const bool turning = follows && (((env_stage_ != 0 || env_fade_.left != 0) && env_fade_.flight_frames > 1 && env_flight_whole_) ||
                                    (env_dirty_ && frame_override_.sky_fade_frames > 1 && env_sky_hash_ != env_flight_sky_hash_));
    const bool spread = (settings.environment_amortised || beside || turning) && env_valid_ && !env_fade_.whole;
    // a spread bake, and a presented sky's (its terms follow each view's camera), belong to the owner: other views read what is at the front
    const bool presented = env_presented_;
    if (!env_owner_ && (spread || (presented && env_valid_))) return;
    if (!spread) {
        if (env_stage_ != 0 || env_fade_.left != 0) { env_stage_ = env_fade_.left = 0; env_dirty_ = true; }
        if (beside && ambient_read_.buffer.valid() && env_atlas_state_[env_front_] == r::ResourceState::ShaderRead) return;  // one at a time, then the newest
        if (env_dirty_) {
            if (!env_bake_pipelines_ready()) return;
            env_dirty_ = false;
            latch_environment_inputs();
            list_environment_bake();
            if (!run_environment_parts(0, static_cast<std::uint32_t>(env_parts_.size()), env_front_)) return;
            // the copy follows the bake on the graphics queue; the camera block reads the probe as constants
            if (!read_ambient_probe(!beside)) core::emit(core::Severity::Error, "renderer", "environment bake: the ambient probe did not read back");
            if (!ambient_read_.buffer.valid()) env_shown_change_ = env_flight_change_;
            env_fade_.shown_presented = env_fade_.flight_presented;
            env_fade_.shown_cuts = env_fade_.flight_cuts;
            if (!env_owner_ && presented) env_dirty_ = true;  // a presented sky's first bake, by a view before the owner: the owner bakes it again
        }
        env_fade_.whole = false;
        // the owner's environment is at the front: a presenting host spreads its bakes from here on
        if (env_owner_ && !env_sky_waits_ && env_atlas_state_[env_front_] == r::ResourceState::ShaderRead) env_valid_ = true;
        return;
    }
    if (env_fade_.left != 0) {
        fade_environment();
        if (env_fade_.target != 2) return;
    }
    // into the textures no frame reads: a frame's work a frame, or whole in the frame of the change
    if (env_stage_ == 1 && env_sky_hash_ != env_flight_sky_hash_ && env_part_ < env_raster_parts_ && !env_raster_again_) {
        // the sky changed under its raster: the raster starts again with it, once, so a sky that changes every frame still bakes
        env_stage_ = 0;
        env_raster_again_ = true;
    } else if (env_stage_ == 0) {
        env_raster_again_ = false;
    }
    if (env_stage_ == 0) {
        if (!env_dirty_ || env_sky_waits_ || env_probe_read_.open(device_)) return;  // the last part writes the probe's buffer again
        const std::uint32_t back = env_front_ ^ 1u;
        if (!env_atlas_[back].valid()) {
            r::TextureDesc a = device_.texture_desc(env_atlas_[env_front_]);
            a.name = "environment-reflection-next";
            env_atlas_[back] = device_.create_texture(a);
            env_atlas_state_[back] = r::ResourceState::Common;
        }
        if (!env_sh_[back].valid()) {
            r::TextureDesc sd = device_.texture_desc(env_sh_[env_front_]);
            sd.name = "environment-sh-next";
            if (env_float_targets_) {
                env_sh_[back] = device_.create_texture(sd);
                env_sh_state_[back] = r::ResourceState::Common;
            } else {
                const std::array<std::uint8_t, 32> ones = {
                    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255,
                    255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
                sd.upload_state = r::ResourceState::ShaderRead;
                env_sh_[back] = device_.create_texture(sd, ones);
                env_sh_state_[back] = r::ResourceState::ShaderRead;
            }
        }
        if (!env_probe_readback_.valid()) {
            r::BufferDesc rb;
            const std::uint32_t cpu_pitch = r::texture_copy_pitch(32u * (env_half_format_ == r::Format::RGBA16Float ? 8u : 4u));
            rb.size = env_float_targets_ ? 256u : static_cast<std::uint64_t>(cpu_pitch) * 32u;
            rb.memory = r::MemoryKind::Readback;
            rb.usage = r::BufferUsage::CopyDest;
            rb.name = "ambient-probe-readback";
            env_probe_readback_ = device_.create_buffer(rb);
        }
        if (!env_atlas_[back].valid() || !env_sh_[back].valid() || !env_probe_readback_.valid()) return;
        env_dirty_ = false;
        latch_environment_inputs();
        list_environment_bake();
        env_part_ = 0;
        env_flight_whole_ = whole;
        env_fade_.flight_start = env_frame_;
        env_fade_.flight_frames = whole && !turning ? 0u : frame_override_.sky_fade_frames;
        env_stage_ = 1;
        env_stage_frame_ = env_frame_ - 1;
    }
    if (env_stage_ != 1 || env_stage_frame_ == env_frame_) return;
    if (!env_bake_pipelines_ready()) return;
    // the parts that fit a frame's work, one at least
    const auto count = static_cast<std::uint32_t>(env_parts_.size());
    std::uint32_t last = env_part_;
    for (std::uint64_t work = 0; last < count && (whole || last == env_part_ || work + env_parts_[last].work <= kEnvironmentFrameWork); ++last) work += env_parts_[last].work;
    if (!run_environment_parts(env_part_, last, env_front_ ^ 1u)) { env_stage_ = 0; env_dirty_ = true; return; }
    env_stage_frame_ = env_frame_;
    env_part_ = last;
    stats_.environment_bake_left = count - last;
    if (env_part_ == count) {
        env_stage_ = 2;
        env_switch_frame_ = env_frame_ + (env_flight_whole_ ? 1u : std::max(1u, device_.frames_in_flight()));
    }
}

// The frames read the bake from here on: the device's frame fences have finished the copy when the host runs a device frame per frame.
void Renderer::switch_environment() {
    if (env_stage_ == 2) {
        // the bake's probe is read when the device answered: the frames keep the front until then
        if (env_float_targets_ || (env_flight_ambient_mode_ == 0u && env_source_mips_ > 0)) {
            env_probe_read_.ask(device_, env_probe_readback_);
            if (!env_probe_read_.ready(device_)) return;
        }
        drop_ambient_probe();  // the first bake's, when this one overtook it
        std::memcpy(env_fade_.from, ambient_sh_, sizeof env_fade_.from);
        if (env_float_targets_) {
            if (device_.completed_value(env_probe_queue_) < env_probe_fence_) device_.wait(env_probe_queue_, env_probe_fence_);
            const auto* p = static_cast<const std::uint8_t*>(device_.map(env_probe_readback_));
            if (p != nullptr) std::memcpy(ambient_sh_, p, sizeof ambient_sh_);
            else core::emit(core::Severity::Error, "renderer", "environment bake: the ambient probe did not read back");
            device_.unmap(env_probe_readback_);
        } else if (env_flight_ambient_mode_ == 0u && env_source_mips_ > 0) {
            if (device_.completed_value(env_probe_queue_) < env_probe_fence_) device_.wait(env_probe_queue_, env_probe_fence_);
            const auto* p = static_cast<const std::uint8_t*>(device_.map(env_probe_readback_));
            const std::uint32_t sh_mip = env_source_mips_ > 6 ? env_source_mips_ - 6 : 0;
            const std::uint32_t mip_size = std::max(1u, env_source_size_ >> sh_mip);
            const bool half = env_half_format_ == r::Format::RGBA16Float;
            const std::uint32_t pitch = r::texture_copy_pitch(mip_size * (half ? 8u : 4u));
            if (p != nullptr) project_skybox_sh_cpu(p, mip_size, pitch, half, env_flight_intensity_, ambient_sh_);
            else core::emit(core::Severity::Error, "renderer", "environment bake: the ambient probe did not read back");
            device_.unmap(env_probe_readback_);
        } else {
            (void)read_ambient_probe(true);
        }
        // A cover or a cut needs the new sky at once.
        const bool follows = env_fade_.flight_cuts == env_fade_.shown_cuts && env_fade_.flight_cuts == frame_override_.sky_cuts;
        const bool overlap = !env_flight_whole_ && env_fade_.flight_frames != 0;
        const auto interval = overlap ? std::max(env_frame_ - env_fade_.flight_start, env_fade_.flight_frames) : kEnvironmentFadeFrames;
        env_fade_.frames = env_flight_whole_ ? env_fade_.flight_frames : interval;
        if (env_fade_.flight_presented && env_fade_.shown_presented && follows && !env_fade_.stand && env_fade_.frames > 1) {
            std::memcpy(env_fade_.to, ambient_sh_, sizeof env_fade_.to);
            std::memcpy(ambient_sh_, env_fade_.from, sizeof ambient_sh_);
            env_fade_.left = env_fade_.frames;
            env_fade_.target = overlap ? 2u : env_front_ ^ 1u;
            if (overlap) swap_environment(env_front_ ^ 1u, env_fade_.target);
            env_fade_.change = env_flight_change_;
            env_fade_.cuts = env_fade_.flight_cuts;
            env_stage_ = 0;
            return;
        }
    }
    env_front_ ^= 1u;
    env_stage_ = 0;
    env_shown_change_ = env_flight_change_;
    env_fade_.shown_presented = env_fade_.flight_presented;
    env_fade_.shown_cuts = env_fade_.flight_cuts;
    env_switched_at_ = frame_ + 1;  // the frame that begins
}

void Renderer::swap_environment(std::uint32_t a, std::uint32_t b) {
    std::swap(env_atlas_[a], env_atlas_[b]);
    std::swap(env_atlas_state_[a], env_atlas_state_[b]);
    std::swap(env_sh_[a], env_sh_[b]);
    std::swap(env_sh_state_[a], env_sh_state_[b]);
}

void Renderer::finish_environment_fade() {
    std::memcpy(ambient_sh_, env_fade_.to, sizeof ambient_sh_);
    swap_environment(env_front_, env_fade_.target);
    env_fade_.left = 0;
    env_shown_change_ = env_fade_.change;
    env_fade_.shown_presented = true;
    env_fade_.shown_cuts = env_fade_.cuts;
    env_switched_at_ = frame_ + 1;
}

// A frame of the fade: the shown probe and atlas take an even step towards the baked ones; the switch is the last one.
void Renderer::fade_environment() {
    if (env_fade_.tick == env_frame_ || env_fade_.left <= 1) return;
    env_fade_.tick = env_frame_;
    const float step = 1.0f / static_cast<float>(env_fade_.left);
    --env_fade_.left;
    const float t = 1.0f - static_cast<float>(env_fade_.left) / static_cast<float>(env_fade_.frames);
    for (std::size_t i = 0; i < 7; ++i) for (std::size_t c = 0; c < 4; ++c) ambient_sh_[i][c] = env_fade_.from[i][c] + (env_fade_.to[i][c] - env_fade_.from[i][c]) * t;
    const std::uint32_t front = env_front_, back = env_fade_.target;
    rg::Graph& graph = next_camera_graph();
    wait_for_cameras(graph);
    const rg::TextureId shown = graph.import_texture(env_atlas_[front], env_atlas_state_[front], "environment-reflection");
    const rg::TextureId baked = graph.import_texture(env_atlas_[back], env_atlas_state_[back], "environment-reflection-next");
    const rg::TextureId shown_sh = graph.import_texture(env_sh_[front], env_sh_state_[front], "environment-sh");
    const rg::TextureId baked_sh = graph.import_texture(env_sh_[back], env_sh_state_[back], "environment-sh-next");
    rg::PassDesc p;
    p.name = "environment-fade";
    // a device with texture slots binds what a pass declares, any other read is white there
    p.reads = {rg::ResourceUse{baked, rg::Access::ShaderRead}, rg::ResourceUse{baked_sh, rg::Access::ShaderRead}, rg::ResourceUse{shown_sh, rg::Access::ShaderRead}};
    rg::PassAttachment a;
    a.texture = shown;
    a.load = r::LoadOp::Load;
    a.store = r::StoreOp::Store;
    p.colors = {a};
    p.execute = [this, step, baked, baked_sh, shown_sh](rg::PassContext& ctx) {
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(env_atlas_width_), static_cast<float>(env_atlas_height_), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, env_atlas_width_, env_atlas_height_});
        ctx.list.set_pipeline(env_fade_.program->pipeline());
        BakePush b;
        b.source = device_.bindless_index(ctx.texture(baked));
        b.scale = device_.bindless_index(ctx.texture(baked_sh));
        b.scale_at = device_.bindless_index(ctx.texture(shown_sh));
        b.intensity = step;
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&b), sizeof b));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)graph.add_pass(std::move(p));
    for (const rg::TextureId id : {shown, baked, shown_sh, baked_sh}) graph.export_resource(id, r::ResourceState::ShaderRead);
    for (const std::uint32_t i : {front, back}) env_atlas_state_[i] = env_sh_state_[i] = r::ResourceState::ShaderRead;
    if (!graph.compile()) { core::emit(core::Severity::Error, "renderer", "environment fade: the graph did not compile"); return; }
    graph.execute();
    for (int q = 0; q < 3; ++q) camera_submitted_[q] = std::max(camera_submitted_[q], graph.submitted(static_cast<r::QueueType>(q)));
}

bool Renderer::read_ambient_probe(bool wait) {
    JAGE_PROFILE_ZONE("ambient-probe-readback", "renderer");
    drop_ambient_probe();
    float (&out)[7][4] = ambient_sh_;
    AmbientRead& a = ambient_read_;
    a.change = env_flight_change_;
    r::BufferDesc rb;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    r::CommandList* cl = nullptr;
    if (!env_float_targets_) {
        std::memset(out, 0, sizeof out);
        out[6][3] = 1.0f;
        if (env_flight_ambient_mode_ == 3u) {
            out[0][3] = env_flight_colors_[0][0]; out[1][3] = env_flight_colors_[0][1]; out[2][3] = env_flight_colors_[0][2];
            return true;
        }
        if (env_flight_ambient_mode_ == 1u) {
            for (int c = 0; c < 3; ++c) {
                const float S = env_flight_colors_[0][c], E = env_flight_colors_[1][c], G = env_flight_colors_[2][c];
                const float c0 = (S + 4.0f * E + G) / 6.0f;
                const float cy = 0.272165477f * (S - G);
                const float c6 = (5.0f / 192.0f) * (2.0f * E - S - G);
                const float c8 = (5.0f / 64.0f) * (2.0f * E - S - G);
                out[c][1] = cy; out[c][3] = c0 - c6;
                out[c + 3][2] = 3.0f * c6;
                out[6][c] = c8;
            }
            return true;
        }
        // Skybox ambient fallback without RGBA32Float render targets: read the 32x32 octahedral mip and project L0-L2 SH on CPU.
        const r::TextureHandle src = env_source_[0];
        if (!src.valid() || env_source_mips_ == 0) return true;
        const std::uint32_t sh_mip = env_source_mips_ > 6 ? env_source_mips_ - 6 : 0;
        a.mip_size = std::max(1u, env_source_size_ >> sh_mip);
        a.half = env_half_format_ == r::Format::RGBA16Float;
        a.pitch = r::texture_copy_pitch(a.mip_size * (a.half ? 8u : 4u));
        a.intensity = env_flight_intensity_;
        a.cpu = true;
        rb.size = std::max<std::uint64_t>(static_cast<std::uint64_t>(a.pitch) * a.mip_size, 256);
        rb.name = "ambient-probe-cpu-readback";
        a.buffer = device_.create_buffer(rb);
        cl = device_.create_command_list(r::QueueType::Graphics, "ambient-probe-cpu-readback");
        cl->begin();
        const r::TextureBarrier tb[] = {{src, env_source_state_[0], r::ResourceState::CopySource}};
        cl->barrier(tb, {});
        r::TextureRegion reg;
        reg.mip = sh_mip;
        reg.width = a.mip_size; reg.height = a.mip_size;
        cl->copy_texture_to_buffer(src, reg, a.buffer, 0, a.pitch);
        const r::TextureBarrier back[] = {{src, r::ResourceState::CopySource, env_source_state_[0]}};
        cl->barrier(back, {});
        cl->end();
    } else {
        const r::TextureHandle sh = env_sh_[env_front_];
        const r::ResourceState sh_state = env_sh_state_[env_front_];
        if (!sh.valid() || sh_state != r::ResourceState::ShaderRead) return false;
        rb.size = 256;  // one row padded to D3D12's copy pitch
        rb.name = "ambient-probe-readback";
        a.buffer = device_.create_buffer(rb);
        cl = device_.create_command_list(r::QueueType::Graphics, "ambient-probe-readback");
        cl->begin();
        const r::TextureBarrier tb[] = {{sh, sh_state, r::ResourceState::CopySource}};
        cl->barrier(tb, {});
        r::TextureRegion all;
        cl->copy_texture_to_buffer(sh, all, a.buffer, 0, 256);
        const r::TextureBarrier back[] = {{sh, r::ResourceState::CopySource, sh_state}};
        cl->barrier(back, {});
        cl->end();
    }
    r::CommandList* lists[] = {cl};
    a.list = cl;
    a.fence = device_.submit(r::QueueType::Graphics, lists);
    a.read.ask(device_, a.buffer);
    return settle_ambient_probe(wait);
}

// The probe's bytes once the device answered; without `wait` the frames before the GPU is past the copy keep the probe they had, as before a late answer.
bool Renderer::settle_ambient_probe(bool wait) {
    AmbientRead& a = ambient_read_;
    if (!a.buffer.valid()) return true;
    a.read.ask(device_, a.buffer);
    if (!a.read.ready(device_)) return true;
    if (wait) {
        JAGE_PROFILE_ZONE("ambient-probe-wait", "renderer");
        device_.wait(r::QueueType::Graphics, a.fence);
    } else if (device_.completed_value(r::QueueType::Graphics) < a.fence) return true;
    const auto* p = static_cast<const std::uint8_t*>(device_.map(a.buffer));
    if (p != nullptr && a.cpu) project_skybox_sh_cpu(p, a.mip_size, a.pitch, a.half, a.intensity, ambient_sh_);
    else if (p != nullptr) std::memcpy(ambient_sh_, p, sizeof ambient_sh_);
    device_.unmap(a.buffer);
    env_shown_change_ = a.change;
    drop_ambient_probe();
    return p != nullptr;
}

void Renderer::meet_first_environment(const RenderSettings& settings) {
    if (!env_unlit_) return;
    if (!settle_ambient_probe(!settings.environment_amortised && !settings.environment_beside)) core::emit(core::Severity::Error, "renderer", "environment bake: the ambient probe did not read back");
    if (env_shown_change_ == 0) return;
    env_unlit_ = false;
    reset_history();
}

void Renderer::note_environment(const RenderSettings& settings) {
    if (capturing_) return;
    const bool comes = settings.environment_beside && (env_sky_waits_ || ambient_read_.buffer.valid() || (env_flight_whole_ && (env_stage_ == 2 || env_fade_.left != 0)));
    env_unlit_ = env_unlit_ || (comes && env_shown_change_ == 0);
    env_comes_.store(!comes ? EnvironmentComes::None : env_shown_change_ == 0 ? EnvironmentComes::First : EnvironmentComes::Change, std::memory_order_release);
}

void Renderer::drop_ambient_probe() {
    if (ambient_read_.list != nullptr) device_.destroy_command_list(ambient_read_.list);
    if (ambient_read_.buffer.valid()) device_.destroy(ambient_read_.buffer);
    ambient_read_ = AmbientRead{};
}

void Renderer::add_environment_bake(rg::Graph& graph, std::uint32_t first, std::uint32_t last, std::uint32_t target) {
    // a custom reflection that came or went since the bake began waits for the next bake
    const bool custom = env_flight_custom_;
    // each texture enters the graph with the first part that names it and leaves it for the shaders
    rg::TextureId source_id[2], raster_id[2], blocks_id, scale_id, atlas_id, sh_id;
    rg::BufferId params_id[2];
    const auto source = [&](std::uint32_t s) {
        if (!source_id[s].valid()) source_id[s] = graph.import_texture(env_source_[s], env_source_state_[s], s == 0 ? "environment-source" : "environment-custom-source");
        return source_id[s];
    };
    const auto raster = [&](std::uint32_t s) {
        if (!raster_id[s].valid()) raster_id[s] = graph.import_texture(env_raster_[s], env_raster_state_[s], s == 0 ? "environment-sky-raster" : "environment-custom-sky-raster");
        return raster_id[s];
    };
    const auto blocks = [&] {
        if (!blocks_id.valid()) blocks_id = graph.import_texture(env_scale_[0], env_scale_state_[0], "environment-scale-blocks");
        return blocks_id;
    };
    const auto scale = [&] {
        if (env_float_targets_ && !scale_id.valid()) scale_id = graph.import_texture(env_scale_[1], env_scale_state_[1], "environment-scale");
        return scale_id;
    };
    for (std::uint32_t at = first; at < last; ++at) {
        const EnvBakePart part = env_parts_[at];
        const std::uint32_t s = part.source, m = part.mip;
        // a band draws its rows of the pass's triangle: the texels are those of the whole pass
        const std::uint32_t row0 = part.row0, rows = part.row1 - part.row0, col0 = part.col0, cols = part.col1 - part.col0;
        const std::string band = part.banded ? "." + std::to_string(part.band) : std::string();
        switch (part.kind) {
        // 1. the sky at every texel of a raster at mip 0 size, then every source mip as its footprint mean.
        case EnvPart::Raster: {
            if (!params_id[s].valid()) params_id[s] = graph.import_buffer(s == 0 ? sky_buffer_ : reflection_sky_buffer_, r::ResourceState::Common, s == 0 ? "sky-params" : "reflection-sky-params");
            post_pass_names_.push_back("environment-sky-raster-" + std::to_string(s) + band);
            rg::PassDesc rp;
            rp.name = post_pass_names_.back();
            rg::PassAttachment ra;
            ra.texture = raster(s);
            ra.load = part.band == 0 ? r::LoadOp::Clear : r::LoadOp::Load;
            ra.store = r::StoreOp::Store;
            rp.colors = {ra};
            const rg::BufferId raster_params = params_id[s];
            rp.reads = {rg::ResourceUse{raster_params, rg::Access::ShaderRead}};
            const GpuSkyParams sky_block = s == 0 ? sky_gpu_ : reflection_gpu_;
            rp.execute = [this, raster_params, sky_block, row0, rows, col0, cols](rg::PassContext& ctx) {
                ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(env_source_size_), static_cast<float>(env_source_size_), 0, 1});
                ctx.list.set_scissor(r::Rect{static_cast<std::int32_t>(col0), static_cast<std::int32_t>(row0), cols, rows});
                ctx.list.set_pipeline(bake_raster_->pipeline());
                bind_sky_block(ctx.list, slot_bake_raster_sky_, ctx.buffer(raster_params), sky_block);
                BakePush b;
                b.target_size = env_source_size_;
                ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&b), sizeof b));
                ctx.list.draw(3, 1, 0, 0);
            };
            (void)graph.add_pass(std::move(rp));
            break;
        }
        // each raster's scale (fsScale) into texel s: its largest and mean luminance by blocks, then the power of two
        case EnvPart::ScaleBlocks:
        case EnvPart::Scale: {
            const bool whole = part.kind == EnvPart::Scale;
            post_pass_names_.push_back(std::string(whole ? "environment-scale-" : "environment-scale-blocks-") + std::to_string(s) + band);
            rg::PassDesc p;
            p.name = post_pass_names_.back();
            rg::PassAttachment a;
            a.texture = whole ? scale() : blocks();
            a.load = s == 0 && part.band == 0 ? r::LoadOp::DontCare : r::LoadOp::Load;
            a.store = r::StoreOp::Store;
            p.colors = {a};
            const rg::TextureId from = whole ? blocks() : raster(s);
            p.reads = {rg::ResourceUse{from, rg::Access::ShaderRead}};
            const PostProgram* prog = whole ? bake_scale_ : bake_scale_blocks_;
            const std::uint32_t side = whole ? 1u : 32u;
            const std::uint32_t x0 = whole ? s : 32u * s;
            p.execute = [this, prog, from, side, x0, row0, rows, col0, cols](rg::PassContext& ctx) {
                ctx.list.set_viewport(r::Viewport{static_cast<float>(x0), 0, static_cast<float>(side), static_cast<float>(side), 0, 1});
                ctx.list.set_scissor(r::Rect{static_cast<std::int32_t>(x0 + col0), static_cast<std::int32_t>(row0), cols, rows});
                ctx.list.set_pipeline(prog->pipeline());
                BakePush b;
                b.target_size = side;
                b.origin_x = x0;
                b.source = device_.bindless_index(ctx.texture(from));
                b.source_size = env_source_size_;
                ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&b), sizeof b));
                ctx.list.draw(3, 1, 0, 0);
            };
            (void)graph.add_pass(std::move(p));
            break;
        }
        case EnvPart::Sky: {
            const std::uint32_t size = std::max(env_source_size_ >> m, 1u);
            post_pass_names_.push_back("environment-sky-" + std::to_string(s) + "-" + std::to_string(m) + band);
            rg::PassDesc p;
            p.name = post_pass_names_.back();
            rg::PassAttachment a;
            a.texture = source(s);
            a.mip = m;
            a.load = part.band == 0 ? r::LoadOp::Clear : r::LoadOp::Load;
            a.clear[3] = 0.0f;
            a.store = r::StoreOp::Store;
            p.colors = {a};
            const rg::TextureId from = raster(s), scaled = scale();
            p.reads = {rg::ResourceUse{from, rg::Access::ShaderRead}};
            if (scaled.valid()) p.reads.push_back(rg::ResourceUse{scaled, rg::Access::ShaderRead});
            const PostProgram* prog = bake_sky_;
            p.execute = [this, prog, from, scaled, size, m, s, row0, rows, col0, cols](rg::PassContext& ctx) {
                ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(size), static_cast<float>(size), 0, 1});
                ctx.list.set_scissor(r::Rect{static_cast<std::int32_t>(col0), static_cast<std::int32_t>(row0), cols, rows});
                ctx.list.set_pipeline(prog->pipeline());
                BakePush b;
                b.target_size = size; b.mip = m;
                b.source = device_.bindless_index(ctx.texture(from));
                b.source_size = env_source_size_;
                b.scale = scaled.valid() ? device_.bindless_index(ctx.texture(scaled)) : 0u;
                b.scale_at = s;
                ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&b), sizeof b));
                ctx.list.draw(3, 1, 0, 0);
            };
            (void)graph.add_pass(std::move(p));
            break;
        }
        // 2. the specular chain into the padded regions of the reflection atlas
        case EnvPart::Convolve: {
            if (!atlas_id.valid()) atlas_id = graph.import_texture(env_atlas_[target], env_atlas_state_[target], "environment-reflection");
            const rg::TextureId reflection_source = source(custom ? 1 : 0);
            const std::uint32_t padded = (env_resolution_ >> m) + 2;
            const auto x0 = static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(env_mip_[m][2] * static_cast<float>(env_atlas_width_)))) - 1;
            const auto y0 = static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(env_mip_[m][3] * static_cast<float>(env_atlas_height_)))) - 1;
            post_pass_names_.push_back("environment-convolve-" + std::to_string(m) + band);
            rg::PassDesc p;
            p.name = post_pass_names_.back();
            rg::PassAttachment a;
            a.texture = atlas_id;
            a.load = m == 0 && part.band == 0 ? r::LoadOp::Clear : r::LoadOp::Load;
            a.store = r::StoreOp::Store;
            a.clear[0] = a.clear[1] = a.clear[2] = 0; a.clear[3] = 1;
            p.colors = {a};
            p.reads = {rg::ResourceUse{reflection_source, rg::Access::ShaderRead}};
            const PostProgram* prog = bake_convolve_;
            p.execute = [this, prog, reflection_source, padded, x0, y0, m, row0, rows, col0, cols](rg::PassContext& ctx) {
                ctx.list.set_viewport(r::Viewport{static_cast<float>(x0), static_cast<float>(y0), static_cast<float>(padded), static_cast<float>(padded), 0, 1});
                ctx.list.set_scissor(r::Rect{static_cast<std::int32_t>(x0 + col0), static_cast<std::int32_t>(y0 + row0), cols, rows});
                ctx.list.set_pipeline(prog->pipeline());
                BakePush b;
                b.target_size = padded; b.mip = m; b.origin_x = x0; b.origin_y = y0;
                b.source = device_.bindless_index(ctx.texture(reflection_source));
                b.source_size = env_source_size_; b.source_mips = env_source_mips_;
                ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&b), sizeof b));
                ctx.list.draw(3, 1, 0, 0);
            };
            (void)graph.add_pass(std::move(p));
            break;
        }
        // 3. the ambient probe from the sky (a 32 by 32 mip: the projection is a low-pass filter anyway)
        case EnvPart::Probe: {
            if (env_float_targets_) {
                sh_id = graph.import_texture(env_sh_[target], env_sh_state_[target], "environment-sh");
                rg::PassDesc p;
                p.name = "environment-sh";
                rg::PassAttachment a;
                a.texture = sh_id;
                a.load = r::LoadOp::Clear;
                a.store = r::StoreOp::Store;
                a.clear[0] = a.clear[1] = a.clear[2] = a.clear[3] = 0;
                p.colors = {a};
                const rg::TextureId sky_source = source(0), scaled = scale();
                p.reads = {rg::ResourceUse{sky_source, rg::Access::ShaderRead}, rg::ResourceUse{scaled, rg::Access::ShaderRead}};
                const PostProgram* prog = bake_sh_;
                const std::uint32_t sh_mip = env_source_mips_ > 6 ? env_source_mips_ - 6 : 0;
                const std::uint32_t reflection_at = custom ? 1u : 0u;
                p.execute = [this, prog, sky_source, scaled, sh_mip, reflection_at](rg::PassContext& ctx) {
                    ctx.list.set_viewport(r::Viewport{0, 0, 8, 1, 0, 1});
                    ctx.list.set_scissor(r::Rect{0, 0, 8, 1});
                    ctx.list.set_pipeline(prog->pipeline());
                    BakePush b;
                    b.target_size = 8;
                    b.scale = device_.bindless_index(ctx.texture(scaled));
                    b.scale_at = reflection_at;
                    b.source = device_.bindless_index(ctx.texture(sky_source));
                    b.source_size = env_source_size_; b.source_mips = env_source_mips_; b.mip = sh_mip;
                    b.ambient_mode = env_flight_ambient_mode_;
                    b.intensity = env_flight_intensity_;
                    std::memcpy(b.sky, env_flight_colors_[0], 16); std::memcpy(b.equator, env_flight_colors_[1], 16); std::memcpy(b.ground, env_flight_colors_[2], 16);
                    ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&b), sizeof b));
                    ctx.list.draw(3, 1, 0, 0);
                };
                (void)graph.add_pass(std::move(p));
            }
            // a bake spread over frames: the probe's copy rides the last part, read when the frames switch to it
            if (target == env_front_) break;
            if (env_float_targets_) {
                rg::PassDesc c;
                c.name = "environment-probe-copy";
                c.queue = r::QueueType::Copy;
                const rg::TextureId from = sh_id;
                c.reads = {rg::ResourceUse{from, rg::Access::CopySource}};
                c.side_effects = true;
                const r::BufferHandle readback = env_probe_readback_;
                c.execute = [from, readback](rg::PassContext& ctx) {
                    r::TextureRegion all;
                    ctx.list.copy_texture_to_buffer(ctx.texture(from), all, readback, 0, 256);
                };
                (void)graph.add_pass(std::move(c));
            } else if (env_flight_ambient_mode_ == 0u && env_source_mips_ > 0) {
                const std::uint32_t sh_mip = env_source_mips_ > 6 ? env_source_mips_ - 6 : 0;
                const std::uint32_t mip_size = std::max(1u, env_source_size_ >> sh_mip);
                const std::uint32_t pitch = r::texture_copy_pitch(mip_size * (env_half_format_ == r::Format::RGBA16Float ? 8u : 4u));
                rg::PassDesc c;
                c.name = "environment-probe-copy";
                c.queue = r::QueueType::Copy;
                const rg::TextureId sky_src = source(0);
                c.reads = {rg::ResourceUse{sky_src, rg::Access::CopySource}};
                c.side_effects = true;
                const r::BufferHandle readback = env_probe_readback_;
                c.execute = [sky_src, readback, sh_mip, mip_size, pitch](rg::PassContext& ctx) {
                    r::TextureRegion reg;
                    reg.mip = sh_mip;
                    reg.width = mip_size; reg.height = mip_size;
                    ctx.list.copy_texture_to_buffer(ctx.texture(sky_src), reg, readback, 0, pitch);
                };
                (void)graph.add_pass(std::move(c));
            }
            break;
        }
        }
    }
    for (std::uint32_t s = 0; s < 2; ++s) {
        if (source_id[s].valid()) { graph.export_resource(source_id[s], r::ResourceState::ShaderRead); env_source_state_[s] = r::ResourceState::ShaderRead; }
        if (raster_id[s].valid()) { graph.export_resource(raster_id[s], r::ResourceState::ShaderRead); env_raster_state_[s] = r::ResourceState::ShaderRead; }
    }
    if (blocks_id.valid()) { graph.export_resource(blocks_id, r::ResourceState::ShaderRead); env_scale_state_[0] = r::ResourceState::ShaderRead; }
    if (atlas_id.valid()) { graph.export_resource(atlas_id, r::ResourceState::ShaderRead); env_atlas_state_[target] = r::ResourceState::ShaderRead; }
    if (sh_id.valid()) { graph.export_resource(sh_id, r::ResourceState::ShaderRead); env_sh_state_[target] = r::ResourceState::ShaderRead; }
    if (scale_id.valid()) { graph.export_resource(scale_id, r::ResourceState::ShaderRead); env_scale_state_[1] = r::ResourceState::ShaderRead; }
}

void Renderer::draw_skybox(r::CommandList& list, std::uint32_t samples, std::uint32_t width, std::uint32_t height, std::uint8_t form, bool ldr, bool clear) {
    // one triangle on the far plane for every camera: the shader finds each pixel's view ray
    list.set_viewport(r::Viewport{0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1});
    list.set_scissor(r::Rect{0, 0, width, height});
    const r::PipelineHandle pipeline = skybox_pipeline(samples, form, ldr, clear);
    if (!pipeline.valid()) return;
    list.set_pipeline(pipeline);
    if (clear) {
        list.set_parameter_buffer(r::BindingKind::ConstantBuffer, clear_fs_[ldr ? 2 : form == kFormMotion ? 1 : 0]->slot("gCamera"), camera_buffer_, 0);
        list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(fog_clear_.data()), sizeof fog_clear_));
        list.draw(3, 1, 0, 0);
        return;
    }
    list.set_parameter_buffer(r::BindingKind::ConstantBuffer, slot_sky_camera_, camera_buffer_, 0);
    bind_pass_textures(list, *sky_fs_);
    if (sky_map_active_) bind_sky_block(list, slot_sky_params_, sky_display_buffer_, sky_display_gpu_);
    else bind_sky_block(list, slot_sky_params_, sky_seen_buffer_, sky_seen_gpu_);
    list.draw(3, 1, 0, 0);
}

void Renderer::note_sky_texture(std::uint32_t index, r::TextureHandle texture, r::SamplerHandle sampler) {
    if (index == 0 || index == r::kInvalidBindless || !texture.valid()) return;
    const auto at = std::find_if(sky_textures_.begin(), sky_textures_.end(), [&](const auto& t) { return t.first == index; });
    if (at != sky_textures_.end()) at->second = texture;
    else sky_textures_.emplace_back(index, texture);
    if (sampler.valid() && device_.capabilities().binding == r::BindingModel::TextureSlots) device_.set_table_sampler(index, sampler);
}

void Renderer::bind_sky_block(r::CommandList& list, std::uint32_t slot, r::BufferHandle buffer, const GpuSkyParams& block) {
    std::array<r::TextureHandle, 8> reads;
    std::size_t count = 0;
    for (const std::uint32_t index : block.texture) {
        if (index == 0 || index == r::kInvalidBindless) continue;
        const auto at = std::find_if(sky_textures_.begin(), sky_textures_.end(), [&](const auto& t) { return t.first == index; });
        if (at != sky_textures_.end()) { reads[count++] = at->second; continue; }
        core::emit(core::Severity::Error, "renderer", "a sky block names the texture index " + std::to_string(index) + ", which its pass cannot declare: no noted sky texture has it (manual 15, \"Sky textures\")");
    }
    if (count != 0) list.use_resources(std::span<const r::TextureHandle>(reads.data(), count), {});
    list.set_parameter_buffer(r::BindingKind::ConstantBuffer, slot, buffer, 0);
}

std::vector<r::TextureHandle> Renderer::camera_slot_reads(std::string_view dither) const {
    std::vector<r::TextureHandle> reads;
    if (device_.capabilities().binding != r::BindingModel::TextureSlots) return reads;
    if (!dither.empty()) if (const r::TextureHandle h = textures_->texture(dither); h.valid()) reads.push_back(h);
    for (const r::TextureHandle h : {env_atlas_[env_front_], env_sh_[env_front_]}) if (h.valid()) reads.push_back(h);
    if (env_fog_sky_view_ != 0xFFFFFFFFu) if (const r::TextureHandle h = texture_handle(frame_override_.fog_sky_view); h.valid()) reads.push_back(h);
    return reads;
}

Renderer::SceneLighting Renderer::scene_lighting() const {
    return SceneLighting{camera_buffer_, light_buffer_, shadow_buffer_, cluster_buffer_, probe_buffer_, cluster_probe_buffer_, record_kind_, camera_slot_reads({})};
}

void Renderer::declare_scene_lighting(r::CommandList& list, const SceneLighting& scene) const {
    if (!scene.slot_reads.empty()) list.use_resources(scene.slot_reads, {});
}

void Renderer::bind_scene_lighting(r::CommandList& list, const SceneLighting& scene, std::span<const r::ShaderBinding> stage) const {
    for (const r::ShaderBinding& b : stage) {
        if (b.name == "gCamera") list.set_parameter_buffer(r::BindingKind::ConstantBuffer, b.slot, scene.camera, 0);
        else if (b.name == "gLights") list.set_parameter_buffer(scene.lights_kind, b.slot, scene.lights, 0);
        else if (b.name == "gShadows") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, scene.shadows, 0);
        else if (b.name == "gClusterLights") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, scene.clusters, 0);
        else if (b.name == "gProbes") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, scene.probes, 0);
        else if (b.name == "gClusterProbes") list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, scene.cluster_probes, 0);
    }
    bind_pass_textures(list, stage);
}

void Renderer::bind_pass_textures(r::CommandList& list, const Shader& s) const { bind_pass_textures(list, std::span<const r::ShaderBinding>(s.bindings)); }

void Renderer::bind_pass_textures(r::CommandList& list, std::span<const r::ShaderBinding> stage) const {
#if defined(__EMSCRIPTEN__)
    if (device_.capabilities().backend == r::Backend::WebGpu) {
        const auto fog = env_fog_sky_view_ != 0xFFFFFFFFu ? texture_handle(frame_override_.fog_sky_view) : r::TextureHandle{};
        const r::TextureHandle named[] = {shadow_atlas_, local_shadow_atlas_, env_atlas_[env_front_], env_sh_[env_front_], probe_atlas_tex_, fog};
        r::webgpu::named_pass_textures(list, named);
    }
#endif
    for (const r::ShaderBinding& b : stage) {
        if (b.kind != r::BindingKind::Texture || !b.name.starts_with("gPass")) continue;
        r::TextureHandle t;
        if (b.name == "gPassShadowAtlas") t = shadow_atlas_;
        else if (b.name == "gPassLocalShadows") t = local_shadow_atlas_.valid() ? local_shadow_atlas_ : shadow_atlas_;
        else if (b.name == "gPassEnvReflection") t = env_atlas_[env_front_];
        else if (b.name == "gPassEnvSH") t = env_sh_[env_front_];
        else if (b.name == "gPassProbeAtlas") t = probe_atlas_tex_;
        else if (b.name == "gPassFogSky" && env_fog_sky_view_ != 0xFFFFFFFFu) t = texture_handle(frame_override_.fog_sky_view);
        if (t.valid()) list.set_parameter_texture(r::BindingKind::Texture, b.slot, t, r::TextureRange{});
    }
}

bool Renderer::read_environment(EnvironmentReadback& out) {
    const r::TextureHandle env_atlas = env_atlas_[env_front_], env_sh = env_sh_[env_front_];
    const r::ResourceState atlas_state = env_atlas_state_[env_front_], sh_state = env_sh_state_[env_front_];
    if (!env_atlas.valid() || !env_sh.valid() || sh_state != r::ResourceState::ShaderRead) return false;
    // rows padded to 256 bytes and the atlas placed at a 512-byte offset (D3D12's copy footprint rules)
    const bool atlas_half = env_half_format_ == r::Format::RGBA16Float;
    const std::uint32_t sh_pitch = 256, atlas_bpp = atlas_half ? 8u : 4u, atlas_row = env_atlas_width_ * atlas_bpp, atlas_pitch = (atlas_row + 255u) & ~255u;
    const std::uint64_t sh_bytes = env_float_targets_ ? 512u : 0u;
    const std::uint64_t atlas_bytes = static_cast<std::uint64_t>(atlas_pitch) * env_atlas_height_;
    r::BufferDesc rb;
    rb.size = sh_bytes + atlas_bytes;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "environment-readback";
    const r::BufferHandle readback = device_.create_buffer(rb);
    r::CommandList* cl = device_.create_command_list(r::QueueType::Graphics, "environment-readback");
    cl->begin();
    if (env_float_targets_) {
        const r::TextureBarrier tb[] = {{env_sh, sh_state, r::ResourceState::CopySource}, {env_atlas, atlas_state, r::ResourceState::CopySource}};
        cl->barrier(tb, {});
        r::TextureRegion all;
        cl->copy_texture_to_buffer(env_sh, all, readback, 0, sh_pitch);
        cl->copy_texture_to_buffer(env_atlas, all, readback, sh_bytes, atlas_pitch);
        const r::TextureBarrier back[] = {{env_sh, r::ResourceState::CopySource, sh_state}, {env_atlas, r::ResourceState::CopySource, atlas_state}};
        cl->barrier(back, {});
    } else {
        const r::TextureBarrier tb[] = {{env_atlas, atlas_state, r::ResourceState::CopySource}};
        cl->barrier(tb, {});
        r::TextureRegion all;
        cl->copy_texture_to_buffer(env_atlas, all, readback, 0, atlas_pitch);
        const r::TextureBarrier back[] = {{env_atlas, r::ResourceState::CopySource, atlas_state}};
        cl->barrier(back, {});
    }
    cl->end();
    r::CommandList* lists[] = {cl};
    const std::uint64_t fence = device_.submit(r::QueueType::Graphics, lists);
    device_.wait(r::QueueType::Graphics, fence);
    const auto* p = static_cast<const std::uint8_t*>(device_.map(readback));
    if (p != nullptr) {
        if (env_float_targets_) {
            std::memcpy(out.sh, p, sizeof out.sh);
            std::memcpy(&out.atlas_scale, p + sizeof out.sh + 2 * sizeof(float), sizeof out.atlas_scale);
        } else {
            std::memcpy(out.sh, ambient_sh_, sizeof out.sh);
            out.atlas_scale = 1.0f;
        }
        out.atlas.resize(static_cast<std::size_t>(env_atlas_width_) * env_atlas_height_ * 4);
        if (atlas_half) {
            for (std::uint32_t y = 0; y < env_atlas_height_; ++y) std::memcpy(out.atlas.data() + static_cast<std::size_t>(y) * env_atlas_width_ * 4, p + sh_bytes + static_cast<std::size_t>(y) * atlas_pitch, atlas_row);
        } else {
            for (std::uint32_t y = 0; y < env_atlas_height_; ++y) {
                const std::uint8_t* row_p = p + sh_bytes + static_cast<std::size_t>(y) * atlas_pitch;
                for (std::uint32_t x = 0; x < env_atlas_width_; ++x) {
                    const std::size_t dst = (static_cast<std::size_t>(y) * env_atlas_width_ + x) * 4;
                    for (int c = 0; c < 3; ++c) out.atlas[dst + static_cast<std::size_t>(c)] = assets::half_from_float(assets::srgb_to_linear(static_cast<float>(row_p[x * 4 + static_cast<std::uint32_t>(c)]) / 255.0f));
                    out.atlas[dst + 3] = assets::half_from_float(static_cast<float>(row_p[x * 4 + 3]) / 255.0f);
                }
            }
        }
    }
    device_.unmap(readback);
    device_.destroy_command_list(cl);
    device_.destroy(readback);
    out.atlas_width = env_atlas_width_; out.atlas_height = env_atlas_height_; out.mips = env_mips_;
    std::memcpy(out.mip_scale_offset, env_mip_, sizeof env_mip_);
    return p != nullptr;
}

}  // namespace jage::renderer
