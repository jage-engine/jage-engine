// The water renderer (manual 37, "Rendering"): the ocean's FFT cascades per quality tier, the ocean grid, lakes and rivers drawn
// with JAGE/Water, and the water depth pre-pass; every renderer draws it.
#include "jage/renderer/camera_depth.hpp"
#include "fall_render.hpp"
#include "flow_asset.hpp"
#include "flow_shear.hpp"
#include "neighbours.hpp"
#include "jage/water/render.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/scene/origin.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/spline/render.hpp"
#include "jage/spline/spline.hpp"
#include "jage/water/dry.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/render.hpp"
#include "jage/weather/weather.hpp"
#include "phase.hpp"
#include "ripple_map.hpp"
#include "ripple_tile.hpp"
#include "shore_foam.hpp"
#include "spray_book.hpp"
#include "fall_rock.hpp"
#include "surf.hpp"
#include "wake_render.hpp"
#include "lake_surface.hpp"
#include "wet_bank.hpp"

namespace jage::water {
namespace {
namespace r = rhi;
namespace rg = rendergraph;
namespace rn = renderer;

constexpr std::uint32_t kCascades = 3;
// the pre-pass normal's w where no water is drawn: a filtered read that holds any of it lies over every roughness
constexpr float kNoWater = 1000;
// seconds between the spectrum's re-uploads turned to the time: the evolve's float phase stays under 64 s times the largest frequency
// (21 rad/s), about 1e-4 rad of rounding, whatever the session's time
constexpr double kEpochSeconds = 64;
// how far before a zone sea's zone reaches the drawn range its table set is made and evolving: the larger of 200 m and a quarter of
// the render distance
constexpr double kPreRollMetres = 200;
constexpr double kPreRollShare = 0.25;
// per tier (Low, Medium, High): the smallest cascade's table size (the two large ones carry the sampled sea: the reference lattice at
// every tier), the rings and segments of the ocean grid and its innermost spacing
struct TierShape { std::uint32_t size, rings, segments; float spacing; };
constexpr TierShape kTierShapes[3] = {{64, 96, 192, 1.5f}, {128, 144, 320, 0.8f}, {256, 200, 512, 0.5f}};
// the complex values a csFftLines threadgroup holds (ocean.slang's kFftLineCapacity): a table of 16 to that many points a line
constexpr std::uint32_t kFftLineCapacity = 256;
constexpr bool fits_fft_lines(std::uint32_t n) { return n >= 16 && n <= kFftLineCapacity && (n & (n - 1)) == 0; }
static_assert(fits_fft_lines(kReferenceSize) && fits_fft_lines(kTierShapes[0].size) && fits_fft_lines(kTierShapes[1].size) && fits_fft_lines(kTierShapes[2].size));
const TierShape& shape_of(OceanTier tier) { return kTierShapes[tier == OceanTier::Low ? 0 : tier == OceanTier::Medium ? 1 : 2]; }

// A sea's table sets: the two large cascades on the reference lattice and the smallest at the tier's size, one set when they match.
struct SetShape { std::uint32_t first, count, n; };
std::vector<SetShape> set_shapes(std::uint32_t large, std::uint32_t small) {
    if (large == small) return {{0, kCascades, large}};
    return {{0, kCascades - 1, large}, {kCascades - 1, 1, small}};
}
// The CPU half of a set: the sea state's spectra, their frequencies and the displacement mask; the GPU's copy is turned to an epoch.
struct SetSpectrum { std::vector<float> spectra, mask; std::vector<double> omega; };
std::vector<SetSpectrum> sea_spectra(const SeaState& s, const std::vector<SetShape>& shapes) {
    JAGE_PROFILE_ZONE("water.render.spectrum", "water");
    const double depth = static_cast<double>(std::max(0.1f, s.depth));
    const auto n_of = [&](std::uint32_t c) { return c < shapes[0].count ? shapes[0].n : shapes.back().n; };
    std::vector<SetSpectrum> out(shapes.size());
    for (std::size_t si = 0; si < shapes.size(); ++si) {
        const SetShape& sh = shapes[si];
        SetSpectrum& t = out[si];
        const std::uint32_t n = sh.n;
        const std::size_t n2 = std::size_t{n} * n;
        t.spectra.reserve(n2 * 4 * sh.count);
        t.omega.assign(n2 * sh.count, 0.0);
        for (std::uint32_t k = 0; k < sh.count; ++k) {
            const std::uint32_t c = sh.first + k;
            // the band ends at this table's Nyquist and starts at the larger cascade's table's
            const Spectrum sp = build_spectrum(s, c, n, n, c > 0 ? n_of(c - 1) : n);
            t.spectra.insert(t.spectra.end(), sp.data.begin(), sp.data.end());
            const double dk = 2.0 * 3.14159265358979323846 / static_cast<double>(sp.tile);
            double* omega = t.omega.data() + std::size_t{k} * n2;
            jobs::Counter done;
            jobs::parallel_for(jobs::ParallelForDesc{"water.render.omega", "water", n, 16, [&](std::size_t b, std::size_t e) {
                for (std::size_t j = b; j < e; ++j) {
                    for (std::uint32_t i = 0; i < n; ++i) {
                        const double kx = (static_cast<double>(i) - n / 2) * dk, kz = (static_cast<double>(j) - n / 2) * dk;
                        omega[j * n + i] = dispersion(std::sqrt(kx * kx + kz * kz), depth);
                    }
                }
            }, &done, nullptr, false});
            jobs::wait(done);
        }
        // only the sampled cascades have a mask: a set of the smallest cascade alone builds no sampler for it
        const std::vector<float> mask = sh.first < Sampler::kSampledCascades ? displacement_mask(s, n) : std::vector<float>(n2 * kCascades, 1.0f);
        t.mask.assign(mask.begin() + static_cast<std::ptrdiff_t>(n2 * sh.first), mask.begin() + static_cast<std::ptrdiff_t>(n2 * (sh.first + sh.count)));
    }
    return out;
}

// the modes a job turns to an epoch: about a quarter of a millisecond of work
constexpr std::size_t kTurnPiece = 4096;
// Modes b to e of a set turned to an epoch's seconds in double: h0 e^{iwT} and conj(h0(-k)) e^{-iwT}, four floats a mode.
void turn_modes(const SetSpectrum& s, double epoch, std::size_t b, std::size_t e, float* out) {
    if (epoch == 0) { std::memcpy(out + b * 4, &s.spectra[b * 4], (e - b) * 16); return; }
    for (std::size_t i = b; i < e; ++i) {
        const float* d = &s.spectra[i * 4];
        float* o = out + i * 4;
        double sw, cw;
        core::detmath::sincos(s.omega[i] * epoch, sw, cw);
        const double ar = static_cast<double>(d[0]), ai = static_cast<double>(d[1]), br = static_cast<double>(d[2]), bi = static_cast<double>(d[3]);
        o[0] = static_cast<float>(ar * cw - ai * sw);
        o[1] = static_cast<float>(ar * sw + ai * cw);
        o[2] = static_cast<float>(br * cw + bi * sw);
        o[3] = static_cast<float>(bi * cw - br * sw);
    }
}
// The upload of a set at an epoch, the caller waiting for the job system: the turned modes, then the displacement mask (four modes to a float4).
std::vector<float> turn_now(const SetSpectrum& s, double epoch) {
    std::vector<float> data(s.spectra.size() + s.mask.size());
    jobs::Counter done;
    jobs::parallel_for(jobs::ParallelForDesc{"water.render.epoch", "water", s.omega.size(), kTurnPiece, [&](std::size_t b, std::size_t e) { turn_modes(s, epoch, b, e, data.data()); }, &done, nullptr, false});
    jobs::wait(done);
    std::copy(s.mask.begin(), s.mask.end(), data.begin() + static_cast<std::ptrdiff_t>(s.spectra.size()));
    return data;
}
// The same upload made off the frame: pieces of kTurnPiece modes that queue one another, so one worker at a time turns and no frame waits.
struct Turn {
    std::shared_ptr<const SetSpectrum> source;
    double epoch = -1;
    std::vector<float> data;
    std::size_t next = 0;                            // the modes turned, the running piece's alone
    std::atomic<bool> ready{false}, dropped{false};  // dropped: its set has other spectra or another epoch now
};
void queue_turn(const std::shared_ptr<Turn>& turn) {
    jobs::JobDesc job;
    job.name = "water.render.epoch-ahead";
    job.subsystem = "water";
    job.fn = [turn] {
        if (turn->dropped.load(std::memory_order_acquire)) return;
        const SetSpectrum& src = *turn->source;
        if (turn->next == 0) turn->data.resize(src.spectra.size() + src.mask.size());
        const std::size_t end = std::min(src.omega.size(), turn->next + kTurnPiece);
        turn_modes(src, turn->epoch, turn->next, end, turn->data.data());
        turn->next = end;
        if (end < src.omega.size()) { queue_turn(turn); return; }
        std::copy(src.mask.begin(), src.mask.end(), turn->data.begin() + static_cast<std::ptrdiff_t>(src.spectra.size()));
        turn->ready.store(true, std::memory_order_release);
    };
    jobs::run(std::move(job));
}

// The vertex the material programs read (JAGE's 64-byte GpuVertex): the attributes of the depth pre-pass's pipeline.
constexpr r::VertexAttribute kMeshAttributes[] = {
    {0, r::VertexFormat::Float3, 0, 0, "POSITION", 0}, {1, r::VertexFormat::Float3, 12, 0, "NORMAL", 0}, {2, r::VertexFormat::Float4, 24, 0, "TANGENT", 0},
    {3, r::VertexFormat::Float2, 40, 0, "TEXCOORD", 0}, {4, r::VertexFormat::Float2, 48, 0, "TEXCOORD", 1}, {5, r::VertexFormat::UByte4Norm, 56, 0, "COLOR", 0}};

struct OceanPush {
    std::uint32_t n = 0, ns = 0, vertical = 0, cascades = kCascades;  // vertical: the depth pre-pass's draw's wake slope gain's bits
    float time = 0, depth = 100, choppiness = 1, dt = 0;  // dt: the depth pre-pass's draw's fine ripple band (water.slang's detail)
    float tiles[4] = {512, 96, 18, 0.6f};
    std::uint32_t cascade = 0, field = 0;
    float field_texel[2] = {0, 0}, streaks = 0;
    std::uint32_t grid = 0, displaced = 0, first = 0;
    float surface[4] = {0, 0, 0, 0}, flow[2] = {0, 0}, roughness = 0, flow_rotation_w = 1;
    float field_rect[4] = {0, 0, 0, 0};  // and its flow field (manual 37, "Flow fields")
};
// what the normal pre-pass reads of a body beside its push, 256 bytes a body: ocean.slang's WaterBody
struct BodyRow { float sides[4] = {0, 0, 0, 0}, part[2] = {0, 0}, map = 0, pad0 = 0, drift[4] = {0, 0, 0, 0}, drifting = 0, blend = 0, lake_state = 0, pad1 = 0, lake_drift[4] = {0, 0, 0, 0};
    float patch_x[4] = {0, 0, 0, 0}, patch_z[4] = {0, 0, 0, 0}, patch_up[4] = {0, 0, 0, 0}, patch_centre[4] = {0, 0, 0, 0}, patch_sides[4] = {0, 0, 0, 0}, patch_uv[4] = {0, 0, 0, 0}; };
static_assert(sizeof(BodyRow) == 176, "BodyRow mirrors ocean.slang's WaterBody");
static_assert(sizeof(OceanPush) == 128 && sizeof(OceanPush) <= r::kMaxPushConstantBytes, "OceanPush mirrors ocean.slang");
// water_reflection.slang's push and parameters
struct ReflectionPush {
    std::uint32_t front, normal, depth, color, point_sampler, linear_sampler, steps, refine;
    float size[2], span, cone;
    std::uint32_t mixed, sky_depth, trace, pad;
};
static_assert(sizeof(ReflectionPush) == 64 && sizeof(ReflectionPush) <= r::kMaxPushConstantBytes, "ReflectionPush mirrors water_reflection.slang");
struct ReflectionParams { float right[4], up[4], forward[4], offset[4], rim[4], sun[4], moon[4]; };
static_assert(sizeof(ReflectionParams) == 112);

// The distance to each side of the frustum and the two discs, in the ray's view coordinates.
void reflection_sky(const rn::FeatureFrame& f, ReflectionParams& p) {
    if (f.reflected_sky <= 0) return;
    const auto& sky = f.renderer.frame_override().skybox;
    const auto shape = sky.color("_CloudShape");
    p.offset[3] = f.reflected_sky;
    const auto scale = [](float focal, float side) { return 1.0f / std::sqrt(focal * focal + side * side); };
    p.rim[0] = scale(p.right[3], 1 - p.offset[0]);
    p.rim[1] = scale(p.up[3], 1 - p.offset[1]);
    p.rim[2] = scale(p.right[3], 1 + p.offset[0]);
    p.rim[3] = scale(p.up[3], 1 + p.offset[1]);
    const auto disc = [&](const std::array<float, 4>& axis, float radius, float (&out)[4]) {
        const auto along = [&](const float (&v)[4]) { return axis[0] * v[0] + axis[1] * v[1] + axis[2] * v[2]; };
        out[0] = along(p.right);
        out[1] = along(p.up);
        out[2] = along(p.forward);
        out[3] = 2.0f * std::sin(0.54f * radius);  // chord at the sky shader's outer radius
    };
    disc(sky.color("_SunDirection"), shape[3], p.sun);
    const auto moon = sky.color("_MoonDirection");
    disc(moon, moon[3], p.moon);
}
// the shore field's passes (water_shore.slang)
struct ShorePush { std::uint32_t a, b, size, step; };
static_assert(sizeof(ShorePush) == 16 && sizeof(ShorePush) <= r::kMaxPushConstantBytes, "ShorePush mirrors water_shore.slang");
struct ShoreParams { float view_projection[16], view_z[4], grid[4], previous[4], body[4], shape[4]; std::uint32_t dry[4]; float dry_place[4], exposure_at[4], exposure_map[4]; std::uint32_t exposure_kept[4]; };
static_assert(sizeof(ShoreParams) == 224, "ShoreParams mirrors water_shore.slang");
// a body with surf the camera's shore field may be made for: its distance from the camera, its key, the surf
struct SurfPick { double distance = 0; std::uint64_t key = 0; rn::ShoreSurfFrame body; bool ocean = false; ExposureRef exposure; };
// the march per tier (Medium, High): its steps over the ray's screen span and the bisections after the first step behind the opaques
struct ReflectionMarch { std::uint32_t span, steps, refine; };
constexpr ReflectionMarch kReflectionMarch[2] = {{2, 32, 4}, {1, 64, 6}};
static_assert(kReflectionMarch[0].steps % 4 == 0 && kReflectionMarch[1].steps % 4 == 0);
struct PassFrame {
    float view_projection[16], view[16], camera[4], corner[4];
    std::uint32_t displacement[4], derivatives[4];
    float tiles[4], ocean[4], texel[4], pixel_x[4], pixel_y[4], wrap[2][4], phase[3][4];
    float slope_variance[4];  // WaterWaves::slope_variance: the cascades' mean squared slopes
    std::uint32_t zone_info[4];  // the weather zones' records, the zone sea sets (1 to y)
    std::uint32_t sea_displacement[rn::kZoneSeaSets][4], sea_derivatives[rn::kZoneSeaSets][4];
    rn::WeatherZoneGpu zones[rn::kWeatherZones];
    float origin[4];  // the renderer's render origin: camera, views, rest positions and the zones' x and z are relative to it
    float clock[4];   // rn::shader_clock_split of the flow phases' seconds (the water clock when set)
    float surf_ground[4];  // the retained field, with its level in origin.w
    float wake[4][4];  // the wake field's slots (water_wake.slang's kWakeSlots): wake[0][0] its bindless index as uint bits, 0 none
    std::uint32_t dry[4];  // the volumes the ocean stays out of (water_dry.slang's DryWords)
    float dry_place[4];
    float surf_phase[4], surf_place[4];  // rn::shore_surf_place
    float world_origin[4];  // x and z of the world's origin, which the flow's patterns lie on
};
static_assert(sizeof(PassFrame) == 2592, "PassFrame mirrors ocean.slang");
static_assert(rn::kZoneSeaSets + 1 == kMaxSeas, "a GPU set for every sea state a world holds");
// The pre-pass camera's view rays at unit view depth (manual 37, "The cascades' mip level"): the target's corner, the steps a pixel right and down
void pixel_rays(const rn::Mat4& world, const rn::Mat4& projection, bool orthographic, std::uint32_t width, std::uint32_t height, PassFrame& pf) {
    float axis[3][3];
    for (int a = 0; a < 3; ++a) {
        const float* m = &world.m[a * 4];
        const float l = std::max(std::sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]), 1e-20f);
        for (int k = 0; k < 3; ++k) axis[a][k] = m[k] / l;
    }
    const float sx = 2.0f / (projection.m[0] * static_cast<float>(std::max(1u, width))), sy = 2.0f / (projection.m[5] * static_cast<float>(std::max(1u, height)));
    const float x0 = (projection.m[8] - 1.0f) / projection.m[0], y0 = (projection.m[9] + 1.0f) / projection.m[5];
    for (int k = 0; k < 3; ++k) {
        pf.pixel_x[k] = axis[0][k] * sx;
        pf.pixel_y[k] = -axis[1][k] * sy;
        pf.corner[k] = orthographic ? -axis[2][k] : -axis[2][k] + axis[0][k] * x0 + axis[1][k] * y0;
    }
    // an orthographic camera steps the rays' origins
    pf.pixel_x[3] = orthographic ? 1.0f : 0.0f;
    pf.pixel_y[3] = pf.corner[3] = 0.0f;
}

// once a world: more zones reach the drawn sea than the GPU's records hold
std::mutex g_records_warn_mutex;
std::unordered_set<std::uint64_t> g_records_warned;
void warn_records(const ecs::World& world, std::size_t reached) {
    const std::lock_guard<std::mutex> lock(g_records_warn_mutex);
    if (!g_records_warned.insert(world.id()).second) return;
    core::emit(core::Severity::Warning, "water", std::to_string(reached) + " weather zones reach the drawn sea and the GPU holds " + std::to_string(rn::kWeatherZones) +
               ": the nearest draw their seas, the others the world's (manual 37, \"The sea in weather zones\")");
}

r::BindingKind binding_kind(shaders::BindingKind k) {
    switch (k) {
        case shaders::BindingKind::ConstantBuffer: return r::BindingKind::ConstantBuffer;
        case shaders::BindingKind::Texture: return r::BindingKind::Texture;
        case shaders::BindingKind::Sampler: return r::BindingKind::Sampler;
        case shaders::BindingKind::StorageTexture: return r::BindingKind::StorageTexture;
        case shaders::BindingKind::PushConstant: return r::BindingKind::PushConstants;
        default: return r::BindingKind::StorageBuffer;
    }
}

struct Shader {
    shaders::CompileResult result;
    std::vector<r::ShaderBinding> bindings;
    std::unique_ptr<r::ShaderObject> object;
    r::PipelineHandle pipeline;
    [[nodiscard]] std::uint32_t slot(std::string_view name) const { for (const r::ShaderBinding& b : bindings) if (b.name == name) return b.slot; return r::kNoParameterSlot; }
};

shaders::CompileRequest request(r::Device& dev, std::string_view entry, shaders::Stage stage, std::string_view file = "ocean.slang") {
    shaders::CompileRequest req;
    req.source_path = platform::join(platform::join(shaders::engine_library_path(), "water"), std::string(file));
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "renderer"));
    req.entry = std::string(entry);
    req.stage = stage;
    req.target = r::shader_target(dev);
    req.site = "water/render.cpp";
    return req;
}

// ocean.slang's stages: the first frame with water builds the first six, the first with a screen-space reflection the last three
struct OceanStage { const char* entry; shaders::Stage stage; };
constexpr OceanStage kOceanStages[] = {{"csEvolve", shaders::Stage::Compute}, {"csFftLines", shaders::Stage::Compute}, {"csUnpack", shaders::Stage::Compute}, {"csDownsample", shaders::Stage::Compute},
                                       {"vsFrontDepth", shaders::Stage::Vertex}, {"fsFrontDepth", shaders::Stage::Fragment}, {"vsFrontDepthNormal", shaders::Stage::Vertex}, {"fsFrontDepthNormal", shaders::Stage::Fragment},
                                       {"fsFrontDepthNormalLow", shaders::Stage::Fragment}};
// and beside volumes the ocean stays out of (manual 37, "Dry volumes"), built once a world has one
constexpr OceanStage kDryStages[] = {{"vsFrontDepthDry", shaders::Stage::Vertex}, {"fsFrontDepthDry", shaders::Stage::Fragment}, {"fsFrontDepthNormalDry", shaders::Stage::Fragment}, {"fsFrontDepthNormalLowDry", shaders::Stage::Fragment}};

// and with a camera at or in the water (manual 37, "Underwater"): the pre-pass tells the side a surface is seen from
constexpr OceanStage kSidedStages[] = {{"vsFrontDepthDry", shaders::Stage::Vertex}, {"fsFrontDepthSided", shaders::Stage::Fragment}, {"fsFrontDepthNormalSided", shaders::Stage::Fragment}, {"fsFrontDepthNormalLowSided", shaders::Stage::Fragment}};

bool compile_from_result(r::Device& dev, std::string_view entry, shaders::Stage stage, Shader& out, std::string& error, std::string_view file = "ocean.slang") {
    out.bindings.clear();
    for (const shaders::Binding& b : out.result.bindings) out.bindings.push_back(r::ShaderBinding{b.name, binding_kind(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
    r::ShaderDesc sd;
    sd.stage = stage == shaders::Stage::Compute ? r::ShaderStage::Compute : stage == shaders::Stage::Vertex ? r::ShaderStage::Vertex : r::ShaderStage::Fragment;
    sd.code = out.result.code;
    sd.entry = shaders::entry_function_name(entry);
    sd.bindings = out.bindings;
    if (out.result.threadgroup.size() == 3) for (int i = 0; i < 3; ++i) sd.threadgroup[i] = out.result.threadgroup[static_cast<std::size_t>(i)];
    sd.code_hash = out.result.key;
    sd.name = "water-ocean";
    out.object = dev.create_shader(sd);
    if (out.object == nullptr) { error = "create_shader failed for " + std::string(file) + " " + std::string(entry); return false; }
    if (stage != shaders::Stage::Compute) return true;
    r::ComputePipelineDesc cd;
    cd.compute = out.object.get();
    cd.name = "water-ocean";
    out.pipeline = dev.create_compute_pipeline(cd);
    if (!out.pipeline.valid()) { error = std::string(file) + " " + std::string(entry) + ": no pipeline"; return false; }
    return true;
}

bool compile(r::Device& dev, std::string_view entry, shaders::Stage stage, Shader& out, std::string& error, std::string_view file = "ocean.slang") {
    const shaders::UncheckedAnswers for_a_frame;
    out.result = shaders::compile(request(dev, entry, stage, file));
    if (!out.result.ok) { error = std::string(file) + " " + std::string(entry) + ": " + out.result.diagnostics; return false; }
    return compile_from_result(dev, entry, stage, out, error, file);
}

constexpr const char* kOceanComputeEntries[4] = {"csEvolve", "csFftLines", "csUnpack", "csDownsample"};

bool ocean_compute_supported(r::Device& dev, std::array<shaders::CompileResult, 4>* compiled, std::string& error, bool& compile_failed, bool warn) {
    compile_failed = false;
    const r::Capabilities& caps = dev.capabilities();
    if (caps.backend == r::Backend::Null) return false;
    if (!caps.compute) {
        if (warn) (void)r::compute_family_supported(caps, "water/ocean", {}, "fragment mode-sum cascades", "water");
        return false;
    }
    if (!caps.storage_textures || !dev.supports_format(r::Format::RGBA16Float, r::TextureUsage::Sampled | r::TextureUsage::Storage)) {
        if (warn) core::emit(core::Severity::Warning, "water", "water/ocean (csUnpack): RGBA16Float storage textures unavailable; using fragment mode-sum cascades");
        return false;
    }
    std::array<shaders::CompileResult, 4> local;
    std::array<r::ComputeEntryNeeds, 4> needs{};
    for (std::size_t i = 0; i < 4; ++i) {
        local[i] = shaders::compile(request(dev, kOceanComputeEntries[i], shaders::Stage::Compute));
        if (!local[i].ok) {
            error = std::string("ocean.slang ") + kOceanComputeEntries[i] + ": " + local[i].diagnostics;
            compile_failed = true;
            return false;
        }
        std::uint32_t tg[3] = {1, 1, 1};
        if (local[i].threadgroup.size() == 3) for (int k = 0; k < 3; ++k) tg[k] = local[i].threadgroup[static_cast<std::size_t>(k)];
        needs[i] = r::compute_entry_needs(kOceanComputeEntries[i], local[i].compute_storage_buffers, local[i].compute_storage_images, tg, local[i].shared_memory_bytes);
    }
    if (warn) {
        if (!r::compute_family_supported(caps, "water/ocean", needs, "fragment mode-sum cascades", "water")) return false;
    } else {
        for (const r::ComputeEntryNeeds& n : needs) if (!r::compute_entry_limit_excess(caps, n).empty()) return false;
    }
    if (compiled != nullptr) *compiled = std::move(local);
    return true;
}

struct Tracked { r::BufferHandle buffer; r::ResourceState state = r::ResourceState::Common; };
struct TrackedTexture { r::TextureHandle texture; r::ResourceState state = r::ResourceState::Common; std::uint32_t index = 0; };
// a camera's shore field (manual 37, "Shore surf"): heights kept across frames, the flood's seeds, the field, two of each
struct Shore {
    TrackedTexture heights[2], seeds[2], field[2], filled, smooth;  // the heights with the unseen cells guessed, the smoothing's own
    std::uint32_t size = 0, used = 0, planned = 0xFFFFFFFFu, next = 0, last = 1;
    float cell = 0;
    std::int64_t corner[2][2] = {};  // per pair: the grid's corner in cells of the world's grid of `cell`
    bool held[2] = {false, false};    // the pair holds a frame's heights and field
    std::uint64_t body = 0;
    float level = 0;
    bool dry = false;                 // a volume the ocean stays out of reaches into the grid
    // how much of the swell reaches each cell, per pair: made when the window or the map moves; unused where the window lies open
    struct Exposure {
        TrackedTexture cells;
        std::shared_ptr<const SurfExposure> map;
        std::int64_t corner[2] = {};
        ExposureWindow kept;
        bool used = false, made = false;
    } exposure[2];
    rn::ShoreSurfFrame surf;
    ShoreParams retained{};
    std::uint32_t flooded = 0;
    rg::TextureId fill_id, seed_id, smooth_id;
};

// The cascades' fragment form (ocean_modes.slang): where compute writes no RGBA16F texture, the large cascades' mip 0 is the CPU
// sampler's modes summed per texel, the smallest cascade stays zero and each mip is a box pass from the one above.
struct ModeSum {
    Shader vs, sum, box_vs, box2;
    r::PipelineHandle sum_pipeline, box_pipeline;
};
struct ModeSumPush { std::uint32_t scale = 1, first = 0, count = 0, pad = 0; float choppiness = 0, pad1 = 0, pad2 = 0, pad3 = 0; };

// the device's cascade form: compute where it writes RGBA16F textures within limits, else the fragment form where it renders to them
bool cascades_by_fragments(r::Device& dev) { return dev.supports_format(r::Format::RGBA16Float, r::TextureUsage::Sampled | r::TextureUsage::RenderTarget); }

bool build_mode_sum(r::Device& dev, ModeSum& m, std::string& error) {
    if (!compile(dev, "vsModeSum", shaders::Stage::Vertex, m.vs, error, "ocean_modes.slang") || !compile(dev, "fsModeSum", shaders::Stage::Fragment, m.sum, error, "ocean_modes.slang") ||
        !compile(dev, "vsBox", shaders::Stage::Vertex, m.box_vs, error, "box_mips.slang") || !compile(dev, "fsBox2", shaders::Stage::Fragment, m.box2, error, "box_mips.slang"))
        return false;
    r::GraphicsPipelineDesc pd;
    pd.vertex = m.vs.object.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_count = 2;
    pd.color_formats[0] = pd.color_formats[1] = r::Format::RGBA16Float;
    pd.samples = 1;
    pd.fragment = m.sum.object.get();
    pd.name = "water-mode-sum";
    m.sum_pipeline = dev.create_graphics_pipeline(pd);
    pd.vertex = m.box_vs.object.get();
    pd.fragment = m.box2.object.get();
    pd.name = "water-cascade-mips";
    m.box_pipeline = dev.create_graphics_pipeline(pd);
    if (!m.sum_pipeline.valid() || !m.box_pipeline.valid()) { error = "the ocean's fragment form pipelines did not build"; return false; }
    return true;
}
void destroy_mode_sum(r::Device& dev, ModeSum& m) {
    for (r::PipelineHandle* h : {&m.sum_pipeline, &m.box_pipeline}) if (h->valid()) { dev.destroy(*h); *h = {}; }
}

// Cascade c's modes of the sampler at one moment, two records a mode as fsModeSum reads them; `first` and `count` locate them.
void append_mode_records(const Sampler& sampler, const std::vector<double>& phase, std::uint32_t cascade, std::vector<std::uint32_t>& out, std::uint32_t& first, std::uint32_t& count) {
    first = static_cast<std::uint32_t>(out.size() / 8);
    count = 0;
    const std::span<const Sampler::Mode> modes = sampler.modes();
    for (std::size_t i = 0; i < modes.size(); ++i) {
        const Sampler::Mode& md = modes[i];
        if (md.cascade != cascade) continue;
        const float f[6] = {static_cast<float>(phase[i * 4]), static_cast<float>(phase[i * 4 + 1]), static_cast<float>(md.kx), static_cast<float>(md.kz), static_cast<float>(md.ux), static_cast<float>(md.uz)};
        std::uint32_t w[6];
        std::memcpy(w, f, sizeof f);
        const std::uint32_t mn = (static_cast<std::uint32_t>(md.m) & 0xFFFFu) | (static_cast<std::uint32_t>(md.n) << 16);
        const std::uint32_t rec[8] = {mn, w[0], w[1], 0, w[2], w[3], w[4], w[5]};
        out.insert(out.end(), rec, rec + 8);
        ++count;
    }
}

// in a render pass on a cascade's mip 0 (`n` texels a side): its modes summed per texel
void draw_mode_sum(r::CommandList& cl, const ModeSum& m, r::BufferHandle modes, std::uint32_t n, const ModeSumPush& push) {
    cl.set_viewport(r::Viewport{0, 0, static_cast<float>(n), static_cast<float>(n), 0, 1});
    cl.set_scissor(r::Rect{0, 0, n, n});
    cl.set_pipeline(m.sum_pipeline);
    cl.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
    cl.set_parameter_buffer(r::BindingKind::StorageBuffer, m.sum.slot("gModes"), modes, 0);
    cl.draw(3, 1, 0, 0);
}

// in a render pass on mip `level` of a cascade's two textures (`size` texels a side): each the box average of the level above
void draw_cascade_mip(r::CommandList& cl, const ModeSum& m, r::TextureHandle displacement, r::TextureHandle derivatives, std::uint32_t level, std::uint32_t size) {
    cl.set_viewport(r::Viewport{0, 0, static_cast<float>(size), static_cast<float>(size), 0, 1});
    cl.set_scissor(r::Rect{0, 0, size, size});
    cl.set_pipeline(m.box_pipeline);
    cl.set_parameter_texture(r::BindingKind::Texture, m.box2.slot("gBoxIn0"), displacement, r::TextureRange{level - 1, 1});
    cl.set_parameter_texture(r::BindingKind::Texture, m.box2.slot("gBoxIn1"), derivatives, r::TextureRange{level - 1, 1});
    cl.draw(3, 1, 0, 0);
}

std::uint32_t align_up(std::uint32_t v, std::uint32_t a) { return (v + a - 1u) / a * a; }
float half_to_float(std::uint16_t h) {
    const std::uint32_t sign = (h >> 15) & 1u, exponent = (h >> 10) & 31u, mantissa = h & 1023u;
    const float v = exponent == 0 ? std::ldexp(static_cast<float>(mantissa), -24) : exponent == 31 ? (mantissa != 0 ? std::nanf("") : HUGE_VALF) : std::ldexp(static_cast<float>(mantissa | 1024u), static_cast<int>(exponent) - 25);
    return sign != 0 ? -v : v;
}
static_assert(static_cast<int>(OceanTier::Medium) == static_cast<int>(rn::WaterWeatherTier::Medium) && static_cast<int>(weather::WaterWeatherTier::High) == static_cast<int>(rn::WaterWeatherTier::High), "the tiers share their values");

// the ocean grid: a centre vertex and rings whose spacing grows geometrically from `spacing` to the render distance
using GridGeometry = detail::LakeMesh;
GridGeometry ocean_grid(const OceanGridShape& t) {
    GridGeometry g;
    auto vertex = [](float x, float z) {
        rn::GpuVertex v{};
        v.px = x; v.pz = z; v.ny = 1; v.tx = 1; v.tw = 1; v.u0 = x; v.v0 = z; v.u1 = 1; v.color = 0xFFFFFFFFu;
        return v;
    };
    g.vertices.push_back(vertex(0, 0));
    for (std::uint32_t ring = 1; ring <= t.rings; ++ring) {
        const double rad = ocean_grid_ring_radius(t, ring);
        for (std::uint32_t s = 0; s < t.segments; ++s) {
            const double a = 2.0 * 3.14159265358979 * s / t.segments;
            g.vertices.push_back(vertex(static_cast<float>(rad * std::cos(a)), static_cast<float>(rad * std::sin(a))));
        }
    }
    const std::uint32_t seg = t.segments;
    for (std::uint32_t s = 0; s < seg; ++s) { g.indices.push_back(0); g.indices.push_back(1 + (s + 1) % seg); g.indices.push_back(1 + s); }
    for (std::uint32_t ring = 1; ring < t.rings; ++ring) {
        const std::uint32_t a = 1 + (ring - 1) * seg, b = 1 + ring * seg;
        for (std::uint32_t s = 0; s < seg; ++s) {
            const std::uint32_t s1 = (s + 1) % seg;
            g.indices.insert(g.indices.end(), {a + s, a + s1, b + s, a + s1, b + s1, b + s});
        }
    }
    return g;
}

constexpr float kRippleLevel = 1.0f;  // a body whose surface lies further above or below a side does not meet it
// A point 0.5 m outside one of a lake's sides (-x, +x, -z, +z of its box) and its place along that side from its least end, 0 to 1
struct RippleProbe { schema::Vec3 at; float along = 0; std::uint32_t side = 0; };
// Per side the stretch another body with other ripples meets, first to last finding probe widened by half the spacing, packed (0 none; manual 37, "A body's own ripples")
float pack_stretch(float lo, float hi, float spacing) {
    const float from = std::clamp(lo - spacing / 2, 0.0f, 1.0f), to = std::clamp(hi + spacing / 2, 0.0f, 1.0f);
    const float q_from = std::floor(from * 4095.0f), q_to = std::max(std::ceil(to * 4095.0f), q_from + 1.0f);
    return q_from * 4096.0f + std::min(q_to, 4095.0f);
}
schema::Vec4 ripple_stretches(ecs::World& world, ecs::Entity self, const Water& w, std::vector<detail::WaterRow> beside, std::span<const RippleProbe> probes, const float (&spacing)[4]) {
    float first[4] = {2, 2, 2, 2}, last[4] = {-1, -1, -1, -1}, packed[4] = {0, 0, 0, 0};
    std::erase_if(beside, [self](const detail::WaterRow& r) { return r.entity == self; });  // a lake's probes lie outside its box
    for (const RippleProbe& p : probes) {
        SurfaceSample at;
        if (!detail::sample_rows(world, beside, p.at, kRippleLevel, at)) continue;
        const Water* o = world.get_read<Water>(at.surface);
        if (o != nullptr && detail::drawn_ripple_scale(o->ripple_scale) == detail::drawn_ripple_scale(w.ripple_scale) && detail::drawn_ripple_strength(o->ripple_strength) == detail::drawn_ripple_strength(w.ripple_strength)) continue;
        first[p.side] = std::min(first[p.side], p.along);
        last[p.side] = std::max(last[p.side], p.along);
    }
    for (std::uint32_t s = 0; s < 4; ++s)
        if (last[s] >= 0) packed[s] = pack_stretch(first[s], last[s], spacing[s]);
    return {packed[0], packed[1], packed[2], packed[3]};
}
// A lake's probes: along each side of its box from end to end, corners included, 0.5 m outside it and at most 2 m apart in the world, at
// most kRippleSidePoints a side (2 km at 2 m; a longer side spreads them)
constexpr std::uint32_t kRippleSidePoints = 1025;
std::vector<RippleProbe> lake_probes(const scene::Transform& t, const Water& w, float (&spacing)[4]) {
    std::vector<RippleProbe> out;
    const scene::Mat4 m = scene::Mat4::trs(t.position, t.rotation, t.scale);
    const float hx = std::fabs(w.size.x) / 2, hz = std::fabs(w.size.z) / 2, top = w.size.y / 2;
    const auto half_metre = [](float scale) { const float s = std::fabs(scale); return s > 1e-6f ? 0.5f / s : 0.5f; };
    const float ox = half_metre(t.scale.x), oz = half_metre(t.scale.z);
    for (std::uint32_t s = 0; s < 4; ++s) {
        const auto at_f = [&](float f) -> schema::Vec3 {
            const float lx = s < 2 ? (s == 0 ? -hx - ox : hx + ox) : f * hx, lz = s < 2 ? f * hz : (s == 2 ? -hz - oz : hz + oz);
            return m.transform_point({lx, top, lz});
        };
        const schema::Vec3 a = at_f(-1.0f), b = at_f(1.0f);
        const double dx = static_cast<double>(b.x) - static_cast<double>(a.x), dy = static_cast<double>(b.y) - static_cast<double>(a.y), dz = static_cast<double>(b.z) - static_cast<double>(a.z);
        const double length = std::sqrt(dx * dx + dy * dy + dz * dz);
        const double want = std::ceil(length / 2.0) + 1.0;
        const std::uint32_t points = want < kRippleSidePoints ? static_cast<std::uint32_t>(want) : kRippleSidePoints;
        spacing[s] = points < 2 ? 1.0f : 1.0f / static_cast<float>(points - 1);
        for (std::uint32_t k = 0; k < points; ++k) {
            const float along = points < 2 ? 0.5f : static_cast<float>(k) / static_cast<float>(points - 1);
            out.push_back({at_f(2.0f * along - 1.0f), along, s});
        }
    }
    return out;
}
// A lake drawn this frame as a river's banks find it: the bounds of its top face, its box's half size (y to the top) and the turn into it
struct LakeHere {
    std::uint64_t id = 0, place = 0;
    schema::Vec3 at{}, half{}, lo{}, hi{};
    scene::Mat4 into;
    rn::WaterSurfaceProperties look;
    std::shared_ptr<const LakeShape> outline{};
};
constexpr float kBankReach = 0.5f;  // metres outside a bank or an end a lake is looked for
constexpr float kBankLevel = 1.0f;  // a lake whose surface lies further above or below a bank does not meet it
constexpr float kBankFar = 1000;    // how many bands away a met bank is at most
constexpr float kBankNone = 1e6f;   // metres to a bank that meets no lake
bool covers(const LakeHere& l, const schema::Vec3& p) {
    const schema::Vec3 d = l.into.transform_point({p.x - l.at.x, p.y - l.at.y, p.z - l.at.z});
    if (l.outline) return std::fabs(d.y - l.half.y) <= kBankLevel &&
        l.outline->covers(double(d.x) / double(l.outline->scale.x), double(d.z) / double(l.outline->scale.y));
    return std::fabs(d.x) <= l.half.x && std::fabs(d.z) <= l.half.z && std::fabs(d.y - l.half.y) <= kBankLevel;
}
bool beside(const LakeHere& l, const schema::Vec3& lo, const schema::Vec3& hi) {
    constexpr float r = 1.0f;
    return l.lo.x <= hi.x + r && l.hi.x >= lo.x - r && l.lo.y <= hi.y + r && l.hi.y >= lo.y - r && l.lo.z <= hi.z + r && l.hi.z >= lo.z - r;
}
float apart(const schema::Vec3& a, const schema::Vec3& b) { return std::sqrt((b.x - a.x) * (b.x - a.x) + (b.y - a.y) * (b.y - a.y) + (b.z - a.z) * (b.z - a.z)); }
schema::Vec3 between(const schema::Vec3& a, const schema::Vec3& b, float f) { return {a.x + (b.x - a.x) * f, a.y + (b.y - a.y) * f, a.z + (b.z - a.z) * f}; }

// Where a river's banks and ends meet the lakes (manual 37, "Where a river meets a lake"): each point's distance to the left and to the
// right met bank into its second UV (minus and plus), in bands of `edge` or a quarter of the ring; the lake most probes find, 0 none
std::uint64_t meet_banks(std::span<const LakeHere* const> lakes, const std::uint32_t stride, float edge, GridGeometry& g) {
    const std::uint32_t rings = stride > 0 ? static_cast<std::uint32_t>(g.vertices.size() / stride) : 0;
    if (lakes.empty() || !(edge > 0) || stride < 2 || rings < 2) return 0;
    const auto at = [&g](std::size_t i) { return schema::Vec3{g.vertices[i].px, g.vertices[i].py, g.vertices[i].pz}; };
    std::vector<std::uint32_t> found(lakes.size(), 0);
    const auto probe = [&](const schema::Vec3& p) {
        bool any = false;
        for (std::size_t k = 0; k < lakes.size(); ++k)
            if (covers(*lakes[k], p)) { ++found[k]; any = true; }
        return any;
    };
    // a ring's outer points, the level way from the left to the right one, its width and its metres to a met part of each bank and to a met end
    struct Ring { schema::Vec3 bank[2], out; float width = 0, to[2] = {kBankNone, kBankNone}, to_end = kBankNone; };
    std::vector<Ring> ring(rings);
    for (std::uint32_t r = 0; r < rings; ++r) {
        std::size_t a = std::size_t{r} * stride, b = a;
        for (std::size_t i = a; i < (std::size_t{r} + 1) * stride; ++i) {
            if (g.vertices[i].u0 < g.vertices[a].u0) a = i;
            if (g.vertices[i].u0 > g.vertices[b].u0) b = i;
        }
        Ring& c = ring[r];
        c.bank[0] = at(a);
        c.bank[1] = at(b);
        c.width = apart(c.bank[0], c.bank[1]);
        const float dx = c.bank[1].x - c.bank[0].x, dz = c.bank[1].z - c.bank[0].z, l = std::sqrt(dx * dx + dz * dz);
        if (l > 0) c.out = {dx / l, 0, dz / l};
    }
    bool any = false;
    for (std::uint32_t r = 0; r + 1 < rings; ++r) {
        for (std::uint32_t s = 0; s < 2; ++s) {
            const float reach = s == 0 ? -kBankReach : kBankReach;
            const std::uint32_t steps = std::max(1u, core::saturate_cast<std::uint32_t>(std::ceil(apart(ring[r].bank[s], ring[r + 1].bank[s]) / 2.0f)));
            for (std::uint32_t k = 0; k <= steps; ++k) {
                const float f = static_cast<float>(k) / static_cast<float>(steps);
                const schema::Vec3 p = between(ring[r].bank[s], ring[r + 1].bank[s], f), out = between(ring[r].out, ring[r + 1].out, f);
                if (!probe({p.x + out.x * reach, p.y, p.z + out.z * reach})) continue;
                any = true;
                if (k < steps) ring[r].to[s] = 0;
                if (k > 0) ring[r + 1].to[s] = 0;
            }
        }
    }
    // a closed course has no ends
    const bool closed = apart(ring.front().bank[0], ring.back().bank[0]) < 0.01f && apart(ring.front().bank[1], ring.back().bank[1]) < 0.01f;
    for (std::uint32_t s = 0; s < 2 && !closed; ++s) {
        Ring& c = s == 0 ? ring.front() : ring.back();
        const rn::GpuVertex& v = g.vertices[s == 0 ? std::size_t{0} : std::size_t{rings - 1} * stride];
        const float l = std::sqrt(v.tx * v.tx + v.tz * v.tz), reach = l > 0 ? (s == 0 ? -kBankReach : kBankReach) / l : 0.0f;
        const std::uint32_t steps = std::max(1u, core::saturate_cast<std::uint32_t>(std::ceil(c.width / 2.0f)));
        // between the corners: a lake along a bank does not meet the end
        for (std::uint32_t k = 0; k < steps; ++k) {
            const schema::Vec3 p = between(c.bank[0], c.bank[1], (static_cast<float>(k) + 0.5f) / static_cast<float>(steps));
            if (probe({p.x + v.tx * reach, p.y, p.z + v.tz * reach})) c.to_end = 0;
        }
        any = any || c.to_end == 0;
    }
    if (!any) return 0;
    const auto nearer = [](Ring& c, const Ring& from) {
        const float left = apart(from.bank[0], c.bank[0]), right = apart(from.bank[1], c.bank[1]);
        c.to[0] = std::min(c.to[0], from.to[0] + left);
        c.to[1] = std::min(c.to[1], from.to[1] + right);
        c.to_end = std::min(c.to_end, from.to_end + (left + right) / 2);
    };
    for (std::uint32_t r = 1; r < rings; ++r) nearer(ring[r], ring[r - 1]);
    for (std::uint32_t r = rings - 1; r-- > 0;) nearer(ring[r], ring[r + 1]);
    for (std::uint32_t r = 0; r < rings; ++r) {
        const Ring& c = ring[r];
        const float band = std::min(edge, c.width / 4);
        for (std::size_t i = std::size_t{r} * stride; i < (std::size_t{r} + 1) * stride; ++i) {
            if (g.vertices[i].v1 < 0) continue;
            float d[2];
            for (std::uint32_t s = 0; s < 2; ++s) {
                const float across = apart(at(i), c.bank[s]);
                d[s] = std::sqrt(across * across + c.to[s] * c.to[s]);
            }
            d[0] = std::min(d[0], c.to_end);
            g.vertices[i].u1 = band > 0 ? -std::min(d[0] / band, kBankFar) : -kBankFar;
            g.vertices[i].v1 = band > 0 ? std::min(d[1] / band, kBankFar) : kBankFar;
        }
    }
    return lakes[static_cast<std::size_t>(std::max_element(found.begin(), found.end()) - found.begin())]->id;
}
// A river's look beside a lake: the drift and the cross-fade of the water its banks meet, the lake's flow field where it has none of its
// own, which of its two reads take the field, and whether the lake draws the river's own ripples up to the bank (water_surface.slang)
void meet_lake(const rn::WaterSurfaceProperties& lake, rn::WaterSurfaceProperties& river) {
    const bool own = river.flow_field != 0, theirs = lake.flow_field != 0;
    if (!own && theirs) {
        river.flow_field = lake.flow_field;
        river.flow_rect = lake.flow_rect;
        river.flow_rotation = lake.flow_rotation;
        river.flow_texel = lake.flow_texel;
        river.flow_foam = lake.flow_foam;
        river.flow_streaks = lake.flow_streaks;
    }
    river.flow = {lake.flow.x * lake.flow_speed, lake.flow.y * lake.flow_speed};
    river.flow_cycle = lake.flow_cycle;
    river.lake_drift = lake.flow_drift;
    river.lake_drift_state = lake.flow_drift_active != 0 ? 1 + lake.flow_drift_blend : 0.0f;
    const bool same = detail::drawn_ripple_scale(river.ripple_scale) == detail::drawn_ripple_scale(lake.ripple_scale) &&
                      detail::drawn_ripple_strength(river.normal_strength) == detail::drawn_ripple_strength(lake.normal_strength);
    river.ripple_sides = {!own && theirs ? 1.0f : 0.0f, own && !theirs ? 1.0f : 0.0f, 1.0f, same ? 1.0f : 0.0f};
}

// a lake takes a patch only with the camera at most this many patch radii above or below its top
constexpr float kPatchHeight = 4;
// the most metres the wake's height moves a vertex: the draw's bounds widen by it
constexpr float kWakeHeightBound = 1;

// a lake's surface: the top face of its box in world space, a fixed grid or the surf grid around the camera
GridGeometry lake_surface(const scene::Transform& t, const Water& w, std::uint32_t limit) {
    GridGeometry g;
    const scene::Mat4 m = scene::Mat4::trs(t.position, t.rotation, t.scale);
    const auto divisions = [limit](float size, float scale) {
        if (limit == 0) return std::clamp(core::saturate_cast<std::uint32_t>(std::ceil(std::fabs(static_cast<double>(size)) / 4.0)), 1u, 64u);
        const double span = std::fabs(static_cast<double>(size) * static_cast<double>(scale));
        return 2u * std::clamp(core::saturate_cast<std::uint32_t>(std::ceil(span * 2.0)), 1u, limit / 2);
    };
    const std::uint32_t nx = divisions(w.size.x, t.scale.x), nz = divisions(w.size.z, t.scale.z);
    const detail::LakeFrame f = detail::lake_frame(m);
    g.vertices.reserve(std::size_t{nx + 1} * (nz + 1));
    for (std::uint32_t j = 0; j <= nz; ++j) {
        for (std::uint32_t i = 0; i <= nx; ++i) {
            const float lx = (static_cast<float>(i) / static_cast<float>(nx) - 0.5f) * w.size.x, lz = (static_cast<float>(j) / static_cast<float>(nz) - 0.5f) * w.size.z;
            const schema::Vec3 p = m.transform_point({lx, w.size.y / 2, lz});
            rn::GpuVertex v{};
            v.px = p.x; v.py = p.y; v.pz = p.z;
            v.nx = f.up.x / f.ul; v.ny = f.up.y / f.ul; v.nz = f.up.z / f.ul;
            v.tx = f.ax.x / f.al; v.ty = f.ax.y / f.al; v.tz = f.ax.z / f.al; v.tw = 1;
            if (limit != 0) { v.u1 = -t.scale.x; v.v1 = t.scale.z; }
            v.u0 = lx; v.v0 = lz; v.color = 0xFFFFFFFFu;
            g.vertices.push_back(v);
        }
    }
    g.indices.reserve(std::size_t{nx} * nz * 6);
    for (std::uint32_t j = 0; j < nz; ++j) {
        for (std::uint32_t i = 0; i < nx; ++i) {
            const std::uint32_t a = j * (nx + 1) + i, b = a + nx + 1;
            g.indices.insert(g.indices.end(), {a, b, a + 1, a + 1, b, b + 1});
        }
    }
    return g;
}

// The baked sheet's mesh without the bands a fall of the river has
GridGeometry river_sheet(const detail::FlowView& view, const RiverFalls* falls, const scene::Transform& placed) {
    namespace g = core::geo;
    GridGeometry mesh;
    const auto& bands = view.data->field.sheet;
    float along = 0;
    for (std::size_t k = 1; k < bands.size(); ++k) {
        const auto& a = bands[k - 1];
        const auto& b = bands[k];
        core::Vec3d corners[4];
        if (!detail::sheet_corners(view, falls, placed, k, corners)) continue;
        const auto left = corners[0], right = corners[1], next = corners[2], end = corners[3];
        const auto direction = g::scale(g::sub(g::add(next, end), g::add(left, right)), 0.5);
        const auto length = g::length(direction);
        if (length < 1e-7) continue;
        const auto forward = g::scale(direction, 1 / length);
        const auto across = g::sub(right, left);
        const auto norm = g::cross(across, forward);
        const auto span = g::length(norm);
        if (span < 1e-7) continue;
        const bool flip = b.fall == 0 && norm.y < 0;
        const auto up = g::scale(norm, (flip ? -1.0 : 1.0) / span);
        const auto index = static_cast<std::uint32_t>(mesh.vertices.size());
        const auto add = [&](core::Vec3d p, float u, float v) {
            rn::GpuVertex vertex{};
            vertex.px = static_cast<float>(p.x); vertex.py = static_cast<float>(p.y); vertex.pz = static_cast<float>(p.z);
            vertex.nx = static_cast<float>(up.x); vertex.ny = static_cast<float>(up.y); vertex.nz = static_cast<float>(up.z);
            vertex.tx = static_cast<float>(forward.x); vertex.ty = static_cast<float>(forward.y); vertex.tz = static_cast<float>(forward.z);
            vertex.tw = 1;
            vertex.u0 = u; vertex.v0 = v;
            vertex.v1 = b.fall > 0 ? -1.0f : 0.0f;
            vertex.color = 0xFFFFFFFFu;
            mesh.vertices.push_back(vertex);
        };
        const float u = static_cast<float>(g::length(across) * 0.5), w = static_cast<float>(g::length(g::sub(end, next)) * 0.5);
        const float start = b.fall > 0 ? a.fall : along;
        add(left, -u, start);
        add(right, u, start);
        along += static_cast<float>(length);
        const float finish = b.fall > 0 ? b.fall : along;
        add(next, -w, finish);
        add(end, w, finish);
        if (flip) mesh.indices.insert(mesh.indices.end(), {index, index + 2, index + 1, index + 3, index + 1, index + 2});
        else mesh.indices.insert(mesh.indices.end(), {index, index + 1, index + 2, index + 3, index + 2, index + 1});
    }
    return mesh;
}

// a river's surface: its sweep's ribbon in world space, U and V in metres, the tangent downstream (the material's flow)
GridGeometry river_surface(const scene::Transform& t, const spline::SweepMesh& m, float u_scale, float v_scale) {
    GridGeometry g;
    const scene::Mat4 mat = scene::Mat4::trs(t.position, t.rotation, t.scale);
    const scene::Mat4 rot = scene::Mat4::rotation(t.rotation);
    const auto body = static_cast<std::uint32_t>(m.body_vertices > 0 ? m.body_vertices : m.positions.size());
    for (std::uint32_t i = 0; i < body; ++i) {
        const schema::Vec3 p = mat.transform_point(m.positions[i]), n = rot.transform_point(m.normals[i]), d = rot.transform_point(m.downstream[i]);
        rn::GpuVertex v{};
        v.px = p.x; v.py = p.y; v.pz = p.z;
        v.nx = n.x; v.ny = n.y; v.nz = n.z;
        v.tx = d.x; v.ty = d.y; v.tz = d.z; v.tw = 1;
        v.u0 = m.uvs[i].x * u_scale; v.v0 = m.uvs[i].y * v_scale; v.color = 0xFFFFFFFFu;
        g.vertices.push_back(v);
    }
    // the ribbon only: triangles of the end caps go
    for (std::size_t i = 0; i + 2 < m.indices.size(); i += 3)
        if (m.indices[i] < body && m.indices[i + 1] < body && m.indices[i + 2] < body) g.indices.insert(g.indices.end(), {m.indices[i], m.indices[i + 1], m.indices[i + 2]});
    // the upper side is the front whichever way the profile is written and whatever the transform mirrors
    double up = 0;
    for (const rn::GpuVertex& v : g.vertices) up += static_cast<double>(v.ny);
    if (up < 0) for (rn::GpuVertex& v : g.vertices) { v.nx = -v.nx; v.ny = -v.ny; v.nz = -v.nz; }
    for (std::size_t i = 0; i + 2 < g.indices.size(); i += 3) {
        const rn::GpuVertex &a = g.vertices[g.indices[i]], &b = g.vertices[g.indices[i + 1]], &c = g.vertices[g.indices[i + 2]];
        const float ux = b.px - a.px, uy = b.py - a.py, uz = b.pz - a.pz, vx = c.px - a.px, vy = c.py - a.py, vz = c.pz - a.pz;
        if ((uy * vz - uz * vy) * a.nx + (uz * vx - ux * vz) * a.ny + (ux * vy - uy * vx) * a.nz < 0) std::swap(g.indices[i + 1], g.indices[i + 2]);
    }
    return g;
}

JAGE_FP_STRICT_BEGIN
// The flow field's stream function (manual 37, "Flow fields"): least-squares grad psi = (-vz, vx) by the cosine transform on at most
// kStreamGrid cells a side, read bilinearly at the field's cells; its contours are the streamlines, kept modulo kStreamPeriod.
constexpr std::uint32_t kStreamGrid = 192;
constexpr float kStreamPeriod = 32;
std::vector<float> stream_function(const FlowField& f) {
    const auto d = [](auto x) { return static_cast<double>(x); };
    const std::uint32_t w = std::min(f.width, kStreamGrid), h = std::min(f.height, kStreamGrid);
    const double sx = d(f.max.x) - d(f.min.x), sz = d(f.max.y) - d(f.min.y), hx = sx / w, hz = sz / h;
    const auto cell = [&](std::uint32_t i, std::uint32_t j) -> const FlowCell& { return f.cells[std::size_t{j} * f.width + i]; };
    // the field's velocity at a point of the rectangle, bilinear between cell centres
    const auto velocity = [&](double x, double z, double& vx, double& vz) {
        const double u = std::clamp(x / sx * f.width - 0.5, 0.0, d(f.width) - 1.0), v = std::clamp(z / sz * f.height - 0.5, 0.0, d(f.height) - 1.0);
        const auto i0 = core::saturate_cast<std::uint32_t>(u), j0 = core::saturate_cast<std::uint32_t>(v);
        const std::uint32_t i1 = std::min(i0 + 1, f.width - 1), j1 = std::min(j0 + 1, f.height - 1);
        const double a = u - i0, b = v - j0;
        vx = (1 - b) * ((1 - a) * d(cell(i0, j0).vx) + a * d(cell(i1, j0).vx)) + b * ((1 - a) * d(cell(i0, j1).vx) + a * d(cell(i1, j1).vx));
        vz = (1 - b) * ((1 - a) * d(cell(i0, j0).vz) + a * d(cell(i1, j0).vz)) + b * ((1 - a) * d(cell(i0, j1).vz) + a * d(cell(i1, j1).vz));
    };
    // the divergence of the target gradient (-vz, vx) over each cell's faces; a boundary face carries no equation (Neumann)
    std::vector<double> rhs(std::size_t{w} * h, 0.0);
    for (std::uint32_t j = 0; j < h; ++j) {
        for (std::uint32_t i = 0; i < w; ++i) {
            double vx = 0, vz = 0;
            const double cx = (i + 0.5) * hx, cz = (j + 0.5) * hz;
            const std::size_t at = std::size_t{j} * w + i;
            if (i + 1 < w) { velocity(cx + hx / 2, cz, vx, vz); rhs[at] -= vz / hx; rhs[at + 1] += vz / hx; }
            if (j + 1 < h) { velocity(cx, cz + hz / 2, vx, vz); rhs[at] += vx / hz; rhs[at + w] -= vx / hz; }
        }
    }
    // the Neumann Laplacian is diagonal in DCT-II: transform, divide by its eigenvalues, transform back
    constexpr double kPi = 3.14159265358979323846;
    // the transform of `n` values as a matrix, value i of sum k at [i * n + k], from one period of the cosine; the inverse's sums still
    // take 2 / n
    const auto table = [&](std::uint32_t n, bool inverse) {
        std::vector<double> period(std::size_t{4} * n), c(std::size_t{n} * n);
        for (std::uint32_t m = 0; m < 4 * n; ++m) period[m] = core::detmath::cos(kPi * m / (2.0 * n));
        for (std::uint32_t i = 0; i < n; ++i)
            for (std::uint32_t k = 0; k < n; ++k) c[std::size_t{i} * n + k] = inverse ? period[i * (2 * k + 1) % (4 * n)] * (i == 0 ? 0.5 : 1.0) : period[k * (2 * i + 1) % (4 * n)];
        return c;
    };
    // the grid of the sums over `terms` of a[row * down + term * across] * b[term * w + column]: a row of sums at a time, each in its
    // terms' order, so both axes read and write along the rows
    const auto product = [&](const std::vector<double>& a, std::size_t down, std::size_t across, const std::vector<double>& b, std::uint32_t terms, bool inverse, std::vector<double>& out) {
        const auto rows = [&](std::size_t from, std::size_t to) {
            for (std::size_t row = from; row < to; ++row) {
                double* const sums = out.data() + row * w;
                std::fill(sums, sums + w, 0.0);
                for (std::uint32_t term = 0; term < terms; ++term) {
                    const double by = a[row * down + term * across];
                    const double* const values = b.data() + std::size_t{term} * w;
                    for (std::uint32_t k = 0; k < w; ++k) sums[k] += by * values[k];
                }
                if (inverse) for (std::uint32_t k = 0; k < w; ++k) sums[k] = sums[k] * 2.0 / terms;
            }
        };
        if (jobs::current_worker() == ~0u) { rows(0, h); return; }
        jobs::Counter done;
        jobs::parallel_for(jobs::ParallelForDesc{"water.render.flow-stream", "water", h, 8, rows, &done, nullptr, false});
        jobs::wait(done);
    };
    std::vector<double> tmp(rhs.size());
    product(rhs, w, 1, table(w, false), w, false, tmp);
    product(table(h, false), 1, h, tmp, h, false, rhs);
    const auto eigenvalues = [&](std::uint32_t n, double step) {
        std::vector<double> e(n);
        for (std::uint32_t k = 0; k < n; ++k) e[k] = (2 - 2 * core::detmath::cos(kPi * k / n)) / (step * step);
        return e;
    };
    const std::vector<double> in_x = eigenvalues(w, hx), in_z = eigenvalues(h, hz);
    for (std::uint32_t l = 0; l < h; ++l)
        for (std::uint32_t k = 0; k < w; ++k) rhs[std::size_t{l} * w + k] = k == 0 && l == 0 ? 0.0 : -rhs[std::size_t{l} * w + k] / (in_x[k] + in_z[l]);
    product(rhs, w, 1, table(w, true), w, true, tmp);
    product(table(h, true), 1, h, tmp, h, true, rhs);
    // at the field's cells, bilinear on the solved grid, modulo the period
    std::vector<float> out(f.cells.size());
    for (std::uint32_t j = 0; j < f.height; ++j)
        for (std::uint32_t i = 0; i < f.width; ++i) {
            const double u = std::clamp((i + 0.5) / f.width * w - 0.5, 0.0, d(w) - 1.0), v = std::clamp((j + 0.5) / f.height * h - 0.5, 0.0, d(h) - 1.0);
            const auto i0 = core::saturate_cast<std::uint32_t>(u), j0 = core::saturate_cast<std::uint32_t>(v);
            const std::uint32_t i1 = std::min(i0 + 1, w - 1), j1 = std::min(j0 + 1, h - 1);
            const double a = u - i0, b = v - j0;
            const double psi = (1 - b) * ((1 - a) * rhs[std::size_t{j0} * w + i0] + a * rhs[std::size_t{j0} * w + i1]) + b * ((1 - a) * rhs[std::size_t{j1} * w + i0] + a * rhs[std::size_t{j1} * w + i1]);
            out[std::size_t{j} * f.width + i] = static_cast<float>(psi - d(kStreamPeriod) * std::floor(psi / d(kStreamPeriod)));
        }
    return out;
}

}  // namespace

float detail::water_breaks(const FlowCell& c) {
    const float speed = std::sqrt(c.vx * c.vx + c.vz * c.vz), fast = std::clamp((speed - 2.0f) / 2.0f, 0.0f, 1.0f);
    const float t = std::clamp((c.turbulence + 0.3f * fast - 0.15f) / 0.35f, 0.0f, 1.0f);
    const float moving = std::clamp((speed - 0.1f) / 0.4f, 0.0f, 1.0f);  // the dead water behind a bank's corner is turbulent and does not break
    return t * t * (3.0f - 2.0f * t) * (moving * moving * (3.0f - 2.0f * moving));
}

// The share of a baked field's cells that breaks. The bake's lee is as wide as its stone and ends straight: here it is full in the middle,
// soft at its sides and narrows downstream as its turbulence dies away
std::vector<float> detail::breaking_water(const FlowField& f) {
    constexpr float kLeeHalf = 1.5f;  // metres: a wider stretch narrows by this at most
    std::vector<float> all(f.cells.size()), out;
    for (std::size_t c = 0; c < all.size(); ++c) all[c] = water_breaks(f.cells[c]);
    out = all;
    const float cell = std::max(std::min((f.max.x - f.min.x) / static_cast<float>(f.width), (f.max.y - f.min.y) / static_cast<float>(f.height)), 0.01f), reach = 1.5f * kLeeHalf;
    for (std::uint32_t j = 0; j < f.height; ++j)
        for (std::uint32_t i = 0; i < f.width; ++i) {
            const std::size_t c = std::size_t{j} * f.width + i;
            const FlowCell& at = f.cells[c];
            const float speed = std::sqrt(at.vx * at.vx + at.vz * at.vz);
            if (all[c] <= 0.0f || speed <= 0.0f) continue;
            // the way across the current to calm water; dry land is no side
            float side[2] = {reach, reach};
            for (int s = 0; s < 2; ++s) {
                const float nx = (s == 0 ? -at.vz : at.vz) / speed, nz = (s == 0 ? at.vx : -at.vx) / speed;
                for (float r = 0.75f * cell; r < reach; r += 0.5f * cell) {
                    const int x = core::saturate_cast<int>(std::floor(static_cast<float>(i) + 0.5f + nx * r / cell)), z = core::saturate_cast<int>(std::floor(static_cast<float>(j) + 0.5f + nz * r / cell));
                    if (x < 0 || z < 0 || static_cast<std::uint32_t>(x) >= f.width || static_cast<std::uint32_t>(z) >= f.height) break;
                    const std::size_t n = static_cast<std::size_t>(z) * f.width + static_cast<std::size_t>(x);
                    if (f.cells[n].vx == 0.0f && f.cells[n].vz == 0.0f) break;
                    if (f.cells[n].turbulence < 0.4f * at.turbulence) { side[s] = r; break; }
                }
            }
            if (side[0] >= reach && side[1] >= reach) continue;
            const float half = std::min(0.5f * (side[0] + side[1]), kLeeHalf), full = std::clamp((at.turbulence - 0.15f) / 0.6f, 0.0f, 1.0f);
            const float in = std::clamp((std::min(side[0], side[1]) - half * (1.0f - full)) / std::max(0.75f * half, 0.5f * cell), 0.0f, 1.0f);
            out[c] = all[c] * (in * in * (3.0f - 2.0f * in));
        }
    return out;
}

std::vector<std::uint16_t> detail::flow_texels(const FlowField& f) {
    const std::vector<float> stream = stream_function(f);
    const std::vector<float> shear = detail::flow_shear(f), breaks = f.from_banks ? breaking_water(f) : std::vector<float>{};
    // the left half the cells (velocity, turbulence, stream function), the right half their shear and vorticity (1/s), white water and,
    // for a river made from its banks, 1 plus how much its water breaks: behind a stone, down a steep reach, in a fast one
    std::vector<std::uint16_t> texels(f.cells.size() * 8, 0);
    for (std::uint32_t j = 0; j < f.height; ++j)
        for (std::uint32_t i = 0; i < f.width; ++i) {
            const std::size_t c = std::size_t{j} * f.width + i, l = (std::size_t{j} * f.width * 2 + i) * 4, r = l + std::size_t{f.width} * 4;
            texels[l] = assets::half_from_float(f.cells[c].vx);
            texels[l + 1] = assets::half_from_float(f.cells[c].vz);
            texels[l + 2] = assets::half_from_float(f.cells[c].turbulence);
            texels[l + 3] = assets::half_from_float(stream[c]);
            texels[r] = assets::half_from_float(shear[c * 2]);
            texels[r + 1] = assets::half_from_float(shear[c * 2 + 1]);
            if (!f.white_water.empty()) texels[r + 2] = assets::half_from_float(static_cast<float>(f.white_water[c]) / 255.0f);
            if (f.from_banks) texels[r + 3] = assets::half_from_float(1.0f + breaks[c]);
        }
    return texels;
}
JAGE_FP_STRICT_END

namespace {
const schema::Registration g_flow_texels{[] { detail::set_texture_builder(&detail::flow_texels); }};

inline constexpr std::uint32_t kLensMap = 32;
class WaterSource final : public rn::ProceduralSource {
public:
    explicit WaterSource(rn::Renderer& r) : renderer_(r), wake_(r) {}
    [[nodiscard]] bool draws_nothing(ecs::World& world) const override {
        for (const ecs::TypeId t : {ecs::type_id<Ocean>(), ecs::type_id<Water>(), ecs::type_id<WakeEmitter>()})
            if (ecs::Query(world, ecs::QueryDesc{{t}, {}, {}, {}, false}).entity_count() != 0) return false;
        return true;
    }
    void rest() noexcept override { for (auto& [k, f] : fronts_) release_front(f); }
    // the shaders, pipelines and samplers: built by the first frame that has water, so a renderer without water never makes them
    bool ensure_ready() {
        if (tried_) return ready_;
        tried_ = true;
        std::string error;
        r::Device& dev = renderer_.device();
        // the cascades are storage textures (manual 08, "Storage textures"), else render targets summed from the sampler's modes (manual 37)
        std::array<shaders::CompileResult, 4> compute_res;
        bool compile_failed = false;
        modes_ = !ocean_compute_supported(dev, &compute_res, error, compile_failed, true);
        if (compile_failed) {
            core::emit(core::Severity::Error, "water", "the water renderer's shaders did not build: " + error);
            return false;
        }
        if (modes_ && !cascades_by_fragments(dev)) {
            core::emit(core::Severity::Error, "water", "the device neither writes nor renders to an RGBA16Float texture, which the ocean's cascades need");
            return false;
        }
        if (!modes_) {
            evolve_.result = std::move(compute_res[0]);
            fft_.result = std::move(compute_res[1]);
            unpack_.result = std::move(compute_res[2]);
            downsample_.result = std::move(compute_res[3]);
            ready_ = compile_from_result(dev, "csEvolve", shaders::Stage::Compute, evolve_, error) &&
                     compile_from_result(dev, "csFftLines", shaders::Stage::Compute, fft_, error) &&
                     compile_from_result(dev, "csUnpack", shaders::Stage::Compute, unpack_, error) &&
                     compile_from_result(dev, "csDownsample", shaders::Stage::Compute, downsample_, error);
        } else {
            ready_ = build_mode_sum(dev, mode_sum_, error);
        }
        ready_ = ready_ && compile(dev, "vsFrontDepth", shaders::Stage::Vertex, depth_vs_, error) && compile(dev, "fsFrontDepth", shaders::Stage::Fragment, depth_fs_, error);
        if (ready_) {
            r::GraphicsPipelineDesc pd;
            pd.vertex = depth_vs_.object.get();
            pd.fragment = depth_fs_.object.get();
            const r::VertexBufferLayout layouts[1] = {{static_cast<std::uint32_t>(sizeof(rn::GpuVertex)), false}};
            pd.attributes = kMeshAttributes;
            pd.vertex_buffers = layouts;
            pd.raster.cull = r::CullMode::None;
            pd.depth.test = true;
            pd.depth.write = true;
            pd.depth.compare = rn::camera_depth(dev).nearer();
            pd.color_count = 1;
            pd.color_formats[0] = r::Format::R32Float;
            pd.depth_format = r::Format::D32Float;
            pd.samples = 1;
            pd.name = "water-depth-prepass";
            depth_pipeline_ = dev.create_graphics_pipeline(pd);
            ready_ = depth_pipeline_.valid();
            if (!ready_) error = "the water depth pre-pass pipeline did not build";
        }
        if (!ready_) { core::emit(core::Severity::Error, "water", "the water renderer's shaders did not build: " + error); return false; }
        r::SamplerDesc sd;
        sd.max_anisotropy = 8;
        wave_sampler_ = dev.create_sampler(sd);
        r::SamplerDesc pd;
        pd.min = pd.mag = pd.mip = r::Filter::Nearest;
        pd.u = pd.v = pd.w = r::AddressMode::ClampToEdge;
        point_sampler_ = dev.create_sampler(pd);
        flat_sampler_ = dev.create_sampler(r::SamplerDesc{});
        return true;
    }
    ~WaterSource() override {
        dry_build_.reset();
        sided_build_.reset();
        build_.reset();
        r::Device& dev = renderer_.device();
        release_tables();
        for (Grid& g : grids_) release(g.mesh, g.vb, g.ib);
        for (auto& [k, b] : bodies_) { release(b.mesh, b.vb, b.ib); if (b.map.texture.texture.valid()) dev.destroy(b.map.texture.texture); }
        for (PatchMesh& p : patches_) release(p.mesh, p.vb, p.ib);
        for (auto& [k, f] : fronts_) release_front(f);
        for (auto& [k, sh] : shores_) release_shore(sh);
        for (auto& [k, m] : materials_) (void)renderer_.destroy_material(m.id);
        for (auto& [k, f] : falls_) release_falls(f);
        for (auto& [k, l] : fall_looks_) (void)renderer_.materials().remove(l.key);
        for (const FallLook& l : falls_ahead_) if (!l.key.empty()) (void)renderer_.materials().remove(l.key);
        release(fall_box_.mesh, fall_box_.vb, fall_box_.ib);
        for (auto& g : fall_pieces_) release(g.mesh, g.vb, g.ib);
        for (auto& [k, f] : flows_) if (f.texture.texture.valid()) dev.destroy(f.texture.texture);
        for (const auto& [t, frame] : retired_flows_) dev.destroy(t);
        for (Shader* s : {&evolve_, &fft_, &unpack_, &downsample_}) if (s->pipeline.valid()) dev.destroy(s->pipeline);
        destroy_mode_sum(dev, mode_sum_);
        if (depth_pipeline_.valid()) dev.destroy(depth_pipeline_);
        if (lens_pipeline_.valid()) dev.destroy(lens_pipeline_);
        if (depth_normal_pipeline_.valid()) dev.destroy(depth_normal_pipeline_);
        if (depth_normal_low_pipeline_.valid()) dev.destroy(depth_normal_low_pipeline_);
        for (const FrontForms* f : {&dry_forms_, &sided_forms_}) for (const r::PipelineHandle p : f->pipelines) if (p.valid()) dev.destroy(p);
        release(cover_.mesh, cover_.vb, cover_.ib);
        for (KeptBuffer* b : {&dry_index_, &dry_fields_}) if (b->buffer.valid()) dev.destroy(b->buffer);
        for (const auto& [b, frame] : retired_dry_) dev.destroy(b);
        if (wave_sampler_.valid()) dev.destroy(wave_sampler_);
        if (point_sampler_.valid()) dev.destroy(point_sampler_);
        if (flat_sampler_.valid()) dev.destroy(flat_sampler_);
    }

    void collect(rn::Renderer& rnd, const rn::ProceduralView& view, std::vector<rn::ProceduralDraw>& out) override;
    void record(rn::Renderer& rnd, const rn::ProceduralView& view, std::vector<rg::ResourceUse>& reads) override;
    void before_transparents(rn::FeatureFrame& frame, std::vector<rg::ResourceUse>& reads) override;
    [[nodiscard]] rg::TextureId water_depth(const rg::Graph& graph) const override {
        return front_ != nullptr && front_graph_ == &graph && front_declaration_ == graph.declaration() ? front_ids_[0] : rg::TextureId{};
    }
    void still_waters(ecs::World& world, std::vector<rn::StillWater>& out) const override;
    [[nodiscard]] std::uint32_t drawn() const noexcept { return drawn_; }
    [[nodiscard]] std::uint32_t falls_seen() const noexcept { return falls_seen_; }
    [[nodiscard]] std::uint32_t fall_draws() const noexcept { return fall_draws_; }
    [[nodiscard]] rn::WaterWeatherTier tier() const noexcept { return tier_; }
    [[nodiscard]] rn::WaterSurfaceDetail surface_detail() const noexcept { return detail_; }
    [[nodiscard]] bool front_low() const noexcept { return front_low_; }
    [[nodiscard]] rn::WaterReflection reflection() const noexcept { return frame_.reflection_mode; }
    [[nodiscard]] std::uint32_t reflection_width() const noexcept { return front_ != nullptr && frame_.reflection != 0 ? (front_->width + front_->span - 1) / front_->span : 0u; }
    [[nodiscard]] std::uint32_t reflection_height() const noexcept { return front_ != nullptr && frame_.reflection != 0 ? (front_->height + front_->span - 1) / front_->span : 0u; }
    [[nodiscard]] std::uint32_t reflection_steps() const noexcept { return frame_.reflection != 0 ? march_.steps : 0u; }
    [[nodiscard]] std::uint32_t reflection_passes() const noexcept { return reflection_passes_; }
    void set_screen_reflection(bool on) noexcept { screen_reflection_ = on; }
    void set_fall_parts(std::uint32_t parts) noexcept { fall_parts_ = parts; }
    bool read_reflection(std::vector<float>& out, std::uint32_t& width, std::uint32_t& height);
    bool read_shore_field(std::uint64_t camera, bool ground, rn::ShoreSurfFrame::Field& area, std::vector<float>& rgba);
    [[nodiscard]] std::uint32_t large_size() const noexcept { return large_; }
    [[nodiscard]] std::uint32_t small_size() const noexcept { return small_; }
    void table_bytes(std::uint64_t& gpu, std::uint64_t& cpu) const noexcept {
        gpu = cpu = 0;
        for (const Tables& t : seas_[0].sets) {
            const std::uint64_t n2 = std::uint64_t{t.n} * t.n;
            std::uint64_t chain = 0;
            for (std::uint32_t l = 0; l < t.levels; ++l) chain += std::uint64_t{std::max(1u, t.n >> l)} * std::max(1u, t.n >> l) * 8;
            // FFT a and b, foam, the turned spectrum with its mask; displacement and derivatives per cascade
            gpu += n2 * t.count * (modes_ ? 20 : 32 + 32 + 4 + 20) + chain * 2 * t.count;
            if (t.source) cpu += t.source->spectra.size() * sizeof(float) + t.source->omega.size() * sizeof(double) + t.source->mask.size() * sizeof(float);
        }
    }
    [[nodiscard]] bool pipelines() const noexcept { return build_.done() && ready_; }
    [[nodiscard]] std::uint32_t zone_seas() const noexcept { return zone_seas_; }
    [[nodiscard]] std::uint32_t zone_sea_zones() const noexcept { return zone_seas_ > 0 ? frame_.zone_count : 0u; }
    [[nodiscard]] std::uint32_t zone_sea_builds() const noexcept { return zone_sea_builds_; }
    [[nodiscard]] std::uint32_t zone_sea_jobs() const noexcept { return zone_sea_jobs_; }
    [[nodiscard]] std::uint32_t sea_stairs() const noexcept { return sea_stairs_; }
    [[nodiscard]] std::uint32_t sea_stairs_ahead() const noexcept { return sea_stairs_ahead_; }
    [[nodiscard]] std::uint32_t epoch_uploads() const noexcept { return epoch_uploads_; }
    [[nodiscard]] std::uint32_t epoch_uploads_ahead() const noexcept { return epoch_uploads_ahead_; }
    [[nodiscard]] std::uint32_t flow_fields() const noexcept { return flow_fields_; }
    [[nodiscard]] std::uint32_t wake_patches() const noexcept { return wake_patches_; }
    [[nodiscard]] std::uint32_t wake_patch_builds() const noexcept { return wake_patch_builds_; }
    [[nodiscard]] std::uint32_t wake_patch_vertices() const noexcept { return wake_patch_vertices_; }
    [[nodiscard]] std::uint32_t flow_uploads() const noexcept { return flow_uploads_; }
    [[nodiscard]] std::uint64_t ripple_probes() const noexcept { return ripple_probes_; }
    [[nodiscard]] std::uint32_t ripple_maps() const noexcept { return ripple_maps_; }
    [[nodiscard]] bool surface_timed() const noexcept { return frame_.surface_time_set; }
    bool read_front_normal(std::vector<float>& out, std::uint32_t& width, std::uint32_t& height);
    bool read(std::vector<std::vector<std::uint16_t>>& out, std::vector<std::uint32_t>& sizes, std::uint32_t sea);
    bool read_buffer(OceanBuffer which, std::uint32_t set, std::uint32_t sea, std::vector<float>& out);
    bool read_front(std::vector<float>& out, std::uint32_t& width, std::uint32_t& height);
    void set_fft_stages(std::uint32_t stages) noexcept { fft_stages_ = stages; evolved_frame_ = 0xFFFFFFFFu; }
    [[nodiscard]] detail::WakeField& wake() noexcept { return wake_; }
    bool ensure_reflection_pipelines();
    bool ensure_reflection();
    // the device reads a global texture from every draw and renders the field's formats: GL's texture slots do not (manual 37, "Shore surf")
    // the views inside the water and the caustics read global textures, which a device with texture slots does not outside their pass
    [[nodiscard]] bool inside_capable() const noexcept { return renderer_.device().capabilities().binding != r::BindingModel::TextureSlots; }
    [[nodiscard]] bool shore_capable() const noexcept {
        r::Device& dev = renderer_.device();
        return dev.capabilities().binding != r::BindingModel::TextureSlots && dev.supports_format(r::Format::RG16Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled) &&
               dev.supports_format(r::Format::RG32Float, r::TextureUsage::RenderTarget | r::TextureUsage::Sampled);
    }
    bool ensure_shore();
    bool shore_drawable();
    bool ensure_dry();
    bool ensure_sided();
    // the volumes the last camera's water stayed out of, their buffers' bytes, their uploads since attaching
    [[nodiscard]] rn::WaterLens lens() const noexcept { return lens_.at; }
    [[nodiscard]] float lens_height() const noexcept { return lens_.height; }
    void under_stats(RenderStats& s) const noexcept {
        s.early_frames = early_frames_;
        s.views_made = views_made_;
        s.under_draws = under_draws_;
        s.lens_passes = lens_passes_;
        s.lens_bytes = front_ != nullptr && front_->lens.texture.valid() ? kLensMap * kLensMap * 8 : 0;
    }
    [[nodiscard]] std::uint32_t dry_volumes() const noexcept { return dry_drawn_ && frame_.dry.at[0] != 0 ? static_cast<std::uint32_t>(dry_->volumes.size()) : 0u; }
    [[nodiscard]] std::uint64_t dry_bytes() const noexcept { return dry_drawn_ ? dry_bytes_ : 0u; }
    [[nodiscard]] std::uint32_t dry_uploads() const noexcept { return dry_uploads_; }
    [[nodiscard]] std::uint32_t shore_passes() const noexcept { return shore_passes_; }
    bool ensure_wake() { return wake_.ensure_ready(); }
    // off the frame the first build runs on the lazy pipelines' worker: the waves come with a later frame
    bool built() {
        r::Device& dev = renderer_.device();
        const auto make = [this] { if (ensure_ready()) { (void)ensure_reflection_pipelines(); (void)wake_.ensure_ready(); } };
        if (build_.done() || !renderer_.whole_frames() || core::on_frame_thread()) return build_.ready(dev, make) && ready_;
        // a picture that is read back has the waves and the water's depth at once
        const core::LoadWait waits("the water's programs");
        const r::InlineLazyPipelines here(dev);
        build_.finish();
        return build_.ready(dev, make) && ready_;
    }
    // a census runs the ensure_ functions on its own thread: a build under way ends first
    void finish_builds() { for (r::OffFrameBuild* b : {&build_, &dry_build_, &sided_build_}) b->finish(); }

private:
    struct Grid { std::uint32_t mesh = 0, indices = 0; r::BufferHandle vb, ib; r::IndexType index_type = r::IndexType::UInt32; float radius = 0, spacing = 1; };
    // the stretches of a lake's sides another body's ripples meet, with the keys of all the waters and of those near it that they were asked at
    struct KeptSides { std::uint64_t waters = 0, beside = 0; bool asked = false; schema::Vec4 met{}; };
    struct RiverMap { TrackedTexture texture; schema::Vec2 range{0, 0}; std::uint64_t beside = 0, shape = 0; float edge = 0; };
    struct Body { std::uint32_t mesh = 0, indices = 0; r::BufferHandle vb, ib; r::IndexType index_type = r::IndexType::UInt32; std::uint64_t key = 0; schema::Vec3 lo{}, hi{}; std::uint32_t used = 0; std::uint64_t lake = 0; KeptSides ripples; RiverMap map; detail::BankList banks; std::uint64_t banks_key = 0; detail::BankHistory marks; std::uint64_t bank_flow = 0; std::weak_ptr<const detail::BodyRows> prepared; };
    struct Material {
        std::uint64_t id = 0, look = 0, live = 0, revision = 0;
        std::uint32_t used = 0;
        std::unique_ptr<rn::WaterSurfaceProperties> shown;
    };
    struct FlowTrack { UniformFlowHistory history; std::uint32_t used = 0; };
    // a river's falls (manual 37, "Waterfalls"): a mesh per sheet with its key; each draw's material in the store under its own key
    struct FallSheet : Grid { std::uint64_t key = 0; schema::Vec3 lo{}, hi{}; std::array<detail::Ledge, 4> ledges{}; };
    struct DrawnFall { std::uint64_t seed = 0; FallSheet sheets[2]; detail::RockScan rock; };
    struct Falls { std::vector<DrawnFall> drawn; std::uint32_t used = 0; };
    struct FallLook { std::string key; std::uint64_t look = 0; std::uint32_t material = 0xFFFFFFFFu, used = 0; };
    std::unordered_map<std::uint64_t, Falls> falls_;
    std::unordered_map<std::uint64_t, FallLook> fall_looks_;
    std::array<FallLook, 2 * rn::kWaterFallParts> falls_ahead_;  // a part's programs hang on it and the detail alone: these name them for every fall
    void falls_out_of_view(std::uint32_t layout);
    Grid fall_box_, fall_pieces_[9];  // three sizes per tier
    // the spray's pictures, made once on a background job
    struct SprayPages { std::vector<assets::Image> lit, shaded; jobs::Counter done; };
    std::shared_ptr<SprayPages> spray_pages_;
    std::uint32_t spray_lit_ = 0, spray_shaded_ = 0;
    [[nodiscard]] bool ensure_spray();
    struct Clock { double seconds = 0; std::uint64_t world = 0; std::uint32_t used = 0; float delta = 0; };
    std::unordered_map<std::uint64_t, Clock> clocks_;  // per camera: the water clock of its last frame
    std::uint32_t fall_draws_ = 0, falls_seen_ = 0;  // of the last camera
    std::uint32_t fall_parts_ = (1u << rn::kWaterFallParts) - 1;
    void draw_falls(const ecs::World& world, std::uint64_t id, const RiverFalls& falls, const rn::WaterSurfaceProperties& look, const schema::Vec3& camera, const rn::ProceduralView& view, std::vector<rn::ProceduralDraw>& out);
    void release_fall(DrawnFall& fall) { for (auto& sheet : fall.sheets) release(sheet.mesh, sheet.vb, sheet.ib); }
    void release_falls(Falls& falls) { for (auto& d : falls.drawn) release_fall(d); falls.drawn.clear(); }
    // a camera's pre-pass targets; at Medium and High the water's normal and the screen-space reflection, `span` pixels a texel
    // `before`: the normals of this camera's frame before, kept while the temporal method follows the bed under the ripples
    struct Front { TrackedTexture color, normal, before, reflection, depth, lens, lens_depth; std::uint32_t width = 0, height = 0, used = 0, span = 0; bool drawn = false, follows = false; };
    struct DepthDraw {
        r::BufferHandle vb, ib;
        r::IndexType index_type = r::IndexType::UInt32;
        std::uint32_t indices = 0, grid = 0, displaced = 0, field = 0;
        float surface[4] = {0, 0, 0, 0}, flow[2] = {0, 0}, roughness = 0, field_rect[4] = {0, 0, 0, 0}, field_texel[2] = {0, 0}, streaks = 0, detail = 0, wake_slope = 1, ripple_scale = 1, ripple_edge = 0, ripple_half[2] = {0, 0};
        schema::Vec4 flow_rotation{};
        float surf[4] = {}, reach = 0;
        BodyRow row{};
        std::uint32_t flags = 0, surf_look = 0;
    };
    void depth_draw(r::BufferHandle vb, r::BufferHandle ib, r::IndexType index_type, std::uint32_t indices, std::uint32_t grid, const rn::WaterSurfaceProperties& look, bool below, const detail::LakePatch* patch = nullptr) {
        DepthDraw d{vb, ib, index_type, indices, grid, 0};
        d.surface[0] = static_cast<float>(static_cast<int>(look.kind)); d.surface[1] = look.flow_speed; d.surface[2] = look.flow_cycle; d.surface[3] = look.normal_strength;
        d.flow[0] = look.flow.x; d.flow[1] = look.flow.y;
        d.roughness = look.roughness;
        d.field = static_cast<std::uint32_t>(look.flow_field);
        d.field_rect[0] = look.flow_rect.x; d.field_rect[1] = look.flow_rect.y; d.field_rect[2] = look.flow_rect.z; d.field_rect[3] = look.flow_rect.w;
        d.field_texel[0] = look.flow_texel.x; d.field_texel[1] = look.flow_texel.y;
        d.flow_rotation = look.flow_rotation;
        d.streaks = look.flow_streaks;
        d.detail = look.detail;
        d.ripple_scale = look.ripple_scale;
        d.ripple_edge = look.ripple_edge;
        d.ripple_half[0] = look.ripple_half.x;
        d.ripple_half[1] = look.ripple_half.y;
        d.row = {{look.ripple_sides.x, look.ripple_sides.y, look.ripple_sides.z, look.ripple_sides.w}, {look.ripple_part.x, look.ripple_part.y}, static_cast<float>(look.ripple_map), 0, {look.flow_drift.x, look.flow_drift.y, look.flow_drift.z, look.flow_drift.w}, static_cast<float>(look.flow_drift_active), look.flow_drift_blend, look.lake_drift_state, 0,
                 {look.lake_drift.x, look.lake_drift.y, look.lake_drift.z, look.lake_drift.w}};
        d.flags = (below ? 16u : 0u) | (look.kind == rn::WaterSurfaceKind::River && look.ripple_sides.x > 0.5f ? 1u : 0u);  // bit 0: a river's own read takes no flow field
        d.wake_slope = look.wake_slope;
        d.surf[0] = look.surf_height; d.surf[1] = look.surf_wavelength; d.surf[2] = look.surf_speed; d.surf[3] = look.surf_band;
        d.reach = look.surf_reach;
        d.surf_look = rn::surf_look_code(look.surf_variation, look.surf_breakup, look.surf_channels, look.surf_drying);
        if (patch != nullptr) {
            const schema::Vec3 origin = renderer_.render_origin();
            const auto row = [](float (&to)[4], const schema::Vec3& v, float w) { to[0] = v.x; to[1] = v.y; to[2] = v.z; to[3] = w; };
            row(d.row.patch_x, patch->x, 0);
            row(d.row.patch_z, patch->z, 0);
            row(d.row.patch_up, patch->up, 0);
            row(d.row.patch_centre, {patch->centre.x - origin.x, patch->centre.y - origin.y, patch->centre.z - origin.z}, patch->radius);
            std::memcpy(d.row.patch_sides, patch->sides, sizeof patch->sides);
            std::memcpy(d.row.patch_uv, patch->uv, sizeof patch->uv);
        }
        depth_draws_.push_back(d);
    }
    // a lake's or river's flow field as an RGBA16F texture (velocity x and z, turbulence, the stream function), uploaded again only for a new generation
    struct FlowTexture { TrackedTexture texture; std::uint64_t generation = 0; std::uint32_t used = 0; };
    [[nodiscard]] std::uint32_t near_tile();
    [[nodiscard]] std::uint32_t foam_texture();
    void flow_look(std::uint64_t key, ecs::World& world, ecs::Entity e, const Water& wa, rn::WaterSurfaceProperties& look, const detail::FlowView* prepared = nullptr);
    void drift_look(std::uint64_t world, std::uint64_t entity, schema::Vec2 velocity, bool fielded, rn::WaterSurfaceProperties& look);
    schema::Vec4 kept_sides(ecs::World& world, ecs::Entity self, detail::Neighbours& waters, KeptSides& kept);
    // the record names the texture until the renderer takes the new look: it goes some frames later
    void retire(RiverMap& m) { if (m.texture.texture.valid()) retired_flows_.push_back({m.texture.texture, renderer_.frame_index()}); m.texture = {}; m.range = {0, 0}; }
    void keep_river_map(ecs::World& world, ecs::Entity self, const detail::Neighbours& waters, float edge, Body& body);
    void release_front(Front& f) {
        r::Device& dev = renderer_.device();
        f.drawn = f.follows = false;
        for (TrackedTexture* t : {&f.color, &f.normal, &f.before, &f.reflection, &f.depth, &f.lens, &f.lens_depth}) { if (t->texture.valid()) dev.destroy(t->texture); *t = {}; }
    }
    void release_shore(Shore& sh) {
        r::Device& dev = renderer_.device();
        for (int k = 0; k < 2; ++k)
            for (TrackedTexture* t : {&sh.heights[k], &sh.seeds[k], &sh.field[k]}) { if (t->texture.valid()) dev.destroy(t->texture); *t = {}; }
        for (TrackedTexture* t : {&sh.filled, &sh.smooth}) { if (t->texture.valid()) dev.destroy(t->texture); *t = {}; }
        for (Shore::Exposure& e : sh.exposure) { if (e.cells.texture.valid()) dev.destroy(e.cells.texture); e = {}; }
        sh.held[0] = sh.held[1] = false;
    }
    struct KeptBuffer {
        r::BufferHandle buffer;
        std::uint64_t generation = 0;
        std::shared_ptr<const std::vector<std::uint8_t>> bank_bytes;
    };
    void upload_dry(const DryVolumes& dry);
    [[nodiscard]] bool dry_in_view(const DryVolumes& dry, const rn::ProceduralView& view, const schema::Vec3& camera, float level) const;
    void plan_shore(ecs::World& world, const rn::ProceduralView& view, const SurfPick* pick, const schema::Vec3& camera);
    [[nodiscard]] bool exposure_drawable();
    void plan_exposure(Shore& sh, std::shared_ptr<const SurfExposure> map);
    void record_shore(rn::FeatureFrame& f, std::vector<rg::ResourceUse>& reads);
    rg::TextureId refresh_shore(const rn::ProceduralView& view, const rn::Mat4& vp);
    bool read_half(const TrackedTexture& t, std::uint32_t width, std::uint32_t height, std::vector<float>& out);
    bool read_texture(const TrackedTexture& t, std::uint32_t width, std::uint32_t height, std::uint32_t texel_bytes, std::vector<std::uint8_t>& out);

    void release(std::uint32_t& mesh, r::BufferHandle& vb, r::BufferHandle& ib) {
        r::Device& dev = renderer_.device();
        if (mesh != 0) { renderer_.meshes().release(mesh); mesh = 0; }
        if (vb.valid()) dev.destroy(vb);
        if (ib.valid()) dev.destroy(ib);
        vb = {}; ib = {};
    }
    // a caller-owned mesh entry with its buffers, reusing the entry
    void upload(const GridGeometry& g, std::uint32_t& mesh, r::BufferHandle& vb, r::BufferHandle& ib, r::IndexType& index_type, std::uint32_t& count, std::string_view key) {
        r::Device& dev = renderer_.device();
        if (vb.valid()) dev.destroy(vb);
        if (ib.valid()) dev.destroy(ib);
        r::BufferDesc d;
        d.size = g.vertices.size() * sizeof(rn::GpuVertex);
        d.usage = r::BufferUsage::Vertex | r::BufferUsage::Storage;
        d.name = "water-vertices";
        vb = dev.create_buffer(d, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(g.vertices.data()), static_cast<std::size_t>(d.size)));
        std::uint32_t hi = 0;
        for (const std::uint32_t idx : g.indices) hi = std::max(hi, idx);
        const bool u16 = g.vertices.size() <= rn::MeshStore::kMaxUInt16Vertices && hi < rn::MeshStore::kMaxUInt16Vertices;
        index_type = u16 ? r::IndexType::UInt16 : r::IndexType::UInt32;
        d.usage = r::BufferUsage::Index;
        d.name = "water-indices";
        if (u16) {
            std::vector<std::uint16_t> idx16(g.indices.size() + g.indices.size() % 2);
            for (std::size_t i = 0; i < g.indices.size(); ++i) idx16[i] = static_cast<std::uint16_t>(g.indices[i]);
            d.size = std::max<std::uint64_t>(idx16.size() * sizeof(std::uint16_t), 16);
            ib = dev.create_buffer(d, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(idx16.data()), idx16.size() * sizeof(std::uint16_t)));
        } else {
            d.size = std::max<std::uint64_t>(g.indices.size() * 4, 16);
            ib = dev.create_buffer(d, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(g.indices.data()), g.indices.size() * 4));
        }
        count = static_cast<std::uint32_t>(g.indices.size());
        mesh = renderer_.meshes().set_procedural(mesh, key, vb, static_cast<std::uint32_t>(g.vertices.size()), ib, count, 0, 0, index_type);
    }
    // cascades that share one table size: the evolve, the transform, the unpack and the mip chains run per set
    struct Tables {
        std::uint32_t first = 0, count = 0, n = 0, levels = 0, stride = 0;
        std::vector<std::uint32_t> offset, pitch;
        Tracked spectrum, fft_a, fft_b, foam;  // offset, pitch and stride: the displacement chain's layout in a read_buffer readback
        // the sea state's spectra, their frequencies and the displacement mask; the GPU's copy is turned to the epoch's seconds
        std::shared_ptr<const SetSpectrum> source;
        double epoch = -1;
        std::shared_ptr<Turn> ahead;  // the upload of another epoch made off the frame
        Tracked staged;               // and its GPU buffer, made by a frame before that epoch's first
        double staged_epoch = -1;
    };
    // a sea's spectra made on the job system while no zone of it reaches into the drawn range
    struct Build {
        SeaState state;
        std::uint64_t key = 0;
        std::vector<SetSpectrum> sets;
        double epoch = -1;                       // the epoch of the frame that started the job
        std::vector<std::vector<float>> turned;  // each set's upload at that epoch
        jobs::Counter done;
    };
    // a sea's table sets and cascade textures: the world's, and the weather zones' (manual 37, "The sea in weather zones")
    struct Sea {
        std::vector<Tables> sets;
        TrackedTexture displacement[kCascades], derivatives[kCascades];
        float slope_variance[kCascades] = {0, 0, 0};  // each cascade's mean squared slope over time (the fine band's lost share, manual 37)
        std::uint64_t key = 0;
        SeaState state;
        bool live = false;                  // evolved this frame
        bool zeroed[kCascades] = {};        // the fragment form: a cascade without sampled modes cleared at every level
        rg::TextureId ids[kCascades * 2];  // the cascade textures in the graph that evolved them
        std::shared_ptr<Build> build;      // its next spectra, when a job makes them (the job holds it too: a dropped one finishes alone)
        [[nodiscard]] const Tables& set_of(std::uint32_t cascade) const { return cascade < sets[0].count ? sets[0] : sets.back(); }
    };
    void release_tables();
    void release_sea(Sea& sea);
    void release_unused();
    void ensure_tables(Sea& sea, std::uint32_t large, std::uint32_t small);
    void make_set(Sea& sea, Tables& t, std::uint32_t first, std::uint32_t count, std::uint32_t n);
    void upload_spectrum(Sea& sea, const SeaState& s);
    void slope_variances(Sea& sea);
    void start_build(Sea& sea, const SeaState& s, std::uint64_t key, double epoch);
    void start_turn(Sea& sea, double epoch);
    void finish_build(Sea& sea);
    void upload_epoch(Tables& t, double epoch);
    void turn_ahead(double next);
    r::BufferHandle spectrum_buffer(const std::vector<float>& data);
    // what was made ahead for a set is void: other spectra, another epoch, or it was taken
    void drop_ahead(Tables& t) {
        if (t.ahead != nullptr) t.ahead->dropped.store(true, std::memory_order_release);
        t.ahead.reset();
        if (t.staged.buffer.valid()) renderer_.device().destroy(t.staged.buffer);
        t.staged = {};
        t.staged_epoch = -1;
    }
    std::uint32_t material(std::uint64_t key, const rn::WaterSurfaceProperties& look);
    // the program variant's part of a look: a wake field this frame (its tracks, or the field the last frame bound) and the tier
    void variant_look(rn::WaterSurfaceProperties& look) const { look.surface_detail = static_cast<std::int32_t>(detail_); }
    // the tier the wake field is shaped by: Low's one level at low surface detail, else the tier's
    [[nodiscard]] rn::WaterWeatherTier wake_tier() const noexcept { return detail_ == rn::WaterSurfaceDetail::Low ? rn::WaterWeatherTier::Low : tier_; }
    // both runtime materials of a body, without and with the wake variant, kept from its first frame: the frame with the first track draws it
    std::uint32_t material_for(std::uint64_t key, rn::WaterSurfaceProperties look) {
        look.wake_field = 0;
        const std::uint32_t still = material(key, look);
        look.wake_field = 1;
        const std::uint32_t waking = material(key ^ (std::uint64_t{0x5741} << 48), look);
        return waking_ ? waking : still;
    }
    // Live changes keep the same material handle so a view can finish drawing the previous record.
    std::uint32_t surface_material(std::uint64_t key, rn::WaterSurfaceProperties& look) {
        auto& shown = materials_[key].shown;
        if (!shown) shown = std::make_unique<rn::WaterSurfaceProperties>(look);
        if (renderer_.threaded_pipelines()) {
            look.wake_field = waking_ ? 1 : 0;
            if (dry_drawn_ && (dry_->inland || look.kind == rn::WaterSurfaceKind::Ocean)) look.dry_volumes = dry_->inland ? 2 : 1;
            const std::uint32_t handle = material(key, look);
            if (renderer_.materials().changing_water(handle)) look = *shown;
            else *shown = look;
            return handle;
        }
        const std::uint32_t open = material_for(key, look);
        *shown = look;
        if (!dry_ || (!dry_->inland && look.kind != rn::WaterSurfaceKind::Ocean)) return open;
        auto dry_look = look;
        dry_look.dry_volumes = dry_->inland ? 2 : 1;
        const std::uint32_t beside = material_for(key ^ (std::uint64_t{0x4452} << 48), dry_look);
        return dry_drawn_ ? beside : open;
    }
    bool waking_ = false, wake_bound_ = false;
    std::unordered_map<std::uint64_t, FlowTexture> flows_;
    std::map<std::pair<std::uint64_t, std::uint64_t>, FlowTrack> flow_tracks_;  // by world and entity
    std::vector<std::pair<r::TextureHandle, std::uint32_t>> retired_flows_;  // replaced flow field textures and river maps, and the frame that replaced them
    std::uint32_t flow_fields_ = 0;   // flow fields bound by the last frame
    std::uint32_t wake_patches_ = 0, wake_patch_vertices_ = 0;  // lakes the last view drew with a patch, their refined vertices
    std::uint32_t wake_patch_builds_ = 0;  // patch meshes made since attaching, one a tier
    // the tiers' patch meshes, which every lake and every view draws, and where this view's draws put them
    struct PatchMesh { std::uint32_t mesh = 0, indices = 0, vertices = 0; r::BufferHandle vb, ib; r::IndexType index_type = r::IndexType::UInt32; std::vector<detail::LakePatchReach> levels; };
    PatchMesh patches_[3];
    std::deque<rn::ProceduralPlace> places_;
    std::uint32_t flow_uploads_ = 0;  // flow field textures uploaded since attaching
    std::uint64_t ripple_probes_ = 0;  // points asked along lakes' sides since attaching
    std::uint32_t ripple_maps_ = 0;  // lakes' distance maps to the rivers inside them made since attaching
    double flow_time_ = 0;            // the seconds lakes' and rivers' flow phases run at this frame
    bool flow_moves_ = true;          // false in a view whose water stands at second 0
    Front& front(std::uint64_t camera, std::uint32_t w, std::uint32_t h, std::uint32_t span, bool follow);
    void record_waves(rn::Renderer& rnd, rg::Graph& g, Sea& sea, std::string_view prefix);
    void record_modes(rn::Renderer& rnd, rg::Graph& g, Sea& sea, std::string_view prefix);

    rn::Renderer& renderer_;
    detail::WakeField wake_;  // the vessels' wakes (manual 37, "Wakes")
    bool tried_ = false, ready_ = false;
    bool modes_ = false;  // the cascades' fragment form (ModeSum)
    ModeSum mode_sum_;
    Shader evolve_, fft_, unpack_, downsample_, depth_vs_, depth_fs_, depth_normal_vs_, depth_normal_fs_, depth_normal_low_fs_;
    r::PipelineHandle depth_pipeline_, depth_normal_pipeline_, depth_normal_low_pipeline_;
    // the pre-pass's three forms (depth alone, with the normal, at low surface detail) beside dry volumes and of a camera in the water
    struct FrontForms { Shader vs, fs[3]; r::PipelineHandle pipelines[3]; bool tried = false, ready = false; };
    bool ensure_forms(FrontForms& forms, std::span<const OceanStage, 4> stages, const std::array<const char*, 3>& names, std::string_view failure);
    FrontForms dry_forms_, sided_forms_;
    r::PipelineHandle lens_pipeline_;
    // the camera's lens and the body of water it is in (manual 37, "Underwater")
    struct Lens { rn::WaterLens at = rn::WaterLens::Air; std::uint64_t body = 0; float height = 0, slope[2] = {0, 0}, half = 0; };
    void ensure_lens_map(Front& f);
    [[nodiscard]] Lens find_lens(ecs::World& world, const OceanBinding& ocean, const rn::ProceduralView& view, const schema::Vec3& camera, weather::RenderClock clock, double seconds, bool waked) const;
    void collect_waves(ecs::World& world, const OceanBinding& ocean, const Ocean* oc, const core::Vec3d& world_cam, const SeaState& state, const SeaState& next, double wave_seconds);
    void draw_underwater(std::uint64_t id, rn::WaterSurfaceProperties look, const rn::ProceduralDraw& surface, const schema::Vec3& camera, const rn::RenderSettings& settings, std::vector<rn::ProceduralDraw>& out);
    bool kept_ = false;  // this frame has asked the pipelines of the views it does not draw
    void keep_underwater(std::uint64_t id, rn::WaterSurfaceProperties look, const rn::ProceduralDraw& surface, const schema::Vec3& camera, const rn::RenderSettings& settings, std::vector<rn::ProceduralDraw>& out);
    [[nodiscard]] std::uint32_t view_material(std::uint64_t id, rn::WaterSurfaceProperties look, rn::WaterView v) {
        look.view = static_cast<std::int32_t>(v);
        const std::uint64_t key = id ^ (std::uint64_t{0x5530} + static_cast<std::uint64_t>(v)) << 48;
        views_made_ += materials_.contains(key) ? 0u : 1u;
        const std::uint32_t mat = material(key, look);
        view_ids_[id][static_cast<std::size_t>(v)] = mat;
        return mat;
    }
    // the views a camera in the water draws can draw: their materials reached the GPU and their pipelines are made
    [[nodiscard]] bool view_ready(std::uint64_t id, rn::WaterView v, const rn::RenderSettings& settings) const {
        const auto it = view_ids_.find(id);
        return it != view_ids_.end() && renderer_.procedural_ready(it->second[static_cast<std::size_t>(v)], settings);
    }
    [[nodiscard]] bool views_ready(const Lens& lens, const rn::RenderSettings& settings) const {
        return view_ready(lens.body, rn::WaterView::Medium, settings) && view_ready(lens.body, rn::WaterView::Below, settings) &&
               (lens.at != rn::WaterLens::AtSurface || view_ready(lens.body, rn::WaterView::Line, settings));
    }
    // a camera in the water sees every body's surface from below; one whose view is not made yet draws as from the air
    enum class Sides : std::uint8_t { Above, Below, Both };
    [[nodiscard]] Sides sides(std::uint64_t id, const rn::RenderSettings& settings) const {
        if (lens_.at == rn::WaterLens::Air || !view_ready(id, rn::WaterView::Below, settings)) return Sides::Above;
        return lens_.at == rn::WaterLens::Under && lens_.body == id ? Sides::Below : Sides::Both;
    }
    // the pre-pass holds the body: under water one that draws as from the air shades every pixel by the depth test alone
    [[nodiscard]] bool told_apart(std::uint64_t id, const rn::RenderSettings& settings) const { return lens_.at == rn::WaterLens::Air || sides(id, settings) != Sides::Above; }
    std::unordered_map<std::uint64_t, std::array<std::uint32_t, 4>> view_ids_;  // a body's materials by view
    std::uint64_t waiting_ = 0;      // the body a camera is in whose views cannot draw yet: it draws as from the air
    bool waits_ = false;
    std::uint32_t views_made_ = 0, early_frames_ = 0, under_draws_ = 0, lens_passes_ = 0;
    Lens lens_;
    Grid cover_;  // the triangle over the picture
    bool dry_warned_ = false;
    std::shared_ptr<const DryVolumes> dry_;  // the frame's world's, null without one
    bool dry_drawn_ = false;                 // this camera sees one
    KeptBuffer dry_index_, dry_fields_;
    std::vector<std::pair<r::BufferHandle, std::uint32_t>> retired_dry_;
    std::uint64_t dry_seen_ = 0;             // the generation last uploaded for a frame alone
    std::uint32_t dry_first_ = 0, dry_gap_ = 0;  // the frame that saw it first, and how many the one before it stayed
    std::uint64_t dry_bytes_ = 0;
    std::uint32_t dry_uploads_ = 0;
    // the screen-space reflection (manual 37, "Reflection per tier"): built by the first frame at Medium or High
    bool reflection_pipes_tried_ = false, reflection_tried_ = false, reflection_ready_ = false, screen_reflection_ = true;
    std::string reflection_pipe_error_;
    rn::Renderer::PostProgram* reflection_program_ = nullptr;
    rn::WaterWeatherTier tier_ = rn::WaterWeatherTier::High;
    rn::WaterSurfaceDetail detail_ = rn::WaterSurfaceDetail::Full;  // the surface detail drawn (manual 37, "Surface detail")
    bool front_low_ = false;  // the last pre-pass with normals drew at low surface detail
    ReflectionMarch march_{};
    std::uint32_t reflection_passes_ = 0;  // the screen-space reflection passes recorded since attaching
    rg::TextureId front_ids_[2];           // this graph's pre-pass targets: the depth and the normal
    const rg::Graph* front_graph_ = nullptr;
    std::uint64_t front_declaration_ = 0;  // the declaration of front_graph_ the ids name
    r::SamplerHandle wave_sampler_, point_sampler_, flat_sampler_;  // flat: linear, repeat, no anisotropy (the surf's foam on the water)
    // the two large cascades' tables at `large_`, the smallest's at `small_`: one set when the sizes agree; the zones' sea alike
    std::uint32_t large_ = 0, small_ = 0;
    // the world's sea (slot 0) and the zones' seas the frame draws, a slot each (manual 37, "The sea in weather zones")
    Sea seas_[kMaxSeas];
    std::uint32_t zone_seas_ = 0;         // the zone sea slots evolved this frame
    std::uint32_t zone_sea_builds_ = 0;   // zone sea slots made or given a new sea state since attaching
    std::uint32_t zone_sea_jobs_ = 0;     // of them made on a job
    std::uint32_t sea_stairs_ = 0;        // the world sea given a new sea state after its first since attaching (a weather stair, a jump)
    std::uint32_t sea_stairs_ahead_ = 0;  // of them made ahead on a job
    std::uint32_t epoch_uploads_ = 0;        // spectra uploaded turned to an epoch since attaching
    std::uint32_t epoch_uploads_ahead_ = 0;  // of them turned off the frame
    float evolve_time_ = 0;
    Grid grids_[3];
    detail::Neighbours neighbours_;
    std::unordered_map<std::uint64_t, Body> bodies_;
    std::unordered_map<std::uint64_t, Material> materials_;
    std::unordered_map<std::uint64_t, Front> fronts_;
    std::unordered_map<std::uint64_t, Shore> shores_;
    bool shore_tried_ = false, shore_ready_ = false;
    rn::Renderer::PostProgram* shore_height_ = nullptr;
    rn::Renderer::PostProgram* shore_height_dry_ = nullptr;
    rn::Renderer::PostProgram* shore_exposure_ = nullptr;
    bool shore_exposure_tried_ = false;
    rn::Renderer::PostProgram* shore_seed_ = nullptr;
    rn::Renderer::PostProgram* shore_flood_ = nullptr;
    rn::Renderer::PostProgram* shore_field_ = nullptr;
    rn::Renderer::PostProgram* shore_fill_ = nullptr;
    rn::Renderer::PostProgram* shore_smooth_ = nullptr;
    std::uint32_t shore_passes_ = 0;  // shore fields made since attaching
    std::uint32_t shore_foam_ = 0;    // the foam texture's bindless index (shore_foam.hpp)
    std::vector<assets::Image> foam_mips_;  // from its build to the upload
    r::OffFrameBuild foam_build_;
    bool shore_dry_failed_ = false;
    bool river_foams_ = false;        // a river of this view has foam
    std::uint32_t near_tile_ = 0;     // the fine ripples' (ripple_tile.hpp)
    std::vector<assets::Image> near_mips_;  // from its build to the upload
    r::OffFrameBuild near_build_;
    // this camera's frame
    bool waves_ = false;
    double time_ = 0, last_time_ = -1;
    std::uint32_t evolved_frame_ = 0xFFFFFFFFu;
    std::uint32_t fft_stages_ = kAllOceanFftStages;
    const rg::Graph* evolved_graph_ = nullptr;
    std::uint64_t evolved_declaration_ = 0;
    std::vector<DepthDraw> depth_draws_;
    Front* front_ = nullptr;
    rn::WaterFrame frame_;
    detail::BankHistory sea_marks_;
    std::uint64_t sea_mark_id_ = 0;
    std::uint32_t drawn_ = 0;
    std::deque<std::string> names_;
    r::OffFrameBuild build_;  // last: destroyed first, so a build the worker runs ends before the members it fills
    r::OffFrameBuild dry_build_;
    r::OffFrameBuild sided_build_;
};

bool WaterSource::read(std::vector<std::vector<std::uint16_t>>& out, std::vector<std::uint32_t>& sizes, std::uint32_t which) {
    if (which >= kMaxSeas || seas_[which].sets.empty()) return false;
    const Sea& sea = seas_[which];
    TrackedTexture* const cascade = seas_[which].displacement;
    r::Device& dev = renderer_.device();
    dev.wait_idle();
    std::uint64_t at[kCascades + 1] = {};
    for (std::uint32_t c = 0; c < kCascades; ++c) at[c + 1] = at[c] + std::uint64_t{sea.set_of(c).pitch[0]} * sea.set_of(c).n;
    r::BufferDesc rb;
    rb.size = at[kCascades];
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "water-readback";
    const r::BufferHandle readback = dev.create_buffer(rb);
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "water-readback");
    cl->begin();
    for (std::uint32_t c = 0; c < kCascades; ++c) {
        const r::TextureBarrier tb[] = {{cascade[c].texture, cascade[c].state, r::ResourceState::CopySource}};
        cl->barrier(tb, {});
        r::TextureRegion region;
        region.width = region.height = sea.set_of(c).n;
        cl->copy_texture_to_buffer(cascade[c].texture, region, readback, at[c], sea.set_of(c).pitch[0]);
        const r::TextureBarrier back[] = {{cascade[c].texture, r::ResourceState::CopySource, cascade[c].state}};
        cl->barrier(back, {});
    }
    cl->end();
    r::CommandList* lists[] = {cl};
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
    const auto* p = static_cast<const std::uint8_t*>(dev.map(readback));
    out.assign(kCascades, {});
    sizes.assign(kCascades, 0);
    for (std::uint32_t c = 0; c < kCascades && p != nullptr; ++c) {
        const std::uint32_t n = sea.set_of(c).n, pitch = sea.set_of(c).pitch[0];
        out[c].resize(std::size_t{n} * n * 4);
        for (std::uint32_t y = 0; y < n; ++y) std::memcpy(out[c].data() + std::size_t{y} * n * 4, p + at[c] + std::uint64_t{pitch} * y, std::size_t{n} * 8);
        sizes[c] = n;
    }
    dev.unmap(readback);
    dev.destroy_command_list(cl);
    dev.destroy(readback);
    return p != nullptr;
}

bool WaterSource::read_texture(const TrackedTexture& t, std::uint32_t width, std::uint32_t height, std::uint32_t texel_bytes, std::vector<std::uint8_t>& out) {
    if (!t.texture.valid()) return false;
    r::Device& dev = renderer_.device();
    dev.wait_idle();
    const std::uint32_t pitch = r::texture_copy_pitch(width * texel_bytes);
    r::BufferDesc rb;
    rb.size = std::uint64_t{pitch} * height;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "water-front-readback";
    const r::BufferHandle readback = dev.create_buffer(rb);
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "water-front-readback");
    cl->begin();
    const r::TextureBarrier tb[] = {{t.texture, t.state, r::ResourceState::CopySource}};
    cl->barrier(tb, {});
    r::TextureRegion region;
    region.width = width;
    region.height = height;
    cl->copy_texture_to_buffer(t.texture, region, readback, 0, pitch);
    const r::TextureBarrier back[] = {{t.texture, r::ResourceState::CopySource, t.state}};
    cl->barrier(back, {});
    cl->end();
    r::CommandList* lists[] = {cl};
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
    const auto* p = static_cast<const std::uint8_t*>(dev.map(readback));
    const std::size_t row = std::size_t{width} * texel_bytes;
    out.assign(row * height, 0);
    for (std::uint32_t y = 0; y < height && p != nullptr; ++y) std::memcpy(out.data() + row * y, p + std::uint64_t{pitch} * y, row);
    dev.unmap(readback);
    dev.destroy_command_list(cl);
    dev.destroy(readback);
    return p != nullptr;
}

bool WaterSource::read_front(std::vector<float>& out, std::uint32_t& width, std::uint32_t& height) {
    std::vector<std::uint8_t> bytes;
    if (front_ == nullptr || !read_texture(front_->color, front_->width, front_->height, 4, bytes)) return false;
    out.assign(bytes.size() / 4, 0.0f);
    std::memcpy(out.data(), bytes.data(), out.size() * 4);
    width = front_->width;
    height = front_->height;
    return true;
}

bool WaterSource::read_half(const TrackedTexture& t, std::uint32_t width, std::uint32_t height, std::vector<float>& out) {
    std::vector<std::uint8_t> bytes;
    if (!read_texture(t, width, height, 8, bytes)) return false;
    out.assign(bytes.size() / 2, 0.0f);
    for (std::size_t i = 0; i < out.size(); ++i) {
        std::uint16_t v;
        std::memcpy(&v, bytes.data() + i * 2, 2);
        out[i] = half_to_float(v);
    }
    return true;
}

bool WaterSource::read_shore_field(std::uint64_t camera, bool ground, rn::ShoreSurfFrame::Field& area, std::vector<float>& rgba) {
    const auto it = shores_.find(camera);
    if (it == shores_.end()) return false;
    const Shore& sh = it->second;
    const std::uint32_t which = ground ? 1u - sh.last : sh.last;
    area = ground ? sh.surf.ground : sh.surf.water;
    return area.index != 0 && sh.held[which] && read_half(sh.field[which], sh.size, sh.size, rgba);
}

bool WaterSource::read_front_normal(std::vector<float>& out, std::uint32_t& width, std::uint32_t& height) {
    if (front_ == nullptr || front_->span == 0 || !read_half(front_->normal, front_->width, front_->height, out)) return false;
    width = front_->width;
    height = front_->height;
    return true;
}

bool WaterSource::read_reflection(std::vector<float>& out, std::uint32_t& width, std::uint32_t& height) {
    const std::uint32_t w = reflection_width(), h = reflection_height();
    if (w == 0 || !read_half(front_->reflection, w, h, out)) return false;
    for (std::size_t i = 3; i < out.size(); i += 4) if (out[i] < 0) out[i] = 0;
    width = w;
    height = h;
    return true;
}

bool WaterSource::read_buffer(OceanBuffer which, std::uint32_t set, std::uint32_t sea, std::vector<float>& out) {
    if (sea >= kMaxSeas || set >= seas_[sea].sets.size()) return false;
    Tables& s = seas_[sea].sets[set];
    const bool chain = which == OceanBuffer::DisplacementChain;
    Tracked& t = which == OceanBuffer::Spectrum ? s.spectrum : which == OceanBuffer::FftA ? s.fft_a : s.fft_b;
    const std::uint64_t n2 = std::uint64_t{s.n} * s.n;
    const std::uint64_t bytes = which == OceanBuffer::Spectrum ? n2 * s.count * 16 : chain ? std::uint64_t{s.stride} * s.count : n2 * s.count * 4 * 8;
    if (!chain && !t.buffer.valid()) return false;
    r::Device& dev = renderer_.device();
    dev.wait_idle();
    r::BufferDesc rb;
    rb.size = bytes;
    rb.memory = r::MemoryKind::Readback;
    rb.usage = r::BufferUsage::CopyDest;
    rb.name = "water-buffer-readback";
    const r::BufferHandle readback = dev.create_buffer(rb);
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "water-buffer-readback");
    cl->begin();
    if (chain) {
        // the cascades' displacement textures, every mip, in the layout the staging buffer had
        for (std::uint32_t k = 0; k < s.count; ++k) {
            TrackedTexture& tex = seas_[sea].displacement[s.first + k];
            const r::TextureBarrier to[] = {{tex.texture, tex.state, r::ResourceState::CopySource}};
            cl->barrier(to, {});
            for (std::uint32_t l = 0; l < s.levels; ++l) {
                r::TextureRegion region;
                region.mip = l;
                region.width = region.height = std::max(1u, s.n >> l);
                cl->copy_texture_to_buffer(tex.texture, region, readback, std::uint64_t{k} * s.stride + s.offset[l], s.pitch[l]);
            }
            const r::TextureBarrier back[] = {{tex.texture, r::ResourceState::CopySource, tex.state}};
            cl->barrier(back, {});
        }
    } else {
        const r::BufferBarrier to[] = {{t.buffer, t.state, r::ResourceState::CopySource}};
        cl->barrier({}, to);
        cl->copy_buffer(t.buffer, 0, readback, 0, bytes);
        const r::BufferBarrier back[] = {{t.buffer, r::ResourceState::CopySource, t.state}};
        cl->barrier({}, back);
    }
    cl->end();
    r::CommandList* lists[] = {cl};
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
    const auto* p = static_cast<const std::uint8_t*>(dev.map(readback));
    out.assign(static_cast<std::size_t>(bytes / 4), 0.0f);
    if (p != nullptr) std::memcpy(out.data(), p, static_cast<std::size_t>(bytes));
    dev.unmap(readback);
    dev.destroy_command_list(cl);
    dev.destroy(readback);
    return p != nullptr;
}

void WaterSource::release_sea(Sea& sea) {
    r::Device& dev = renderer_.device();
    sea.build.reset();  // a running job holds its build and finishes alone
    for (Tables& s : sea.sets) {
        drop_ahead(s);
        for (Tracked* t : {&s.spectrum, &s.fft_a, &s.fft_b, &s.foam}) if (t->buffer.valid()) dev.destroy(t->buffer);
    }
    sea.sets.clear();
    sea.live = false;
    for (std::uint32_t c = 0; c < kCascades; ++c) {
        for (TrackedTexture* t : {&sea.displacement[c], &sea.derivatives[c]}) { if (t->texture.valid()) dev.destroy(t->texture); *t = {}; }
    }
    sea.key = 0;
}

void WaterSource::release_tables() {
    for (Sea& sea : seas_) release_sea(sea);
    large_ = small_ = 0;
}

// a sea's sets at the frame's sizes; a size change makes both seas again
void WaterSource::ensure_tables(Sea& sea, std::uint32_t large, std::uint32_t small) {
    if (large != large_ || small != small_) {
        release_tables();
        large_ = large;
        small_ = small;
    }
    if (!sea.sets.empty()) return;
    const std::vector<SetShape> shapes = set_shapes(large, small);
    sea.sets.resize(shapes.size());
    for (std::size_t i = 0; i < shapes.size(); ++i) make_set(sea, sea.sets[i], shapes[i].first, shapes[i].count, shapes[i].n);
}

void WaterSource::make_set(Sea& sea, Tables& t, std::uint32_t first, std::uint32_t count, std::uint32_t n) {
    r::Device& dev = renderer_.device();
    t.first = first;
    t.count = count;
    t.n = n;
    t.levels = static_cast<std::uint32_t>(std::countr_zero(n)) + 1;
    t.offset.assign(t.levels + 1, 0);
    t.pitch.assign(t.levels, 0);
    for (std::uint32_t l = 0; l < t.levels; ++l) {
        const std::uint32_t size = std::max(1u, n >> l);
        t.pitch[l] = r::texture_copy_pitch(size * 8);
        t.offset[l + 1] = align_up(t.offset[l] + t.pitch[l] * size, 512);
    }
    t.stride = t.offset[t.levels];
    // only the foam starts zeroed: it carries over frames, and every pass writes the FFT and staging buffers whole before one reads them
    auto buffer = [&](Tracked& b, std::uint64_t size, std::uint32_t usage, std::string_view name, bool zeroed) {
        r::BufferDesc d;
        d.size = size;
        d.usage = usage;
        d.name = name;
        b.buffer = zeroed ? dev.create_buffer(d, std::vector<std::uint8_t>(static_cast<std::size_t>(size), 0)) : dev.create_buffer(d);
        b.state = r::ResourceState::Common;
    };
    const std::uint64_t n2 = std::uint64_t{n} * n;
    if (!modes_) {
        buffer(t.fft_a, n2 * count * 4 * 8, r::BufferUsage::Storage, "water-fft-a", false);
        buffer(t.fft_b, n2 * count * 4 * 8, r::BufferUsage::Storage, "water-fft-b", false);
        buffer(t.foam, n2 * count * 4, r::BufferUsage::Storage, "water-foam", true);
    }
    for (std::uint32_t c = first; c < first + count; ++c) {
        sea.zeroed[c] = false;
        for (TrackedTexture* tex : {&sea.displacement[c], &sea.derivatives[c]}) {
            r::TextureDesc td;
            td.format = r::Format::RGBA16Float;
            td.width = td.height = n;
            td.mips = t.levels;
            td.usage = r::TextureUsage::Sampled | (modes_ ? r::TextureUsage::RenderTarget : r::TextureUsage::Storage) | r::TextureUsage::CopySource | r::TextureUsage::Bindless;
            td.name = tex == &sea.displacement[c] ? "water-displacement" : "water-derivatives";
            tex->texture = dev.create_texture(td);
            tex->state = r::ResourceState::Common;
            tex->index = dev.bindless_index(tex->texture);
        }
    }
}

void WaterSource::upload_spectrum(Sea& sea, const SeaState& s) {
    std::vector<SetShape> shapes;
    for (const Tables& t : sea.sets) shapes.push_back({t.first, t.count, t.n});
    std::vector<SetSpectrum> made = sea_spectra(s, shapes);
    for (std::size_t i = 0; i < sea.sets.size(); ++i) {
        Tables& t = sea.sets[i];
        t.source = std::make_shared<const SetSpectrum>(std::move(made[i]));
        drop_ahead(t);
        t.epoch = -1;
    }
    sea.state = s;
    slope_variances(sea);
}

// a sea's spectra and their upload at the frame's epoch on a background job (a zone sea before its zone shows, the world sea's next
// stair), so the frame that takes them makes neither; one of another key still running finishes on its own
void WaterSource::start_build(Sea& sea, const SeaState& s, std::uint64_t key, double epoch) {
    sea.build = std::make_shared<Build>();
    const std::shared_ptr<Build> b = sea.build;
    b->state = s;
    b->key = key;
    b->epoch = epoch;
    jobs::JobDesc job;
    job.name = "water.render.zone-spectrum";
    job.subsystem = "water";
    job.signal = &b->done;
    job.background = true;
    job.fn = [b, shapes = set_shapes(large_, small_)] {
        b->sets = sea_spectra(b->state, shapes);
        for (const SetSpectrum& set : b->sets) b->turned.push_back(turn_now(set, b->epoch));
    };
    jobs::run(std::move(job));
}

// a finished build turned again for a later epoch: its spectra stay, only the upload is made again
void WaterSource::start_turn(Sea& sea, double epoch) {
    const std::shared_ptr<Build> old = sea.build;
    sea.build = std::make_shared<Build>();
    const std::shared_ptr<Build> b = sea.build;
    b->state = old->state;
    b->key = old->key;
    b->epoch = epoch;
    b->sets = std::move(old->sets);
    jobs::JobDesc job;
    job.name = "water.render.next-epoch";
    job.subsystem = "water";
    job.signal = &b->done;
    job.background = true;
    job.fn = [b] { for (const SetSpectrum& set : b->sets) b->turned.push_back(turn_now(set, b->epoch)); };
    jobs::run(std::move(job));
}

// the finished spectra into the sea's tables, made at the frame's sizes (the key holds them, so they match)
void WaterSource::finish_build(Sea& sea) {
    Build& b = *sea.build;
    for (std::size_t i = 0; i < sea.sets.size() && i < b.sets.size(); ++i) {
        Tables& t = sea.sets[i];
        t.source = std::make_shared<const SetSpectrum>(std::move(b.sets[i]));
        drop_ahead(t);
        t.ahead = std::make_shared<Turn>();
        t.ahead->source = t.source;
        t.ahead->epoch = b.epoch;
        t.ahead->data = std::move(b.turned[i]);
        t.ahead->ready.store(true, std::memory_order_release);
        t.epoch = -1;
    }
    sea.state = b.state;
    sea.key = b.key;
    sea.build.reset();
    slope_variances(sea);
}

// each cascade's slope variance from its spectrum, averaged over time: k^2 (|h0(k)|^2 + |h0(-k)|^2) summed over its modes
void WaterSource::slope_variances(Sea& sea) {
    for (const Tables& t : sea.sets) {
        if (t.source == nullptr) continue;
        const std::uint32_t n = t.n;
        for (std::uint32_t k = 0; k < t.count; ++k) {
            const std::uint32_t c = t.first + k;
            const double dk = 2.0 * 3.14159265358979323846 / static_cast<double>(sea.state.tiles[c]);
            const float* d = t.source->spectra.data() + std::size_t{k} * n * n * 4;
            double sum = 0;
            for (std::uint32_t j = 0; j < n; ++j)
                for (std::uint32_t i = 0; i < n; ++i) {
                    const double kx = (static_cast<double>(i) - n / 2) * dk, kz = (static_cast<double>(j) - n / 2) * dk;
                    const float* m = d + (std::size_t{j} * n + i) * 4;
                    double e = 0;
                    for (int q = 0; q < 4; ++q) e += static_cast<double>(m[q]) * static_cast<double>(m[q]);
                    sum += (kx * kx + kz * kz) * e;
                }
            sea.slope_variance[c] = static_cast<float>(sum);
        }
    }
}

r::BufferHandle WaterSource::spectrum_buffer(const std::vector<float>& data) {
    r::BufferDesc d;
    d.size = data.size() * 4;
    d.usage = r::BufferUsage::Storage;
    d.name = "water-spectrum";
    return renderer_.device().create_buffer(d, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(data.data()), static_cast<std::size_t>(d.size)));
}

// A set's spectrum at the epoch as its GPU buffer: the evolve runs only the seconds since the epoch, so its sine arguments stay small
// at any session time. The buffer or the data made ahead for this epoch is taken; without either the spectrum is turned here.
void WaterSource::upload_epoch(Tables& t, double epoch) {
    JAGE_PROFILE_ZONE("water.render.epoch", "water");
    r::Device& dev = renderer_.device();
    if (t.spectrum.buffer.valid()) dev.destroy(t.spectrum.buffer);
    if (t.staged.buffer.valid() && t.staged_epoch == epoch) {
        t.spectrum.buffer = t.staged.buffer;
        t.staged = {};
        ++epoch_uploads_ahead_;
    } else if (t.ahead != nullptr && t.ahead->epoch == epoch && t.ahead->ready.load(std::memory_order_acquire)) {
        t.spectrum.buffer = spectrum_buffer(t.ahead->data);
        ++epoch_uploads_ahead_;
    } else {
        t.spectrum.buffer = spectrum_buffer(turn_now(*t.source, epoch));
    }
    drop_ahead(t);
    ++epoch_uploads_;
    t.spectrum.state = r::ResourceState::Common;
    t.epoch = epoch;
}

// The uploads of the epoch after the frame's, off its first frame (manual 37, "The epoch's cost"): one set's spectrum turns on a worker
// at a time, and a frame makes the GPU buffer of one finished set.
void WaterSource::turn_ahead(double next) {
    Tables *wanting = nullptr, *turned = nullptr;
    bool turning = false;
    for (Sea& sea : seas_) {
        if (!sea.live) continue;
        for (Tables& t : sea.sets) {
            if (t.staged.buffer.valid() && t.staged_epoch == next) continue;
            if (t.ahead == nullptr || t.ahead->epoch != next) { if (wanting == nullptr) wanting = &t; }
            else if (!t.ahead->ready.load(std::memory_order_acquire)) turning = true;
            else if (turned == nullptr) turned = &t;
        }
    }
    if (turned != nullptr) {
        JAGE_PROFILE_ZONE("water.render.epoch-stage", "water");
        const r::BufferHandle buffer = spectrum_buffer(turned->ahead->data);
        drop_ahead(*turned);
        turned->staged.buffer = buffer;
        turned->staged.state = r::ResourceState::Common;
        turned->staged_epoch = next;
    }
    if (turning || wanting == nullptr || wanting->source == nullptr) return;
    drop_ahead(*wanting);
    wanting->ahead = std::make_shared<Turn>();
    wanting->ahead->source = wanting->source;
    wanting->ahead->epoch = next;
    queue_turn(wanting->ahead);
}

namespace {
void apply_look(rn::RuntimeMaterial& rm, const rn::WaterSurfaceProperties& look) {
    (void)rm.set_int("_Kind", static_cast<std::int32_t>(look.kind));
    (void)rm.set_color("_DeepColor", look.deep_color); (void)rm.set_color("_ScatterColor", look.scatter_color);
    (void)rm.set_color("_ShallowColor", look.shallow_color); (void)rm.set_color("_FoamColor", look.foam_color);
    (void)rm.set_float("_Roughness", look.roughness); (void)rm.set_float("_Clarity", look.clarity); (void)rm.set_float("_Refraction", look.refraction);
    (void)rm.set_float("_ShoreFade", look.shore_fade); (void)rm.set_float("_Foam", look.foam); (void)rm.set_float("_Scatter", look.scatter);
    (void)rm.set_float("_NormalStrength", look.normal_strength); (void)rm.set_float("_FlowSpeed", look.flow_speed); (void)rm.set_float("_FlowCycle", look.flow_cycle);
    (void)rm.set_vector("_Flow", {look.flow.x, look.flow.y, 0, 0});
    (void)rm.set_int("_FlowField", look.flow_field); (void)rm.set_vector("_FlowRect", look.flow_rect);
    (void)rm.set_vector("_FlowRotation", look.flow_rotation);
    (void)rm.set_vector("_FlowTexel", {look.flow_texel.x, look.flow_texel.y, 0, 0});
    (void)rm.set_int("_FlowImpact", look.flow_impact);
    (void)rm.set_float("_FlowFoam", look.flow_foam); (void)rm.set_float("_FlowStreaks", look.flow_streaks); (void)rm.set_float("_Detail", look.detail); (void)rm.set_float("_RippleScale", look.ripple_scale); (void)rm.set_float("_RippleEdge", look.ripple_edge);
    (void)rm.set_vector("_RippleHalf", {look.ripple_half.x, look.ripple_half.y, 0, 0}); (void)rm.set_vector("_RippleSides", look.ripple_sides);
    (void)rm.set_int("_RippleMap", look.ripple_map); (void)rm.set_vector("_RipplePart", {look.ripple_part.x, look.ripple_part.y, 0, 0});
    (void)rm.set_float("_WakeSlope", look.wake_slope); (void)rm.set_float("_WakeFoam", look.wake_foam);
    (void)rm.set_int("_WakeField", look.wake_field); (void)rm.set_int("_SurfaceDetail", look.surface_detail); (void)rm.set_int("_DryVolumes", look.dry_volumes);
    (void)rm.set_float("_SurfHeight", look.surf_height); (void)rm.set_float("_SurfWavelength", look.surf_wavelength); (void)rm.set_float("_SurfSpeed", look.surf_speed);
    (void)rm.set_float("_SurfBand", look.surf_band); (void)rm.set_float("_SurfReach", look.surf_reach); (void)rm.set_float("_SurfFoam", look.surf_foam);
    (void)rm.set_float("_SurfVariation", look.surf_variation); (void)rm.set_float("_SurfBreakup", look.surf_breakup); (void)rm.set_float("_SurfChannels", look.surf_channels); (void)rm.set_float("_SurfDrying", look.surf_drying);
    (void)rm.set_float("_Caustics", look.caustics); (void)rm.set_float("_Shafts", look.shafts); (void)rm.set_float("_Distortion", look.distortion); (void)rm.set_int("_View", look.view);
}

// a body's shore surf on its look (manual 37, "Shore surf"); none where the device cannot read the shore field
template <class T> void surf_look(const T& body, bool shore, rn::WaterSurfaceProperties& look) {
    look.surf_height = shore && std::isfinite(body.surf_height) ? std::clamp(body.surf_height, 0.0f, 10.0f) : 0.0f;
    look.surf_wavelength = std::isfinite(body.surf_wavelength) ? std::clamp(body.surf_wavelength, 2.0f, 500.0f) : 24.0f;
    look.surf_speed = std::isfinite(body.surf_speed) ? std::clamp(body.surf_speed, 0.5f, 40.0f) : 6.0f;
    look.surf_band = std::isfinite(body.surf_band) ? std::clamp(body.surf_band, 0.5f, 500.0f) : 16.0f;
    look.surf_reach = std::isfinite(body.surf_reach) ? std::clamp(body.surf_reach, 0.0f, 200.0f) : 8.0f;
    look.surf_foam = std::isfinite(body.surf_foam) ? std::clamp(body.surf_foam, 0.0f, 4.0f) : 1.0f;
    look.surf_variation = body.surf_variation;
    look.surf_breakup = body.surf_breakup;
    look.surf_channels = body.surf_channels;
    look.surf_drying = body.surf_drying;
}
// a body's look under water (manual 37, "Underwater")
template <class T> void under_look(const T& body, bool capable, rn::WaterSurfaceProperties& look) {
    const auto share = [](float v) { return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f; };
    look.caustics = capable ? share(body.caustics) : 0.0f;
    look.shafts = share(body.shafts);
    look.distortion = share(body.underwater_distortion);
}
void add_surf_body(std::vector<SurfPick>& bodies, std::uint64_t key, const rn::WaterSurfaceProperties& look, const ExposureRef& exposure, float level, const double (&rect)[4], const schema::Vec3& camera) {
    if (!(look.surf_height > 0.0f) || !std::isfinite(look.surf_height)) return;
    SurfPick p;
    p.key = key;
    p.exposure = exposure;
    rn::ShoreSurfFrame& b = p.body;
    b.level = level;
    b.height = look.surf_height;
    b.wavelength = look.surf_wavelength;
    b.speed = look.surf_speed;
    b.band = look.surf_band;
    b.reach = look.surf_reach;
    b.foam = look.surf_foam;
    b.look = rn::surf_look_code(look.surf_variation, look.surf_breakup, look.surf_channels, look.surf_drying);
    const double dx = std::max({rect[0] - static_cast<double>(camera.x), static_cast<double>(camera.x) - rect[2], 0.0});
    const double dz = std::max({rect[1] - static_cast<double>(camera.z), static_cast<double>(camera.z) - rect[3], 0.0});
    const double dy = static_cast<double>(camera.y) - static_cast<double>(level);
    p.distance = std::sqrt(dx * dx + dy * dy + dz * dz);
    p.ocean = look.kind == rn::WaterSurfaceKind::Ocean;
    b.sea = p.ocean;
    bodies.push_back(p);
}

// The material a water surface draws with, which the shader census names as it is.
rn::RuntimeMaterial water_material(const rn::WaterSurfaceProperties& look) {
    rn::RuntimeMaterial rm(rn::kJageWater);
    apply_look(rm, look);
    return rm;
}
}  // namespace

std::uint32_t WaterSource::material(std::uint64_t key, const rn::WaterSurfaceProperties& look) {
    // the record's rows a changed flow moves: the flow (rows 5 and 6) and the drift (17 to 19), no texture among them
    struct Span { std::size_t from, to; };
    constexpr Span kLive[2] = {{offsetof(rn::GpuWaterSurface, kind), offsetof(rn::GpuWaterSurface, flow_rect)}, {offsetof(rn::GpuWaterSurface, flow_drift), sizeof(rn::GpuWaterSurface)}};
    rn::WaterSurfaceProperties base = look;
    base.flow_drift = {};
    base.flow_drift_blend = 0;
    base.flow_drift_active = 0;
    base.lake_drift = {};
    base.lake_drift_state = 0;
    const std::uint64_t h = core::xxh64(&base, sizeof base, 0x3A7E);
    Material& m = materials_[key];
    m.used = renderer_.frame_index();
    const bool changed = m.id == 0 || m.look != h;
    if (m.id == 0) {
        m.id = renderer_.create_material("water", water_material(base));
        m.look = h;
    } else if (m.look != h) {
        if (rn::RuntimeMaterial* rm = renderer_.runtime_material(m.id)) apply_look(*rm, base);
        m.look = h;
    }
    std::uint32_t bound = renderer_.bound_material(m.id);
    // Collection follows the runtime upload. Put this surface in the same slot now, including on its first frame.
    if (renderer_.threaded_pipelines() && look.view == 0 && (changed || bound == rn::MaterialStore::kNoMaterial)) {
        const rn::RuntimeMaterial* rm = renderer_.runtime_material(m.id);
        if (rm != nullptr) {
            std::vector<std::string> issues;
            bound = rn::add_material_asset(renderer_.materials(), renderer_.textures(), rn::runtime_material_key(m.id), rm->resolved(), {}, issues);
        }
    }
    if (bound == 0xFFFFFFFFu) return bound;
    // the bound record takes them in this frame, the pre-pass's, and again after the store wrote the record anew
    const rn::MaterialRecord record = rn::water_record(look);
    std::uint64_t live = 0x5D1F;
    for (const Span& r : kLive) live = core::xxh64(record.bytes.data() + r.from, r.to - r.from, live);
    const std::uint64_t revision = renderer_.materials().revision(bound);
    if (m.live != live || m.revision != revision) {
        for (const Span& r : kLive) (void)renderer_.materials().set_extension_bytes(bound, static_cast<std::uint32_t>(r.from), std::span<const std::uint8_t>(record.bytes).subspan(r.from, r.to - r.from));
        m.live = live;
        m.revision = revision;
    }
    return bound;
}

// The spray's pictures and their smaller levels, down to eight texels a picture
std::vector<assets::Image> picture_levels(std::vector<std::uint8_t> pixels) {
    std::vector<assets::Image> out;
    assets::Image top;
    top.width = top.height = detail::kSpraySide;
    top.srgb = false;
    top.pixels = std::move(pixels);
    out.push_back(std::move(top));
    while (out.back().width > 8 * detail::kSprayColumns) {
        const assets::Image& over = out.back();
        assets::Image level;
        level.width = level.height = over.width / 2;
        level.srgb = false;
        level.pixels.resize(std::size_t{level.width} * level.height * 4);
        for (std::size_t y = 0; y < level.height; ++y)
            for (std::size_t x = 0; x < level.width; ++x)
                for (std::size_t c = 0; c < 4; ++c) {
                    const std::size_t a = (y * 2 * over.width + x * 2) * 4 + c, b = a + std::size_t{over.width} * 4;
                    level.pixels[(y * level.width + x) * 4 + c] = static_cast<std::uint8_t>((std::uint32_t{over.pixels[a]} + over.pixels[a + 4] + over.pixels[b] + over.pixels[b + 4] + 2u) / 4u);
                }
        out.push_back(std::move(level));
    }
    return out;
}
// true once the spray's pictures are in the store; the first call starts the job that makes them
bool WaterSource::ensure_spray() {
    if (spray_lit_ != 0 && spray_shaded_ != 0) return true;
    if (spray_pages_ == nullptr) {
        spray_pages_ = std::make_shared<SprayPages>();
        const std::shared_ptr<SprayPages> pages = spray_pages_;
        jobs::JobDesc job;
        job.name = "water.render.spray-pictures";
        job.subsystem = "water";
        job.signal = &pages->done;
        job.background = true;
        job.fn = [pages] {
            detail::SprayBook book = detail::spray_book();
            pages->lit = picture_levels(std::move(book.positive));
            pages->shaded = picture_levels(std::move(book.negative));
        };
        jobs::run(std::move(job));
        return false;
    }
    if (!spray_pages_->done.done() || spray_pages_->lit.empty()) return false;
    spray_lit_ = renderer_.textures().add_mips("water/spray-lit", spray_pages_->lit, r::BindlessResidency::Global);
    spray_shaded_ = renderer_.textures().add_mips("water/spray-shaded", spray_pages_->shaded, r::BindlessResidency::Global);
    if (spray_lit_ != 0 && spray_shaded_ != 0) spray_pages_->lit = spray_pages_->shaded = {};
    return spray_lit_ != 0 && spray_shaded_ != 0;
}

// A turn can bring the middle nearer than either end. Measure in the unjittered view, including orthographic cameras.
float fall_pixels(const Fall& f, const rn::ProceduralView& view, const rn::Frustum& frustum, schema::Vec3 camera, schema::Vec3 origin, float cloud, core::Vec3d drift) {
    auto lo = f.edge, hi = f.edge;
    double span = std::max(f.width, f.width_foot);
    const auto grow = [&](core::Vec3d p) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    };
    grow(f.landing);
    for (const auto& step : f.path) {
        grow(step.position);
        span = std::max(span, step.width);
    }
    const auto& m = view.view.m;
    const auto depth = [&](core::Vec3d p) {
        return (camera.x - static_cast<float>(p.x)) * m[2] + (camera.y - static_cast<float>(p.y)) * m[6] + (camera.z - static_cast<float>(p.z)) * m[10];
    };
    const float nearest = depth({m[2] < 0 ? lo.x : hi.x, m[6] < 0 ? lo.y : hi.y, m[10] < 0 ? lo.z : hi.z});
    const float farthest = depth({m[2] < 0 ? hi.x : lo.x, m[6] < 0 ? hi.y : lo.y, m[10] < 0 ? hi.z : lo.z});
    const float half = static_cast<float>(0.5 * span) + 2.1f;
    const float reach = half + detail::pool_reach(f), pool = reach + detail::carried_foam(f, drift);
    const float rock = half + 8.0f + static_cast<float>(0.5 * f.height + 0.2 * f.launch * f.seconds);
    const float pad = std::max({rock, pool, reach + 24 + 1.5f * cloud, 2.5f * cloud});
    if (view.settings.frustum_culling && !view.settings.freeze_culling) {
        // Billboards have the depth of their centre, even when their corners reach far to the sides.
        const float spray = std::max({half + 19.0f, half + cloud, static_cast<float>(0.8 * f.height + 6)});
        const float along = std::hypot(m[2], m[10]), up = std::fabs(m[6]);
        if (farthest + std::max({rock, 1.42f * pool * along + 4 * up, spray * along + (8 + 2.5f * cloud) * up}) < 0) return 0;
        if (!frustum.intersects_box({static_cast<float>(lo.x) - origin.x - pad, static_cast<float>(lo.y) - origin.y - pad, static_cast<float>(lo.z) - origin.z - pad},
                                    {static_cast<float>(hi.x) - origin.x + pad, static_cast<float>(hi.y) - origin.y + pad, static_cast<float>(hi.z) - origin.z + pad})) return 0;
    }
    const float focal = 0.5f * static_cast<float>(view.height) * std::fabs(view.projection.m[5]);
    const float distance = view.camera.camera.orthographic ? 1.0f : std::max(0.01f, nearest);
    const float extent = static_cast<float>(std::max({span, f.height, hi.x - lo.x, hi.z - lo.z}));
    return focal * (extent + 2 * pad) < distance ? 0.0f : focal * extent / distance;
}

// The draws of a river's falls: per fall the sheet, the foam on its pool, the spray with the mist, the wet rock
void WaterSource::falls_out_of_view(std::uint32_t layout) {
    if (!renderer_.world_programs_ahead()) return;
    const bool low = detail_ == rn::WaterSurfaceDetail::Low;
    for (std::uint32_t part = 0; part < rn::kWaterFallParts; ++part) {
        FallLook& l = falls_ahead_[2 * part + (low ? 1u : 0u)];
        if (l.key.empty()) {
            l.key = "water/fall-ahead/" + std::to_string(part) + (low ? "/low" : "");
            l.material = rn::add_water_fall(renderer_.materials(), l.key, static_cast<rn::WaterFallPart>(part), low, {}, renderer_.textures().clamp_sampler(), 0, 0);
        }
        if (l.material != 0xFFFFFFFFu) renderer_.world_holds(l.material, layout);
    }
}

void WaterSource::draw_falls(const ecs::World& world, std::uint64_t id, const RiverFalls& all, const rn::WaterSurfaceProperties& look, const schema::Vec3& camera, const rn::ProceduralView& view, std::vector<rn::ProceduralDraw>& out) {
    using Part = rn::WaterFallPart;
    const std::uint32_t now = renderer_.frame_index();
    const auto put = [&](detail::FallMesh m, Grid& g, std::string_view name) {
        if (g.mesh != 0) return;
        GridGeometry geometry{std::move(m.vertices), std::move(m.indices)};
        upload(geometry, g.mesh, g.vb, g.ib, g.index_type, g.indices, name);
    };
    Falls& kept = falls_[id];
    kept.used = now;
    for (; kept.drawn.size() > all.falls.size(); kept.drawn.pop_back()) release_fall(kept.drawn.back());
    kept.drawn.resize(all.falls.size());
    const std::uint32_t tier = tier_ == rn::WaterWeatherTier::Low ? 0 : tier_ == rn::WaterWeatherTier::Medium ? 1 : 2;
    const bool low = detail_ == rn::WaterSurfaceDetail::Low;
    const auto& settings = view.settings;
    const auto frustum = rn::Frustum::from(view.cull_projection * view.view);
    const auto origin = renderer_.render_origin();
    for (std::size_t k = 0; k < all.falls.size(); ++k) {
        const Fall& f = all.falls[k];
        const float cloud = static_cast<float>(detail::cloud_height(f));
        const auto drift = pool_drift(world, f);
        const float pixels = fall_pixels(f, view, frustum, camera, origin, cloud, drift);
        if (pixels <= 0) continue;
        ++falls_seen_;
        DrawnFall& kept_fall = kept.drawn[k];
        // another edge's fall now stands in this place: its rock is no other's
        if (kept_fall.seed != f.seed) { kept_fall.seed = f.seed; kept_fall.rock = {}; }
        const detail::RockFace* face = kept_fall.rock.read(world, f);
        const std::uint64_t key = detail::sheet_key(f, face);
        const auto size = detail::fall_detail(pixels, tier);
        const bool single = size.middle == 0;
        FallSheet& sheet = kept_fall.sheets[single ? 1 : 0];
        if (sheet.key != key) {
            detail::FallMesh m = detail::sheet_mesh(f, face, &sheet.ledges, single);
            if (m.indices.empty()) { release(sheet.mesh, sheet.vb, sheet.ib); sheet = {}; }
            else upload({std::move(m.vertices), std::move(m.indices)}, sheet.mesh, sheet.vb, sheet.ib, sheet.index_type, sheet.indices, "water/fall");
            sheet.lo = m.lo;
            sheet.hi = m.hi;
            sheet.key = key;
        }
        if (fall_box_.mesh == 0) put(detail::fall_box(), fall_box_, "water/fall-box");
        const rn::GpuWaterFall record = detail::fall_record(f, drift, look, id, static_cast<std::uint32_t>(k), sheet.ledges);
        const auto draw = [&](Part part, std::uint32_t mesh, const schema::Vec3& lo, const schema::Vec3& hi) {
            if ((fall_parts_ >> static_cast<std::uint32_t>(part) & 1u) == 0) return;
            const std::uint64_t own[3] = {id, k, static_cast<std::uint64_t>(part) << 1 | (low ? 1u : 0u)};
            FallLook& l = fall_looks_[core::xxh64(own, sizeof own, 0xFA11)];
            const std::uint64_t h = core::xxh64(&record, sizeof record, 1);
            if (l.key.empty()) l.key = "water/fall/" + std::to_string(id) + "/" + std::to_string(k) + "/" + std::to_string(own[2]);
            if (l.look != h || l.material == 0xFFFFFFFFu) l.material = rn::add_water_fall(renderer_.materials(), l.key, part, low, record, renderer_.textures().clamp_sampler(), part == Part::Spray ? spray_lit_ : 0, part == Part::Spray ? spray_shaded_ : 0);
            l.look = h;
            l.used = now;
            if (mesh == 0 || l.material == 0xFFFFFFFFu) return;
            rn::ProceduralDraw d;
            d.mesh = mesh;
            d.material = l.material;
            d.bounds_min = lo;
            d.bounds_max = hi;
            d.entity = id;
            if (part == Part::Sheet || part == Part::Spray) {
                auto& place = places_.emplace_back();
                place.words.at(0, 0) = size.middle;
                place.words.at(1, 0) = size.near;
                for (int j = 0; j < 3; ++j) place.words.at(j, 1) = size.weight[static_cast<std::size_t>(j)];
                d.place = &place;
            }
            if (!renderer_.procedural_ready(l.material, settings)) {
                // its pipeline is asked for wherever the camera looks
                d.ahead = true;
                out.push_back(d);
                d.ahead = false;
            }
            out.push_back(d);
            ++fall_draws_;
        };
        if (sheet.mesh != 0) draw(Part::Sheet, sheet.mesh, {sheet.lo.x - 0.3f, sheet.lo.y - 0.3f, sheet.lo.z - 0.3f}, {sheet.hi.x + 0.3f, sheet.hi.y + 0.3f, sheet.hi.z + 0.3f});
        // what surrounds the foot: too small to see it is left out
        const schema::Vec3 at{record.landing[0], record.landing[1], record.landing[2]}, top{record.edge[0], record.edge[1], record.edge[2]};
        const float far = apart(at, camera), half = 0.5f * std::max(record.width, record.width_foot) + record.reach;
        if (far > 200 * half) continue;
        const float round = half + record.carried;
        if (record.foam > 0.01f && f.pool != FallPool::None) draw(Part::Pool, fall_box_.mesh, {at.x - round, at.y - record.wave - 0.5f, at.z - round}, {at.x + round, at.y + record.wave + 0.5f, at.z + round});
        if ((record.spray > 0.01f || record.mist > 0.01f) && ensure_spray()) {
            Grid& pieces = fall_pieces_[size.mesh];
            if (pieces.mesh == 0) put(detail::fall_pieces(size), pieces, "water/fall-pieces");
            const float wide = half + 24 + 1.5f * cloud, high = std::max(8.0f, 2.5f * cloud);
            draw(Part::Spray, pieces.mesh, {at.x - wide, at.y - 6, at.z - wide}, {at.x + wide, at.y + high, at.z + wide});
        }
        if (record.wet > 0.01f)
            draw(Part::Wet, fall_box_.mesh, {std::min(at.x, top.x) - half, at.y - 1.5f, std::min(at.z, top.z) - half}, {std::max(at.x, top.x) + half, top.y + 1.5f, std::max(at.z, top.z) + half});
    }
}
// the drift of a body without a flow field over the changes of its flow (manual 37, "Uniform flow drift")
void WaterSource::drift_look(std::uint64_t world, std::uint64_t entity, schema::Vec2 velocity, bool fielded, rn::WaterSurfaceProperties& look) {
    if (fielded) { flow_tracks_.erase({world, entity}); return; }
    if (!flow_moves_) return;  // its second 0 would take back the changes the other views drift over
    FlowTrack& track = flow_tracks_[{world, entity}];
    track.used = renderer_.frame_index();
    track.history.observe(flow_time_, velocity);
    const UniformFlowDrift d = track.history.evaluate(flow_time_, look.flow_cycle);
    if (!d.active) return;
    look.flow_drift = {d.offset0.x, d.offset0.y, d.offset1.x, d.offset1.y};
    look.flow_drift_blend = d.blend;
    look.flow_drift_active = 1;
}

// The stretches of a lake's sides others meet, asked again only when a body that can meet them has changed: the world's waters are read
// once a view, for its first lake with ripples of its own
schema::Vec4 WaterSource::kept_sides(ecs::World& world, ecs::Entity self, detail::Neighbours& waters, KeptSides& kept) {
    if (waters.bodies.empty()) waters = detail::read_neighbours(world);
    if (kept.asked && kept.waters == waters.key) return kept.met;
    const auto own = std::ranges::find(waters.bodies, self, &detail::Neighbours::Body::entity);
    if (own == waters.bodies.end()) return {};
    const std::uint64_t beside = waters.beside_key(*own);
    if (!kept.asked || kept.beside != beside) {
        float spacing[4] = {0, 0, 0, 0};
        const std::vector<RippleProbe> probes = lake_probes(*own->transform, *own->water, spacing);
        kept.met = ripple_stretches(world, self, *own->water, waters.beside(*own), probes, spacing);
        ripple_probes_ += probes.size();
    }
    kept = {waters.key, beside, true, kept.met};
    return kept.met;
}

// A lake's distance to the rivers inside its box, looked at again when a body its sides ask, or its band, changed, and made again when the
// ribbons then lie otherwise in its box. A draw with texture slots has no unit for it: there the sides' band is all.
void WaterSource::keep_river_map(ecs::World& world, ecs::Entity self, const detail::Neighbours& waters, float edge, Body& body) {
    RiverMap& kept = body.map;
    if (kept.beside == body.ripples.beside && kept.edge == edge) return;
    kept.beside = body.ripples.beside;
    kept.edge = edge;
    const auto own = std::ranges::find(waters.bodies, self, &detail::Neighbours::Body::entity);
    if (own == waters.bodies.end() || !inside_capable()) return;
    detail::RippleMap map;
    const detail::RippleMapState state = detail::ripple_map(world, waters.bodies, *own, edge, kept.shape, map);
    if (state == detail::RippleMapState::Same) return;
    retire(kept);
    if (state == detail::RippleMapState::None) return;
    ++ripple_maps_;
    r::Device& dev = renderer_.device();
    r::TextureDesc td;
    td.format = r::Format::R16Float;
    td.width = td.height = detail::kRippleMapSize;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    td.name = "water-river-map";
    td.upload_state = r::ResourceState::ShaderRead;
    kept.texture.texture = dev.create_texture(td, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(map.texels.data()), map.texels.size() * 2));
    kept.texture.state = r::ResourceState::ShaderRead;
    kept.texture.index = kept.texture.texture.valid() ? dev.bindless_index(kept.texture.texture) : 0u;
    kept.range = map.range;
}

// The foam's texture, made with the first surf or foaming river; off the frame its worker makes it and the foam comes with it
std::uint32_t WaterSource::foam_texture() {
    if (shore_foam_ != 0 || renderer_.device().capabilities().binding == r::BindingModel::TextureSlots) return shore_foam_;
    if (!foam_build_.ready(renderer_.device(), [this] { foam_mips_ = detail::shore_foam_mips(); }) || foam_mips_.empty()) return 0;
    shore_foam_ = renderer_.textures().add_mips("water/shore-foam", foam_mips_, r::BindlessResidency::Global);
    foam_mips_ = {};
    if (shore_foam_ == 0) core::emit(core::Severity::Error, "water", "the foam's texture was not made, the water draws no surf and rivers foam without bubbles");
    return shore_foam_;
}

// The fine ripples' tile, made with the first body that has them; off the frame its worker makes it and the ripples come with it
std::uint32_t WaterSource::near_tile() {
    if (near_tile_ != 0 || renderer_.device().capabilities().binding == r::BindingModel::TextureSlots) return near_tile_;
    if (!near_build_.ready(renderer_.device(), [this] { near_mips_ = detail::ripple_tile_mips(); }) || near_mips_.empty()) return 0;
    near_tile_ = renderer_.textures().add_mips("water/fine-ripples", near_mips_, r::BindlessResidency::Global);
    near_mips_ = {};
    if (near_tile_ == 0) core::emit(core::Severity::Error, "water", "the fine ripples' texture was not made, lakes and rivers draw none");
    return near_tile_;
}

// the flow field of a lake or river into its look: its texture (made for each new generation), rectangle and the look of its foam and streaks
void WaterSource::flow_look(std::uint64_t key, ecs::World& world, ecs::Entity e, const Water& wa, rn::WaterSurfaceProperties& look, const detail::FlowView* prepared) {
    look.flow_foam = wa.flow_foam;
    river_foams_ = river_foams_ || wa.kind == WaterKind::River || wa.flow_foam > 0;
    look.flow_streaks = wa.flow_streaks;
    look.detail = wa.detail;
    if (wa.detail > 0) frame_.near_ripples = near_tile();
    look.ripple_scale = std::round(std::clamp(wa.ripple_scale, 1.0f, 8.0f));
    look.normal_strength = std::clamp(wa.ripple_strength, 0.0f, 4.0f);
    look.wake_slope = wa.wake_slope;
    look.wake_foam = wa.wake_foam;
    const auto view = prepared ? *prepared : detail::placed_flow(world, e, wa);
    const auto& stored = view.data;
    if (stored == nullptr) return;
    const FlowField& f = stored->field;
    FlowTexture& t = flows_[key];
    t.used = renderer_.frame_index();
    if (!t.texture.texture.valid() || t.generation != stored->generation) {
        r::Device& dev = renderer_.device();
        // the material's record names the old texture until the renderer takes the new look, a frame on: it goes a few frames later
        if (t.texture.texture.valid()) retired_flows_.push_back({t.texture.texture, renderer_.frame_index()});
        std::vector<std::uint16_t> dynamic;
        if (stored->texels.empty()) dynamic = detail::flow_texels(f);
        const auto& texels = stored->texels.empty() ? dynamic : stored->texels;
        r::TextureDesc td;
        td.format = r::Format::RGBA16Float;
        td.width = f.width * 2;
        td.height = f.height;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        td.name = "water-flow-field";
        td.upload_state = r::ResourceState::ShaderRead;  // sampled with no transition
        t.texture.texture = dev.create_texture(td, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(texels.data()), texels.size() * 2));
        t.texture.state = r::ResourceState::ShaderRead;
        t.texture.index = t.texture.texture.valid() ? dev.bindless_index(t.texture.texture) : 0u;
        t.generation = stored->generation;
        ++flow_uploads_;
    }
    if (t.texture.index == 0) return;
    look.flow_impact = f.white_water.empty() ? 0 : 1;
    look.flow_field = static_cast<std::int32_t>(t.texture.index);
    const auto q = core::geo::to_quat(view.to_field);
    look.flow_rotation = {static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z), static_cast<float>(q.w)};
    look.flow_rect = {static_cast<float>(static_cast<double>(f.min.x) - view.shift.x), static_cast<float>(static_cast<double>(f.min.y) - view.shift.z),
                      1.0f / (f.max.x - f.min.x), 1.0f / (f.max.y - f.min.y)};
    look.flow_texel = {0.5f / static_cast<float>(f.width), 0.5f / static_cast<float>(f.height)};
    ++flow_fields_;
}

bool WaterSource::ensure_reflection_pipelines() {
    if (reflection_pipes_tried_) return depth_normal_pipeline_.valid() && depth_normal_low_pipeline_.valid();
    reflection_pipes_tried_ = true;
    std::string error;
    r::Device& dev = renderer_.device();
    if (compile(dev, "vsFrontDepthNormal", shaders::Stage::Vertex, depth_normal_vs_, error) && compile(dev, "fsFrontDepthNormal", shaders::Stage::Fragment, depth_normal_fs_, error) &&
        compile(dev, "fsFrontDepthNormalLow", shaders::Stage::Fragment, depth_normal_low_fs_, error)) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = depth_normal_vs_.object.get();
        pd.fragment = depth_normal_fs_.object.get();
        const r::VertexBufferLayout layouts[1] = {{static_cast<std::uint32_t>(sizeof(rn::GpuVertex)), false}};
        pd.attributes = kMeshAttributes;
        pd.vertex_buffers = layouts;
        pd.raster.cull = r::CullMode::None;
        pd.depth.test = true;
        pd.depth.write = true;
        pd.depth.compare = rn::camera_depth(dev).nearer();
        pd.color_count = 2;
        pd.color_formats[0] = r::Format::R32Float;
        pd.color_formats[1] = r::Format::RGBA16Float;
        pd.depth_format = r::Format::D32Float;
        pd.samples = 1;
        pd.name = "water-depth-normal-prepass";
        depth_normal_pipeline_ = dev.create_graphics_pipeline(pd);
        pd.fragment = depth_normal_low_fs_.object.get();
        pd.name = "water-depth-normal-prepass-low";
        depth_normal_low_pipeline_ = dev.create_graphics_pipeline(pd);
        if (!depth_normal_pipeline_.valid() || !depth_normal_low_pipeline_.valid()) error = "the water depth and normal pre-pass pipeline did not build";
    }
    reflection_pipe_error_ = std::move(error);
    return depth_normal_pipeline_.valid() && depth_normal_low_pipeline_.valid();
}

bool WaterSource::ensure_reflection() {
    if (reflection_tried_) return reflection_ready_;
    reflection_tried_ = true;
    (void)ensure_reflection_pipelines();
    std::string error = reflection_pipe_error_;
    if (depth_normal_pipeline_.valid() && depth_normal_low_pipeline_.valid()) {
        reflection_program_ = renderer_.fullscreen_program("water_reflection.slang", "fsReflect", r::Format::RGBA16Float, 1, rn::Renderer::Blend::None, error);
    }
    reflection_ready_ = depth_normal_pipeline_.valid() && depth_normal_low_pipeline_.valid() && reflection_program_ != nullptr;
    if (!reflection_ready_) core::emit(core::Severity::Error, "water", "the water's screen-space reflection did not build, the water reflects the probe: " + error);
    return reflection_ready_;
}

// The pre-pass beside dry volumes: its three pipelines, made by the first frame whose world has a volume
bool WaterSource::ensure_dry() { return ensure_forms(dry_forms_, kDryStages, {"water-depth-prepass-dry", "water-depth-normal-prepass-dry", "water-depth-normal-prepass-low-dry"}, "the water pre-pass beside dry volumes did not build, the ocean is drawn inside them: "); }
// The pre-pass that tells the side a surface is seen from: its three pipelines, made by the first frame with water
bool WaterSource::ensure_sided() { return ensure_forms(sided_forms_, kSidedStages, {"water-depth-prepass-sided", "water-depth-normal-prepass-sided", "water-depth-normal-prepass-low-sided"}, "the water pre-pass of a camera in the water did not build, it sees no water around it: "); }

bool WaterSource::ensure_forms(FrontForms& forms, std::span<const OceanStage, 4> stages, const std::array<const char*, 3>& names, std::string_view failure) {
    if (forms.tried) return forms.ready;
    forms.tried = true;
    std::string error;
    r::Device& dev = renderer_.device();
    forms.ready = ensure_reflection_pipelines() && compile(dev, stages[0].entry, stages[0].stage, forms.vs, error);
    for (std::size_t k = 0; k < 3 && forms.ready; ++k) forms.ready = compile(dev, stages[k + 1].entry, stages[k + 1].stage, forms.fs[k], error);
    const r::VertexBufferLayout layouts[1] = {{static_cast<std::uint32_t>(sizeof(rn::GpuVertex)), false}};
    for (std::size_t k = 0; k < 3 && forms.ready; ++k) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = k == 0 ? forms.vs.object.get() : depth_normal_vs_.object.get();
        pd.fragment = forms.fs[k].object.get();
        pd.attributes = kMeshAttributes;
        pd.vertex_buffers = layouts;
        pd.raster.cull = r::CullMode::None;
        pd.depth.test = true;
        pd.depth.write = true;
        pd.depth.compare = rn::camera_depth(dev).nearer();
        pd.color_count = k == 0 ? 1u : 2u;
        pd.color_formats[0] = r::Format::R32Float;
        if (k > 0) pd.color_formats[1] = r::Format::RGBA16Float;
        pd.depth_format = r::Format::D32Float;
        pd.samples = 1;
        pd.name = names[k];
        forms.pipelines[k] = dev.create_graphics_pipeline(pd);
        forms.ready = forms.pipelines[k].valid();
        if (k == 0 && &forms == &sided_forms_ && rn::camera_depth(dev).reversed) {
            pd.depth.compare = r::CompareOp::Less;  // the top-down lens map has its own projection
            pd.name = "water-lens-map";
            lens_pipeline_ = dev.create_graphics_pipeline(pd);
            forms.ready = forms.ready && lens_pipeline_.valid();
        }
    }
    if (!forms.ready) core::emit(core::Severity::Error, "water", std::string(failure) + (error.empty() ? std::string("no pipeline") : error));
    return forms.ready;
}

// A volume lies where this camera could see the sea in it: the part its surface moves in, within the drawn range and the view's sides
bool WaterSource::dry_in_view(const DryVolumes& dry, const rn::ProceduralView& view, const schema::Vec3& camera, float level) const {
    constexpr float kWaves = 40;  // the ocean grid's bounds
    const rn::Mat4 clip = view.cull_projection * view.view;
    const schema::Vec3 origin = renderer_.render_origin();
    const float reach = frame_.render_distance + 64;
    for (std::size_t n = 0; n < dry.volumes.size(); ++n) {
        const auto& v = dry.volumes[n];
        if ((dry.records[n].shape & DryVolumes::kOff) != 0) continue;
        const bool inland = (dry.records[n].shape & DryVolumes::kAll) != 0;
        const bool at_level = v.lo.y <= level && v.hi.y >= level;
        const float lo_y = inland ? v.lo.y - 1 : std::max(v.lo.y, level - kWaves), hi_y = inland ? v.hi.y + 1 : at_level ? level + kWaves : std::min(v.hi.y, level + kWaves);
        if (lo_y > hi_y || (!inland && (v.lo.x > camera.x + reach || v.hi.x < camera.x - reach || v.lo.z > camera.z + reach || v.hi.z < camera.z - reach))) continue;
        const float pad = inland ? 0.6f : 0;
        std::uint32_t outside = 31;  // the sides every corner lies beyond: left, right, bottom, top, behind
        for (int c = 0; c < 8 && outside != 0; ++c) {
            const float x = ((c & 1) != 0 ? v.hi.x + pad : v.lo.x - pad) - origin.x, y = ((c & 2) != 0 ? hi_y : lo_y) - origin.y, z = ((c & 4) != 0 ? v.hi.z + pad : v.lo.z - pad) - origin.z;
            const float cx = clip.m[0] * x + clip.m[4] * y + clip.m[8] * z + clip.m[12], cy = clip.m[1] * x + clip.m[5] * y + clip.m[9] * z + clip.m[13], cw = clip.m[3] * x + clip.m[7] * y + clip.m[11] * z + clip.m[15];
            outside &= (cx < -cw ? 1u : 0u) | (cx > cw ? 2u : 0u) | (cy < -cw ? 4u : 0u) | (cy > cw ? 8u : 0u) | (cw <= 0 ? 16u : 0u);
        }
        if (outside == 0) return true;
    }
    return false;
}

// The index and the fields to the GPU as water_dry.slang reads them. An index that changed goes up for its frame alone, one that stayed is
// kept: a volume that moves every frame makes no kept buffer.
inline constexpr std::uint32_t kDryRestFrames = 8;
void WaterSource::upload_dry(const DryVolumes& dry) {
    if (frame_.dry.at[0] != 0) return;
    JAGE_PROFILE_ZONE("water.render.dry", "water");
    r::Device& dev = renderer_.device();
    const bool slots = dev.capabilities().binding == r::BindingModel::TextureSlots;
    const std::uint32_t usage = slots ? static_cast<std::uint32_t>(r::BufferUsage::Storage) : static_cast<std::uint32_t>(r::BufferUsage::Storage | r::BufferUsage::Bindless);
    const auto entry = [&](r::BufferHandle b) -> std::uint32_t {
        if (slots || !b.valid()) return b.valid() ? 1u : 0u;
        const std::uint32_t index = dev.bindless_index(b);
        return index == r::kInvalidBindless ? 0u : index + 1u;
    };
    const auto keep = [&](KeptBuffer& kept, std::uint64_t generation, std::span<const std::uint8_t> bytes, const char* name) {
        if (kept.buffer.valid()) retired_dry_.push_back({kept.buffer, renderer_.frame_index()});
        r::BufferDesc bd;
        bd.size = std::max<std::uint64_t>(bytes.size(), 256);
        bd.usage = usage;
        bd.name = name;
        kept.buffer = dev.create_buffer(bd, bytes);
        kept.generation = generation;
        ++dry_uploads_;
    };
    const auto records_at = static_cast<std::uint32_t>((dry.tree.size() + dry.list.size() + 3) / 4 * 4);
    const std::uint64_t index_bytes = std::uint64_t{records_at} * 4 + dry.records.size() * sizeof(DryVolumes::Record);
    r::BufferHandle index = dry_index_.buffer;
    auto bank_index = dry_index_.bank_bytes;
    if (dry_index_.generation != dry.generation || !index.valid()) {
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(index_bytes), 0);
        std::memcpy(bytes.data(), dry.tree.data(), dry.tree.size() * 4);
        std::memcpy(bytes.data() + dry.tree.size() * 4, dry.list.data(), dry.list.size() * 4);
        std::memcpy(bytes.data() + std::size_t{records_at} * 4, dry.records.data(), dry.records.size() * sizeof(DryVolumes::Record));
        // a moving volume makes a generation a frame, which every camera of the frame sees
        const std::uint32_t now = renderer_.frame_index();
        if (dry_seen_ != dry.generation) {
            dry_gap_ = dry_seen_ == 0 ? kDryRestFrames : now - dry_first_;
            dry_first_ = now;
        }
        const bool stable = dry_seen_ == dry.generation && (dry_gap_ >= kDryRestFrames || now - dry_first_ >= kDryRestFrames);
        if (stable) {
            keep(dry_index_, dry.generation, bytes, "water-dry-index");
            index = dry_index_.buffer;
        } else {
            index = renderer_.upload_frame_buffer(bytes, usage, "water-dry-index-frame");
            ++dry_uploads_;
        }
        if (slots) {
            bank_index = std::make_shared<std::vector<std::uint8_t>>(std::move(bytes));
            if (stable) dry_index_.bank_bytes = bank_index;
        }
        dry_seen_ = dry.generation;
    }
    if (dry.field_rows != 0 && (dry_fields_.generation != dry.field_generation || !dry_fields_.buffer.valid())) {
        std::vector<std::uint8_t> bytes(std::size_t{dry.field_rows} * 16, 0);
        std::size_t at = 0;
        for (const std::shared_ptr<const DryField>& f : dry.fields) {
            std::memcpy(bytes.data() + at, f->cells.data(), f->cells.size());
            at += (f->cells.size() + 15) / 16 * 16;
        }
        keep(dry_fields_, dry.field_generation, bytes, "water-dry-fields");
        if (slots) dry_fields_.bank_bytes = std::make_shared<std::vector<std::uint8_t>>(std::move(bytes));
    }
    rn::DryFrame& f = frame_.dry;
    f.index = index;
    f.fields = dry.field_rows != 0 ? dry_fields_.buffer : r::BufferHandle{};
    f.at[0] = entry(f.index);
    f.at[1] = entry(f.fields);
    f.at[2] = static_cast<std::uint32_t>(dry.tree.size());
    f.at[3] = records_at / 4;
    f.origin[0] = dry.origin_x;
    f.origin[1] = dry.origin_z;
    f.inv_side = dry.inv_side;
    dry_bytes_ = index_bytes + std::uint64_t{dry.field_rows} * 16;
    if (f.at[0] == 0 || (dry.field_rows != 0 && f.at[1] == 0)) {
        f.at[0] = 0;
        if (!dry_warned_) core::emit(core::Severity::Warning, "water", "the bindless buffer table has no free entry for the dry volumes: the ocean is drawn inside them");
        dry_warned_ = true;
    } else if (slots) {
        frame_.bank_index = std::move(bank_index);
        if (dry.field_rows != 0) frame_.bank_fields = dry_fields_.bank_bytes;
    }
}

bool WaterSource::ensure_shore() {
    if (shore_tried_) return shore_ready_;
    shore_tried_ = true;
    if (!shore_capable()) return false;
    std::string error;
    shore_height_ = renderer_.fullscreen_program("water_shore.slang", "fsShoreHeight", r::Format::RG16Float, 1, rn::Renderer::Blend::None, error);
    if (shore_height_ != nullptr) shore_seed_ = renderer_.fullscreen_program("water_shore.slang", "fsShoreSeed", r::Format::RG32Float, 1, rn::Renderer::Blend::None, error);
    if (shore_seed_ != nullptr) shore_flood_ = renderer_.fullscreen_program("water_shore.slang", "fsShoreFlood", r::Format::RG32Float, 1, rn::Renderer::Blend::None, error);
    if (shore_flood_ != nullptr) shore_fill_ = renderer_.fullscreen_program("water_shore.slang", "fsShoreFill", r::Format::RG16Float, 1, rn::Renderer::Blend::None, error);
    if (shore_fill_ != nullptr) shore_smooth_ = renderer_.fullscreen_program("water_shore.slang", "fsShoreSmooth", r::Format::RGBA16Float, 1, rn::Renderer::Blend::None, error);
    if (shore_smooth_ != nullptr) shore_field_ = renderer_.fullscreen_program("water_shore.slang", "fsShoreField", r::Format::RGBA16Float, 1, rn::Renderer::Blend::None, error);
    shore_ready_ = shore_field_ != nullptr;
    if (!shore_ready_) core::emit(core::Severity::Error, "water", "the shore field did not build, the water draws no surf: " + error);
    return shore_ready_;
}

// Whether a frame can draw the shore now: off the frame its programs and the foam's picture come from the worker, and the surf with them
bool WaterSource::shore_drawable() {
    if (!ensure_shore()) return false;
    bool ready = true;
    for (const rn::Renderer::PostProgram* p : {shore_height_, shore_seed_, shore_flood_, shore_fill_, shore_smooth_, shore_field_}) ready = renderer_.program_ready_off_frame(*p) && ready;
    return foam_texture() != 0 && ready;
}

// Whether a frame can draw a map's share: until its program is there a body with a map draws no surf, never the whole of it in a lee
bool WaterSource::exposure_drawable() {
    if (!shore_exposure_tried_) {
        shore_exposure_tried_ = true;
        std::string error;
        shore_exposure_ = renderer_.fullscreen_program("water_shore.slang", "fsShoreExposure", r::Format::R16Float, 1, rn::Renderer::Blend::None, error);
        if (shore_exposure_ == nullptr) core::emit(core::Severity::Error, "water", "the surf exposure did not build, the surf keeps its whole height: " + error);
    }
    return shore_exposure_ == nullptr || renderer_.program_ready_off_frame(*shore_exposure_);
}

// The next window's share of the swell: what the map holds under it, read once more only when either moved
void WaterSource::plan_exposure(Shore& sh, std::shared_ptr<const SurfExposure> map) {
    Shore::Exposure& e = sh.exposure[sh.next];
    const std::int64_t* corner = sh.corner[sh.next];
    if (e.map != map || e.corner[0] != corner[0] || e.corner[1] != corner[1]) {
        const double cell = static_cast<double>(sh.cell);
        e.map = std::move(map);
        e.corner[0] = corner[0];
        e.corner[1] = corner[1];
        e.made = false;
        e.kept = e.map ? exposure_window(*e.map, static_cast<double>(corner[0]) * cell, static_cast<double>(corner[1]) * cell, cell, sh.size) : ExposureWindow{};
        e.used = !e.kept.values.empty();
    }
    e.used = e.used && shore_exposure_ != nullptr;
    if (!e.used || e.cells.texture.valid()) return;
    r::TextureDesc td;
    td.width = td.height = sh.size;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::RenderTarget | r::TextureUsage::Bindless;
    td.format = r::Format::R16Float;
    td.name = "water-shore-exposure";
    e.cells.texture = renderer_.device().create_texture(td);
    e.cells.state = r::ResourceState::Common;
    e.cells.index = renderer_.device().bindless_index(e.cells.texture);
}

// The camera's shore field for the nearest surf body: its grid ahead of the camera, the last frame's field for the ground, this frame's for the water
void WaterSource::plan_shore(ecs::World& world, const rn::ProceduralView& view, const SurfPick* pick, const schema::Vec3& camera) {
    if (pick == nullptr || !shore_drawable() || (pick->exposure.asset != 0 && !exposure_drawable())) return;
    Shore& sh = shores_[view.camera.entity];
    sh.used = renderer_.frame_index();
    const bool low = tier_ == rn::WaterWeatherTier::Low;
    const std::uint32_t size = low ? 256u : 512u;
    const float cell = low ? 1.0f : 0.5f;
    if (sh.size != size || sh.cell != cell) {
        release_shore(sh);
        r::Device& dev = renderer_.device();
        r::TextureDesc td;
        td.width = td.height = size;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::RenderTarget | r::TextureUsage::Bindless;
        const auto make = [&](TrackedTexture& t, r::Format format, const char* name) {
            td.format = format;
            td.name = name;
            t.texture = dev.create_texture(td);
            t.state = r::ResourceState::Common;
            t.index = dev.bindless_index(t.texture);
        };
        for (int k = 0; k < 2; ++k) {
            make(sh.heights[k], r::Format::RG16Float, "water-shore-heights");
            make(sh.seeds[k], r::Format::RG32Float, "water-shore-seeds");
            make(sh.field[k], r::Format::RGBA16Float, "water-shore-field");
        }
        make(sh.filled, r::Format::RG16Float, "water-shore-filled");
        make(sh.smooth, r::Format::RGBA16Float, "water-shore-smooth");
        sh.size = size;
        sh.cell = cell;
    }
    // another body or level: the kept heights are not this one's
    if (sh.body != pick->key || sh.level != pick->body.level) {
        sh.held[0] = sh.held[1] = false;
        sh.body = pick->key;
        sh.level = pick->body.level;
    }
    sh.fill_id = sh.seed_id = sh.smooth_id = {};
    sh.next = 1u - sh.last;
    // the grid's centre a third of its side ahead of the camera, its corner on the world's grid of 16 cells
    const double side = static_cast<double>(size) * static_cast<double>(cell);
    double fx = -static_cast<double>(view.camera.world.m[8]), fz = -static_cast<double>(view.camera.world.m[10]);
    const double len = std::sqrt(fx * fx + fz * fz);
    fx = len > 1e-6 ? fx / len : 0.0;
    fz = len > 1e-6 ? fz / len : 0.0;
    const double block = 16.0 * static_cast<double>(cell);
    const double cx = static_cast<double>(camera.x) + fx * side * 0.3 - side * 0.5, cz = static_cast<double>(camera.z) + fz * side * 0.3 - side * 0.5;
    sh.corner[sh.next][0] = core::saturate_cast<std::int64_t>(std::floor(cx / block)) * 16;
    sh.corner[sh.next][1] = core::saturate_cast<std::int64_t>(std::floor(cz / block)) * 16;
    sh.surf = pick->body;
    sh.surf.wet = !low;
    sh.surf.foam_texture = shore_foam_;
    sh.surf.foam_sampler = renderer_.device().bindless_index(wave_sampler_);
    sh.surf.foam_sampler_flat = renderer_.device().bindless_index(flat_sampler_);
    plan_exposure(sh, pick->exposure.asset != 0 ? surf_exposure(world, ecs::Entity::from_id(pick->key), pick->exposure) : nullptr);
    const auto field = [&](std::uint32_t k) {
        rn::ShoreSurfFrame::Field f;
        // shore_field_at takes the exposure's index from the upper half, 0 where all of the swell arrives
        static_assert(r::kBindlessTableTextures <= 65536u, "two texture indices share a word");
        f.index = sh.field[k].index | (sh.exposure[k].used ? sh.exposure[k].cells.index << 16 : 0u);
        f.corner[0] = static_cast<double>(sh.corner[k][0]) * static_cast<double>(cell);
        f.corner[1] = static_cast<double>(sh.corner[k][1]) * static_cast<double>(cell);
        f.extent = static_cast<float>(side);
        f.cell = cell;
        return f;
    };
    sh.surf.water = field(sh.next);
    if (sh.held[sh.last]) sh.surf.ground = field(sh.last);
    // a volume of the ocean's in the grid at the still-water level: its cells are walls
    sh.dry = false;
    if (dry_ != nullptr && dry_->volumes.size() > 0 && pick->ocean) {
        const rn::ShoreSurfFrame::Field& w = sh.surf.water;
        for (const DryVolumes::Volume& v : dry_->volumes)
            sh.dry = sh.dry || (v.lo.y <= sh.level && v.hi.y >= sh.level && static_cast<double>(v.hi.x) >= w.corner[0] && static_cast<double>(v.lo.x) <= w.corner[0] + side && static_cast<double>(v.hi.z) >= w.corner[1] && static_cast<double>(v.lo.z) <= w.corner[1] + side);
        if (sh.dry && !shore_dry_failed_) {
            std::string error;
            shore_height_dry_ = renderer_.fullscreen_program("water_shore.slang", "fsShoreHeightDry", r::Format::RG16Float, 1, rn::Renderer::Blend::None, error);
            shore_dry_failed_ = shore_height_dry_ == nullptr;
            if (shore_dry_failed_) core::emit(core::Severity::Error, "water", "the shore field beside dry volumes did not build: " + error);
            else if (!renderer_.program_ready_off_frame(*shore_height_dry_)) return;  // no surf before it can keep out of the hull
        }
        sh.dry = sh.dry && !shore_dry_failed_;
        if (sh.dry) upload_dry(*dry_);
    }
    sh.planned = renderer_.frame_index();
    frame_.shore = sh.surf;
}

struct ShorePass {
    rn::Renderer& renderer;
    rg::Graph& graph;
    std::uint32_t size;
    rg::BufferId cb;

    void operator()(const char* name, rn::Renderer::PostProgram* program, std::vector<rg::TextureId> inputs, rg::TextureId out, std::uint32_t step) const {
        const bool two = inputs.size() > 1;
        renderer.add_fullscreen_pass(graph, name, program, std::move(inputs), out, size, size,
            [n = size, step, two](const std::uint32_t* idx, std::uint32_t, std::uint8_t* bytes) {
                const ShorePush p{idx[0], two ? idx[1] : 0u, n, step};
                std::memcpy(bytes, &p, sizeof p);
                return sizeof p;
            }, cb);
    }
    void filter(rn::Renderer::PostProgram* field, rn::Renderer::PostProgram* smooth, rg::TextureId filled, rg::TextureId seeds, rg::TextureId out, rg::TextureId tmp) const {
        (*this)("water-shore-field", field, {filled, seeds}, out, 0);
        (*this)("water-shore-smooth", smooth, {out}, tmp, 0);
        (*this)("water-shore-smooth", smooth, {tmp}, out, 1);
    }
};

// Signed distance to a side at the still level is affine over the grid, so its change is greatest at a corner.
bool shore_expanded(const ShoreParams& old, const ShoreParams& now, float extent) {
    for (int k = 0; k < 4; ++k) {
        const auto side = [k](const ShoreParams& p) {
            const auto term = [&](int i) { return p.view_projection[i + 3] + (k % 2 == 0 ? 1.0f : -1.0f) * p.view_projection[i + k / 2]; };
            const float x = term(0), y = term(4), z = term(8), w = term(12);
            const float scale = 1.0f / std::sqrt(x * x + y * y + z * z);
            return std::array{x * scale, z * scale, (x * p.grid[0] + y * p.body[0] + z * p.grid[1] + w) * scale};
        };
        const auto a = side(old), b = side(now);
        const float gain = b[2] - a[2] + extent * (std::max(0.0f, b[0] - a[0]) + std::max(0.0f, b[1] - a[1]));
        if (gain > 0.5f * now.grid[2]) return true;
    }
    return false;
}

// A turn can expose cells the retained field did not walk. Its filled heights and final seeds still belong to that frame.
rg::TextureId WaterSource::refresh_shore(const rn::ProceduralView& view, const rn::Mat4& vp) {
    const auto& ground = frame_.shore.ground;
    if (ground.index == 0 || !frame_.shore.wet) return {};
    const auto it = shores_.find(view.camera.entity);
    if (it == shores_.end()) return {};
    Shore& sh = it->second;
    const auto origin = renderer_.render_origin();
    ShoreParams params = sh.retained;
    std::memcpy(params.view_projection, vp.m, sizeof params.view_projection);
    params.grid[0] = static_cast<float>(ground.corner[0] - static_cast<double>(origin.x));
    params.grid[1] = static_cast<float>(ground.corner[1] - static_cast<double>(origin.z));
    params.body[0] = sh.level - origin.y;
    if (!shore_expanded(sh.retained, params, ground.extent)) return {};
    rg::Graph& g = *view.graph;
    const auto cb = renderer_.frame_constants(g, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&params), sizeof params), "water-shore-retained");
    const auto& seed = sh.seeds[sh.flooded];
    sh.seed_id = g.import_texture(seed.texture, seed.state, "water-shore-seeds-kept");
    sh.fill_id = g.import_texture(sh.filled.texture, sh.filled.state, "water-shore-filled");
    sh.smooth_id = g.import_texture(sh.smooth.texture, sh.smooth.state, "water-shore-smooth");
    const auto& old = sh.field[sh.last];
    const auto field = g.import_texture(old.texture, old.state, "water-shore-field-kept");
    const ShorePass pass{renderer_, g, sh.size, cb};
    pass.filter(shore_field_, shore_smooth_, sh.fill_id, sh.seed_id, field, sh.smooth_id);
    g.export_resource(field, r::ResourceState::ShaderRead);
    return field;
}

// The shore field from resident terrain and the opaque depth fallback: the heights, the still-water line's seeds, their flood, the distances (water_shore.slang)
void WaterSource::record_shore(rn::FeatureFrame& f, std::vector<rg::ResourceUse>& reads) {
    const auto it = shores_.find(f.camera.entity);
    if (it == shores_.end() || it->second.planned != renderer_.frame_index() || !f.scene_depth.valid() || !shore_ready_) return;
    JAGE_PROFILE_ZONE("water.render.shore", "water");
    Shore& sh = it->second;
    const std::uint32_t next = sh.next, last = sh.last, size = sh.size;
    rg::Graph& g = f.graph;
    const schema::Vec3 origin = renderer_.render_origin();
    ShoreParams params{};
    const rn::Mat4 vp = f.projection * f.view;
    std::memcpy(params.view_projection, vp.m, sizeof params.view_projection);
    params.view_z[0] = f.view.m[2]; params.view_z[1] = f.view.m[6]; params.view_z[2] = f.view.m[10]; params.view_z[3] = f.view.m[14];
    const double cell = static_cast<double>(sh.cell);
    params.grid[0] = static_cast<float>(static_cast<double>(sh.corner[next][0]) * cell - static_cast<double>(origin.x));
    params.grid[1] = static_cast<float>(static_cast<double>(sh.corner[next][1]) * cell - static_cast<double>(origin.z));
    params.grid[2] = sh.cell;
    const bool kept = sh.held[last];
    if (kept) {
        params.previous[0] = static_cast<float>(sh.corner[next][0] - sh.corner[last][0]);
        params.previous[1] = static_cast<float>(sh.corner[next][1] - sh.corner[last][1]);
        params.previous[2] = 1.0f;
    }
    // the search from 8 m under the level to 3 m over the swash's cap, which is twice the surf's height and 1 m at least
    const float cap = std::max(2.0f * sh.surf.height, 1.0f);
    params.body[0] = sh.surf.level - origin.y;
    params.body[1] = 8.0f;
    params.body[2] = cap + 3.0f;
    params.body[3] = cap;
    params.grid[3] = sh.surf.wet ? 8.0f * sh.cell + 2.0f * cap : 0.0f;
    params.previous[3] = sh.surf.reach / cap;
    params.shape[0] = std::min(1.5f * sh.surf.reach + 1.0f, 120.0f * sh.cell);
    params.shape[1] = 0.8f;
    params.shape[2] = static_cast<float>(f.width);
    params.shape[3] = static_cast<float>(f.height);
    if (sh.dry) {
        std::copy(std::begin(frame_.dry.at), std::end(frame_.dry.at), params.dry);
        frame_.dry.place(origin, params.dry_place);
    }
    Shore::Exposure& e = sh.exposure[next];
    const bool expose = e.used && !e.made;
    if (expose) {
        const r::BufferHandle kept_texels = renderer_.upload_frame_buffer(e.kept.values, static_cast<std::uint32_t>(r::BufferUsage::Storage | r::BufferUsage::Bindless), "water-shore-exposure-map");
        std::copy(std::begin(e.kept.at), std::end(e.kept.at), params.exposure_at);
        std::copy(std::begin(e.kept.map), std::end(e.kept.map), params.exposure_map);
        params.exposure_kept[0] = renderer_.device().bindless_index(kept_texels);
        params.exposure_kept[1] = e.kept.stride;
        params.exposure_kept[2] = e.kept.across;
        params.exposure_kept[3] = e.kept.down;
    }
    const rg::BufferId cb = f.renderer.frame_constants(g, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&params), sizeof params), "water-shore-params");
    const rg::TextureId heights = g.import_texture(sh.heights[next].texture, sh.heights[next].state, "water-shore-heights");
    const rg::TextureId before = kept ? g.import_texture(sh.heights[last].texture, sh.heights[last].state, "water-shore-heights-kept") : rg::TextureId{};
    rg::TextureId seeds[2];
    seeds[sh.flooded] = sh.seed_id;
    for (std::uint32_t k = 0; k < 2; ++k)
        if (!seeds[k].valid()) seeds[k] = g.import_texture(sh.seeds[k].texture, sh.seeds[k].state, k == 0 ? "water-shore-seeds" : "water-shore-flood");
    const rg::TextureId field = g.import_texture(sh.field[next].texture, sh.field[next].state, "water-shore-field");
    const rg::TextureId filled = sh.fill_id.valid() ? sh.fill_id : g.import_texture(sh.filled.texture, sh.filled.state, "water-shore-filled");
    const rg::TextureId smooth = sh.smooth_id.valid() ? sh.smooth_id : g.import_texture(sh.smooth.texture, sh.smooth.state, "water-shore-smooth");
    const ShorePass pass{f.renderer, g, size, cb};
    pass("water-shore-height", sh.dry ? shore_height_dry_ : shore_height_, kept ? std::vector<rg::TextureId>{f.scene_depth, before} : std::vector<rg::TextureId>{f.scene_depth}, heights, renderer_.terrain_sample_buffer());
    pass("water-shore-fill", shore_fill_, {heights}, filled, 0);
    pass("water-shore-seed", shore_seed_, {filled}, seeds[0], 0);
    // the jump flood: steps of half the side down to one, then one more of one
    std::uint32_t from = 0;
    for (std::uint32_t step = size / 2; step >= 1; step /= 2) {
        pass("water-shore-flood", shore_flood_, {seeds[from]}, seeds[1 - from], step);
        from = 1 - from;
    }
    pass("water-shore-flood", shore_flood_, {seeds[from]}, seeds[1 - from], 1);
    from = 1 - from;
    sh.flooded = from;
    sh.retained = params;
    pass.filter(shore_field_, shore_smooth_, filled, seeds[from], field, smooth);
    reads.push_back({field, rg::Access::ShaderRead});
    if (expose) {
        const rg::TextureId cells = g.import_texture(e.cells.texture, e.cells.state, "water-shore-exposure");
        pass("water-shore-exposure", shore_exposure_, {filled}, cells, 0);
        reads.push_back({cells, rg::Access::ShaderRead});
        g.export_resource(cells, r::ResourceState::ShaderRead);
        e.cells.state = r::ResourceState::ShaderRead;
        e.kept = {};
        e.made = true;
    }
    for (const auto& [id, tex] : {std::pair{heights, &sh.heights[next]}, std::pair{seeds[0], &sh.seeds[0]}, std::pair{seeds[1], &sh.seeds[1]}, std::pair{field, &sh.field[next]}, std::pair{filled, &sh.filled},
                                  std::pair{smooth, &sh.smooth}}) {
        g.export_resource(id, r::ResourceState::ShaderRead);
        tex->state = r::ResourceState::ShaderRead;
    }
    if (kept) { g.export_resource(before, r::ResourceState::ShaderRead); sh.heights[last].state = r::ResourceState::ShaderRead; }
    sh.held[next] = true;
    sh.last = next;
    ++shore_passes_;
}

WaterSource::Front& WaterSource::front(std::uint64_t camera, std::uint32_t w, std::uint32_t h, std::uint32_t span, bool follow) {
    Front& f = fronts_[camera];
    const bool next = f.used != renderer_.frame_index();
    f.used = renderer_.frame_index();
    follow = follow && span != 0;
    if (f.width == w && f.height == h && f.span == span && f.before.texture.valid() == follow && f.color.texture.valid()) {
        if (follow && next) {
            std::swap(f.normal, f.before);
            f.follows = std::exchange(f.drawn, false);
        }
        return f;
    }
    r::Device& dev = renderer_.device();
    release_front(f);
    r::TextureDesc td;
    // the water's normal and the reflection at Medium and High: RGBA16F, the reflection a texel per span x span pixels
    if (span != 0) {
        td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::RenderTarget | r::TextureUsage::Bindless;
        td.width = std::max(1u, w);
        td.height = std::max(1u, h);
        td.name = "water-front-normal";
        f.normal.texture = dev.create_texture(td);
        f.normal.index = dev.bindless_index(f.normal.texture);
        if (follow) {
            f.before.texture = dev.create_texture(td);
            f.before.index = dev.bindless_index(f.before.texture);
        }
        td.width = std::max(1u, (w + span - 1) / span);
        td.height = std::max(1u, (h + span - 1) / span);
        td.name = "water-reflection";
        f.reflection.texture = dev.create_texture(td);
        f.reflection.index = dev.bindless_index(f.reflection.texture);
    }
    f.span = span;
    td.format = r::Format::R32Float;
    td.width = std::max(1u, w);
    td.height = std::max(1u, h);
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::RenderTarget | r::TextureUsage::Bindless;
    td.name = "water-front-depth";
    f.color.texture = dev.create_texture(td);
    f.color.state = r::ResourceState::Common;
    f.color.index = dev.bindless_index(f.color.texture);
    td.format = r::Format::D32Float;
    td.usage = r::TextureUsage::DepthStencil;
    td.name = "water-front-zbuffer";
    f.depth.texture = dev.create_texture(td);
    f.depth.state = r::ResourceState::Common;
    f.width = w;
    f.height = h;
    return f;
}

void WaterSource::still_waters(ecs::World& world, std::vector<rn::StillWater>& out) const {
    if (const OceanBinding ocean = ocean_at(world, 0, 60, false); ocean.present) {
        rn::StillWater w;
        w.level = ocean.level;
        w.everywhere = true;
        out.push_back(w);
    }
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Water>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) {
        const std::span<const Water> waters = v.get_read<Water>();
        const std::span<const scene::Transform> transforms = v.get_read<scene::Transform>();
        for (std::uint32_t row = 0; row < v.count; ++row) {
            if (!v.enabled(row) || waters[row].kind != WaterKind::Lake) continue;
            const scene::Transform& t = transforms[row];
            if (v.archetype->has(ecs::type_id<LakeOutline>())) continue;  // the mist pass accepts only rectangular sources
            const schema::Vec3& size = waters[row].size;
            const scene::Mat4 m = scene::Mat4::trs(t.position, t.rotation, t.scale);
            const schema::Vec3 top = m.transform_point({0, size.y / 2, 0}), x = m.transform_point({size.x / 2, size.y / 2, 0}), z = m.transform_point({0, size.y / 2, size.z / 2});
            const float dx = x.x - top.x, dz = x.z - top.z, half = std::sqrt(dx * dx + dz * dz);
            if (!(half > 0) || !std::isfinite(half)) continue;
            out.push_back({top.x, top.z, half, std::sqrt((z.x - top.x) * (z.x - top.x) + (z.z - top.z) * (z.z - top.z)), dx / half, dz / half, top.y, false});
        }
    }
}

// The height map of the drawn surface over the near plane (R32F, metres under rn::kLensMapTop over the camera)
void WaterSource::ensure_lens_map(Front& f) {
    if (f.lens.texture.valid()) return;
    r::Device& dev = renderer_.device();
    r::TextureDesc td;
    td.width = td.height = kLensMap;
    td.format = r::Format::R32Float;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::RenderTarget | r::TextureUsage::Bindless;
    td.name = "water-lens-map";
    f.lens.texture = dev.create_texture(td);
    f.lens.state = r::ResourceState::Common;
    f.lens.index = dev.bindless_index(f.lens.texture);
    td.format = r::Format::D32Float;
    td.usage = r::TextureUsage::DepthStencil;
    td.name = "water-lens-zbuffer";
    f.lens_depth.texture = dev.create_texture(td);
    f.lens_depth.state = r::ResourceState::Common;
}

// The lens against the sampled surface at the camera: in the air above the near plane's reach over it, in the water that far below it, at
// the surface between; the margin covers what the drawn grid and the sampler differ by.
WaterSource::Lens WaterSource::find_lens(ecs::World& world, const OceanBinding& ocean, const rn::ProceduralView& view, const schema::Vec3& camera, weather::RenderClock clock, double seconds, bool waked) const {
    Lens lens;
    if (view.camera.camera.orthographic || !std::isfinite(camera.x) || !std::isfinite(camera.y) || !std::isfinite(camera.z)) return lens;
    const float sx = std::max(std::fabs(view.projection.m[0]), 1e-3f), sy = std::max(std::fabs(view.projection.m[5]), 1e-3f);
    const float reach = std::max(0.0f, view.camera.camera.near_plane) * std::sqrt(1.0f + 1.0f / (sx * sx) + 1.0f / (sy * sy));
    float margin = 1.2f * reach + 0.25f;
    const bool dry_sea = ocean.present && ocean.dry && camera.y < ocean.level + margin && ocean.dry->sea_dry(camera, ocean.level);
    if (dry_sea && dry_in_view(*ocean.dry, view, camera, ocean.level))
        lens = {rn::WaterLens::DryVolume, ocean.entity.id(), ocean.level, {0, 0}, 0};
    SurfaceSample at;
    // the sea is sampled under its crests' bound; its samplers are made ahead by jobs. A lake or river is asked wherever the camera is
    OceanBinding near = ocean;
    if (dry_sea) near.present = false;
    if (near.present) {
        float crest = 0;
        for (const SeaState& sea : near.seas) crest = std::max(crest, 3.0f * growth_law_wave_height(sea));
        const float over_level = camera.y - near.level;
        if (over_level < crest + 60.0f) for (const SeaState& sea : near.seas) prefetch_sampler(sea);
        near.present = over_level < crest + static_cast<float>(surf_shape(*world.get_read<Ocean>(near.entity)).bound()) + margin;
        if (near.present) near = ocean_at(world, clock.step, clock.hz);
    }
    if (!sample_surface_in(world, near, camera, seconds, 0, at) || !std::isfinite(at.height)) {
        // A dry lens needs the water outside its wall for the view through an opening.
        if (near.dry && near.dry->inland && near.dry->excludes(camera, camera.y, camera.y, true)) {
            near.present = false;
            near.dry.reset();
            if (sample_surface_in(world, near, camera, seconds, 0, at) && camera.y < at.height + margin)
                lens = {rn::WaterLens::DryVolume, at.surface.id(), at.height, {0, 0}, 0};
        }
        return lens;
    }
    // a surf over ground no height field holds is drawn once that ground was in view: the drawn height may differ by the whole surf
    if (near.surf && at.surface == ocean.entity) margin += static_cast<float>(surf_shape(*world.get_read<Ocean>(at.surface)).bound());
    else if (const Water* wa = near.surf ? world.get_read<Water>(at.surface) : nullptr; wa != nullptr) margin += static_cast<float>(surf_shape(*wa, near, at.height).bound());
    // the wake moves a lake's vertices, which the sampler does not know
    if (const Water* lake = waked ? world.get_read<Water>(at.surface) : nullptr; lake != nullptr && lake->kind != WaterKind::River) margin += kWakeHeightBound;
    const float over = camera.y - at.height;
    if (over > margin) return lens;
    lens = {over < -margin ? rn::WaterLens::Under : rn::WaterLens::AtSurface, at.surface.id(), at.height, {0, 0}, std::max(1.2f * reach, 0.5f)};
    if (at.normal.y > 0.2f) { lens.slope[0] = -at.normal.x / at.normal.y; lens.slope[1] = -at.normal.z / at.normal.y; }
    return lens;
}

// What this frame leaves out of the views a camera crosses between: a body near the camera keeps their materials, which a frame draws only
// after the one that made them, and the frame's first body asks their pipelines ahead
void WaterSource::keep_underwater(std::uint64_t id, rn::WaterSurfaceProperties look, const rn::ProceduralDraw& surface, const schema::Vec3& camera, const rn::RenderSettings& settings, std::vector<rn::ProceduralDraw>& out) {
    if (lens_.at == rn::WaterLens::AtSurface && lens_.body == id) return;
    constexpr float kNear = 20;  // metres a camera does not move in a frame
    const bool near = camera.x > surface.bounds_min.x - kNear && camera.x < surface.bounds_max.x + kNear && camera.y > surface.bounds_min.y - kNear && camera.y < surface.bounds_max.y + kNear &&
                      camera.z > surface.bounds_min.z - kNear && camera.z < surface.bounds_max.z + kNear;
    // a body whose views were never ready asks for them wherever it is, so a jump into it finds them made
    const bool unready = !views_ready({rn::WaterLens::AtSurface, id}, settings) || (waits_ && id == waiting_);
    if (!near && kept_ && !unready) {
        // made once, they stay while the body draws
        for (std::uint64_t v = 1; v < 4; ++v) if (const auto it = materials_.find(id ^ (std::uint64_t{0x5530} + v) << 48); it != materials_.end()) it->second.used = renderer_.frame_index();
        return;
    }
    const bool drawn = lens_.at != rn::WaterLens::Air && lens_.body == id;
    const auto ahead = [&](rn::WaterView v) {
        rn::ProceduralDraw d = surface;
        if (v != rn::WaterView::Surface) d.material = view_material(id, look, v);
        if (v == rn::WaterView::Medium || v == rn::WaterView::Line) d.mesh = cover_.mesh;
        d.ahead = true;
        if ((!kept_ || unready) && d.material != 0xFFFFFFFFu) out.push_back(d);
    };
    if (drawn) ahead(rn::WaterView::Surface);
    else ahead(rn::WaterView::Medium);
    if (sides(id, settings) == Sides::Above) ahead(rn::WaterView::Below);
    ahead(rn::WaterView::Line);
    kept_ = true;
}

// The draws of the body the camera is in: the medium in front of the opaques, its surface from below, the line across the lens
void WaterSource::draw_underwater(std::uint64_t id, rn::WaterSurfaceProperties look, const rn::ProceduralDraw& surface, const schema::Vec3& camera, const rn::RenderSettings& settings, std::vector<rn::ProceduralDraw>& out) {
    if (!inside_capable()) return;
    if (cover_.mesh == 0) {
        GridGeometry g;
        const float corner[3][2] = {{-1, -1}, {3, -1}, {-1, 3}};
        for (const auto& c : corner) {
            rn::GpuVertex v{};
            v.px = c[0]; v.py = c[1]; v.ny = 1; v.u1 = 2;
            g.vertices.push_back(v);
        }
        g.indices = {0, 1, 2};
        upload(g, cover_.mesh, cover_.vb, cover_.ib, cover_.index_type, cover_.indices, "water/cover");
    }
    keep_underwater(id, look, surface, camera, settings, out);
    const auto add = [&](rn::WaterView v, rn::ProceduralDraw d) {
        d.material = view_material(id, look, v);
        if (d.material == 0xFFFFFFFFu) return;
        out.push_back(d);
        ++under_draws_;
    };
    if (sides(id, settings) != Sides::Above) add(rn::WaterView::Below, surface);
    if (lens_.at == rn::WaterLens::Air || lens_.body != id) return;
    // the daylight fades with the depth at a fraction of the extinction along the view: the light comes from the whole sky
    constexpr float kLightLoss = 0.16f;
    rn::UnderwaterFrame& u = frame_.under;
    u.lens = lens_.at;
    const float clarity = std::max(look.clarity, 0.1f);
    const float extinction[3] = {2.2f / clarity, 0.8f / clarity, 0.55f / clarity};  // the surface's (water.slang)
    const float deep[3] = {look.deep_color.r, look.deep_color.g, look.deep_color.b}, scatter[3] = {look.scatter_color.r, look.scatter_color.g, look.scatter_color.b};
    for (int c = 0; c < 3; ++c) { u.extinction[c] = extinction[c]; u.glow[c] = deep[c]; u.scatter[c] = scatter[c] * look.scatter; }
    u.light_loss = kLightLoss;
    u.height = lens_.height;
    u.slope[0] = lens_.slope[0]; u.slope[1] = lens_.slope[1];
    rn::ProceduralDraw cover = surface;
    cover.mesh = cover_.mesh;
    cover.index_count = 0;
    cover.place = nullptr;
    cover.flags = 0;
    cover.bounds_min = {camera.x - 1, camera.y - 1, camera.z - 1};
    cover.bounds_max = {camera.x + 1, camera.y + 1, camera.z + 1};
    add(rn::WaterView::Medium, cover);
    if (lens_.at == rn::WaterLens::AtSurface) add(rn::WaterView::Line, cover);
}

void WaterSource::collect_waves(ecs::World& world, const OceanBinding& ocean, const Ocean* oc, const core::Vec3d& world_cam, const SeaState& state, const SeaState& next, double wave_seconds) {
    const TierShape& shape = shape_of(static_cast<OceanTier>(tier_));
    // the tier sizes the smallest cascade; the two large ones are the ocean's sampled sea, or Low's tables for lakes and rivers alone
    const std::uint32_t large = oc != nullptr ? kReferenceSize : shape_of(OceanTier::Low).size;
    // the zone seas (manual 37, "The sea in weather zones"): a set per sea state whose zone reaches into the drawn range, made on a job
    // and evolving from the pre-roll before it does and kept to twice that; a sea farther out evolves nothing
    const double reach = oc != nullptr ? std::max(100.0, static_cast<double>(oc->render_distance)) : 0.0;
    const double pre_roll = std::max(kPreRollMetres, kPreRollShare * reach);
    std::vector<double> near_sea(ocean.seas.size(), 1e300);
    for (std::size_t i = 0; oc != nullptr && i < ocean.zones.size(); ++i) {
        const double d = weather::zone_distance(ocean.zones[i], world_cam.x, static_cast<double>(ocean.level) + ocean.scene_zero.y, world_cam.z);
        near_sea[ocean.zone_sea[i]] = std::min(near_sea[ocean.zone_sea[i]], d);
    }
    ensure_tables(seas_[0], large, shape.size);
    const auto key_of = [&](const SeaState& st) { return fingerprint(st) ^ (std::uint64_t{large_} << 48) ^ (std::uint64_t{small_} << 32); };
    std::vector<std::uint32_t> slot_of(ocean.seas.size(), 0);
    bool used[kMaxSeas] = {true};
    // a slot keeps its sea (made or being made) while a zone of it is within twice the pre-roll; a sea new to the pre-roll takes a free slot
    for (std::size_t s = 1; s < ocean.seas.size(); ++s) {
        if (near_sea[s] > reach + 2.0 * pre_roll) continue;
        const std::uint64_t key = key_of(ocean.seas[s]);
        for (std::uint32_t k = 1; k < kMaxSeas; ++k) {
            const Sea& sea = seas_[k];
            if (used[k] || !((sea.live && sea.key == key) || (sea.build != nullptr && sea.build->key == key))) continue;
            slot_of[s] = k;
            used[k] = true;
            break;
        }
    }
    for (std::size_t s = 1; s < ocean.seas.size(); ++s) {
        if (slot_of[s] != 0 || near_sea[s] > reach + pre_roll) continue;
        std::uint32_t free = 0;
        // a live slot no sea keeps takes the new sea into its tables (a zone's transition stepping to its next sea state), then an idle one
        for (std::uint32_t k = 1; k < kMaxSeas && free == 0; ++k) if (!used[k] && seas_[k].live) free = k;
        for (std::uint32_t k = 1; k < kMaxSeas && free == 0; ++k) if (!used[k] && seas_[k].build == nullptr) free = k;
        for (std::uint32_t k = 1; k < kMaxSeas && free == 0; ++k) if (!used[k]) free = k;
        if (free == 0) continue;
        slot_of[s] = free;
        used[free] = true;
    }
    const double epoch = std::floor(wave_seconds / kEpochSeconds) * kEpochSeconds;
    zone_seas_ = 0;
    std::uint32_t sets = 0;
    for (std::uint32_t k = 0; k < kMaxSeas; ++k) {
        Sea& sea = seas_[k];
        if (!used[k]) { if (!sea.sets.empty() || sea.build != nullptr) release_sea(sea); sea.live = false; continue; }
        const SeaState* st = &state;
        double near = 0;
        for (std::size_t s = 1; k > 0 && s < ocean.seas.size(); ++s) if (slot_of[s] == k) { st = &ocean.seas[s]; near = near_sea[s]; }
        const std::uint64_t key = key_of(*st);
        if (k == 0 && key != sea.key) {
            ensure_tables(sea, large, shape.size);
            if (sea.build != nullptr && sea.build->key == key) {
                // the stair made ahead: its job is done (or this frame waits for it), its upload at its epoch
                jobs::wait(sea.build->done);
                finish_build(sea);
                ++sea_stairs_ahead_;
            } else {
                // the first frame, a jump of the weather or a tier's new sizes: made now, a build of another stair dropped unfinished
                sea.build.reset();
                upload_spectrum(sea, *st);
            }
            if (sea.key != 0) ++sea_stairs_;
            sea.key = key;
        } else if (key != sea.key) {
            if (k > 0 && !sea.live && near > reach + static_cast<double>(shape.spacing)) {
                // no zone of the sea reaches into the drawn grid yet: its spectra come from a job, and the slot evolves once they are made
                if (sea.build == nullptr || sea.build->key != key) start_build(sea, *st, key, epoch);
                if (!sea.build->done.done()) continue;
                ensure_tables(sea, large, shape.size);
                finish_build(sea);
                ++zone_sea_jobs_;
            } else if (sea.build != nullptr && sea.build->key == key) {
                // its zone shows before the job is done: this frame waits for it
                jobs::wait(sea.build->done);
                ensure_tables(sea, large, shape.size);
                finish_build(sea);
                ++zone_sea_jobs_;
            } else {
                // the world's sea, a zone sea already drawn (a transition's next stair) or one whose zone shows this frame: made now
                if (sea.build != nullptr) release_sea(sea);
                ensure_tables(sea, large, shape.size);
                upload_spectrum(sea, *st);
                sea.key = key;
            }
            if (k > 0) ++zone_sea_builds_;
        }
        if (k == 0 && !(next == state) && jobs::worker_count() > 1) {
            // the next stair's spectra and their upload at this epoch on a job; one done for an earlier epoch is turned again
            const std::uint64_t next_key = key_of(next);
            const bool idle = sea.build == nullptr || sea.build->done.done();
            if (idle && (sea.build == nullptr || sea.build->key != next_key)) start_build(sea, next, next_key, epoch);
            else if (idle && sea.build->epoch != epoch) start_turn(sea, epoch);
        }
        for (Tables& t : sea.sets) if (epoch != t.epoch) upload_epoch(t, epoch);
        sea.live = true;
        if (k > 0) { ++zone_seas_; sets = k; }
    }
    // with workers beside the frame's thread the next epoch's uploads are made before the frame that needs them
    if (jobs::worker_count() > 1) turn_ahead(epoch + kEpochSeconds);
    waves_ = true;
    time_ = wave_seconds;
    evolve_time_ = static_cast<float>(wave_seconds - epoch);
    frame_.cascades = kCascades;
    frame_.size = large_;
    frame_.small_size = small_;
    for (std::uint32_t c = 0; c < kCascades; ++c) { frame_.displacement[c] = seas_[0].displacement[c].index; frame_.derivatives[c] = seas_[0].derivatives[c].index; frame_.tiles[c] = state.tiles[c]; frame_.slope_variance[c] = seas_[0].slope_variance[c]; }
    if (zone_seas_ > 0) {
        frame_.sea_sets = sets;
        for (std::uint32_t k = 1; k <= sets; ++k)
            for (std::uint32_t c = 0; c < kCascades; ++c) { frame_.sea_displacement[k - 1][c] = seas_[k].displacement[c].index; frame_.sea_derivatives[k - 1][c] = seas_[k].derivatives[c].index; }
        // the zones reaching into the drawn grid (its centre snaps by up to a spacing) in blending order, each reading its sea's slot (0:
        // the world's sea); with none the shaders take the world's path, so a set evolving ahead of its zone changes no bit
        std::size_t reached = 0;
        for (const std::size_t i : weather::zones_in_reach_world(ocean.zones, {world_cam.x, static_cast<double>(ocean.level) + ocean.scene_zero.y, world_cam.z}, reach + static_cast<double>(shape.spacing), rn::kWeatherZones, &reached)) {
            float record[weather::kZoneRecordFloats];
            const std::uint32_t slot = slot_of[ocean.zone_sea[i]];
            weather::zone_record(ocean.zones[i], static_cast<float>(seas_[slot].live ? slot : 0u), record);
            std::memcpy(&frame_.zones[frame_.zone_count++], record, sizeof record);
        }
        if (reached > rn::kWeatherZones) warn_records(world, reached);
    }
    frame_.sampler = renderer_.device().bindless_index(wave_sampler_);
}

void WaterSource::collect(rn::Renderer& rnd, const rn::ProceduralView& view, std::vector<rn::ProceduralDraw>& out) {
    JAGE_PROFILE_ZONE("water.render.collect", "water");
    auto banks = std::move(frame_.banks);
    banks.clear();
    frame_ = rn::WaterFrame{};
    frame_.banks = std::move(banks);
    frame_.phase_origin[0] = static_cast<double>(rnd.render_origin().x);
    frame_.phase_origin[1] = static_cast<double>(rnd.render_origin().y);
    frame_.phase_origin[2] = static_cast<double>(rnd.render_origin().z);
    depth_draws_.clear();
    front_ = nullptr;
    waves_ = false;
    drawn_ = 0;
    fall_draws_ = falls_seen_ = 0;
    under_draws_ = lens_passes_ = 0;
    flow_fields_ = 0;
    wake_patches_ = wake_patch_vertices_ = 0;
    for (auto& [texture, last] : retired_flows_) {
        const auto index = static_cast<std::int32_t>(renderer_.device().bindless_index(texture));
        for (const auto& [key, m] : materials_) {
            if (!m.shown) continue;
            if (m.shown->flow_field == index || m.shown->ripple_map == index) { last = renderer_.frame_index(); break; }
        }
    }
    std::erase_if(retired_flows_, [&](const auto& rt) { if (renderer_.frame_index() - rt.second < 4) return false; renderer_.device().destroy(rt.first); return true; });
    std::erase_if(retired_dry_, [&](const auto& rt) { if (renderer_.frame_index() - rt.second < 4) return false; renderer_.device().destroy(rt.first); return true; });
    dry_.reset();
    dry_drawn_ = false;
    lens_ = {};
    ecs::World& world = view.world;
    const bool moves = view.settings.effects.motion;  // a view without moving water draws it at second 0
    const double seconds = moves ? weather::render_seconds(view.settings) : 0.0;
    // the water clock of lakes and rivers (manual 37, "The water clock"): the game's seconds when it set them
    double surface = 0;
    const bool timed = moves && surface_time(world, surface);
    // the ripples' own evolution: its own seconds when set, else the surface time's, else the presentation clock's
    double evolution = 0;
    const bool evolving = moves && surface_evolution_time(world, evolution);
    auto weather_time = weather::render_clock(view.settings);
    if (!moves) weather_time.step = 0;
    const OceanBinding ocean = ocean_at(world, weather_time.step, weather_time.hz, false);
    const core::Vec3d world_origin = rnd.world_origin_double();
    const core::Vec3d phase_origin = surface_phase_position(ocean, {world_origin.x, 0, world_origin.z});
    frame_.phase_origin[0] = phase_origin.x;
    frame_.phase_origin[1] = phase_origin.y;
    frame_.phase_origin[2] = phase_origin.z;
    for (int row = 0; row < 3; ++row)
        for (int column = 0; column < 3; ++column) frame_.phase_rotation[row][column] = static_cast<float>(ocean.phase_rotation.m[row * 3 + column]);
    frame_.phase_rotation[0][3] = static_cast<float>(ocean.phase_height.x);
    frame_.phase_rotation[1][3] = rnd.render_origin().y;
    frame_.phase_rotation[2][3] = static_cast<float>(ocean.phase_height.z);
    const auto index = detail::indexed_bodies(world, true);
    if (neighbours_.owner != index) neighbours_ = {};
    const schema::Vec3 origin = rnd.render_origin();
    const schema::Vec3 camera{view.camera.world.m[12] + origin.x, view.camera.world.m[13] + origin.y, view.camera.world.m[14] + origin.z};
    struct RiverHere { const detail::RiverBox* box; bool draw; };
    std::vector<RiverHere> rivers;
    if (!index->rivers.empty()) {
        JAGE_PROFILE_ZONE("water.render.river_views", "water");
        const auto frustum = rn::Frustum::from(view.cull_projection * view.view);
        // Prepare in all directions out to at least the far corners, even before a half turn.
        constexpr float kRiverPrepareMetres = 1500;
        const float far = view.camera.camera.far_plane;
        const float span = view.camera.camera.orthographic ? 1.0f : far;
        const float x = span / view.cull_projection.m[0], y = span / view.cull_projection.m[5];
        const float prepare = std::max(kRiverPrepareMetres, std::sqrt(far * far + x * x + y * y));
        for (const auto& box : index->rivers) {
            const bool draw = !view.settings.frustum_culling || view.settings.freeze_culling ||
                frustum.intersects_box({box.lo.x - origin.x, box.lo.y - origin.y, box.lo.z - origin.z},
                                       {box.hi.x - origin.x, box.hi.y - origin.y, box.hi.z - origin.z});
            if (!draw && (box.lo.x > camera.x + prepare || box.hi.x < camera.x - prepare ||
                          box.lo.z > camera.z + prepare || box.hi.z < camera.z - prepare ||
                          box.lo.y > camera.y + prepare || box.hi.y < camera.y - prepare)) continue;
            const auto e = index->rows[box.row].entity;
            if (!world.enabled(e) || rnd.is_entity_held(world.id(), e.id())) continue;
            if (!draw) {
                const auto it = bodies_.find(e.id());
                if (it != bodies_.end() && it->second.prepared.lock() == index) {
                    const auto now = rnd.frame_index();
                    it->second.used = now;
                    if (auto m = materials_.find(e.id()); m != materials_.end()) m->second.used = now;
                    if (auto f = flows_.find(e.id()); f != flows_.end()) f->second.used = now;
                    continue;
                }
            }
            rivers.push_back({&box, draw});
        }
    }
    if ((!ocean.present && index->lakes.empty() && rivers.empty()) || ocean.refused) {
        if (!build_.pending()) wake_.collect({}, {0, 0, 0}, {0, 0, -1}, 0, rn::Mat4{}, world_origin, wake_tier(), frame_);
        release_unused();
        rnd.set_water_frame(frame_);
        return;
    }
    const bool waves_ready = built();
    frame_.programs_pending = !waves_ready && (!build_.done() || ready_);
    const core::Vec3d world_cam{static_cast<double>(view.camera.world.m[12]) + world_origin.x, static_cast<double>(view.camera.world.m[13]) + world_origin.y,
                                static_cast<double>(view.camera.world.m[14]) + world_origin.z};
    // the sea the cascades evolve: the ocean's, or a calm one in the weather's wind for the ripples of lakes and rivers
    const Ocean* oc = ocean.present ? world.get_read<Ocean>(ocean.entity) : nullptr;
    Ocean calm;
    calm.preset = OceanPreset::Calm;
    const weather::Weather* we = weather::find_weather(world);
    SeaState state = oc != nullptr ? ocean.state : we != nullptr ? sea_state(calm, weather::resolve_quantized(*we, weather_time.step, weather_time.hz)) : sea_state(calm);
    // the world sea's next stair on the weather's staircase: made on a job while this one draws
    SeaState next = state;
    if (we != nullptr && (oc == nullptr || oc->weather == WeatherLink::Follow)) {
        const weather::Stairs st = weather::resolve_stairs(*we, weather_time.step, weather_time.hz);
        const Ocean& o = oc != nullptr ? *oc : calm;
        next = sea_state(o, st.upper);
        if (next == state) next = sea_state(o, st.ahead[0]);
    }
    // this frame's wake tracks: with them, or with a field the last frame bound, the water draws the variant that reads the field
    const bool between = moves && !timed && !view.settings.fixed_frames && view.settings.sim_base_hz && weather_time.step && view.settings.sim_alpha < 1;
    const double behind = between ? (1 - std::max(0.0, view.settings.sim_alpha)) / static_cast<double>(weather_time.hz) : 0;
    const std::vector<WakeTrack> tracks = picture_wakes(world, behind);
    waking_ = !tracks.empty() || wake_bound_;
    // the water and weather tier (manual 37, "Quality tiers and the sampled sea"): Ocean.tier, then Weather.tier, then the profile's
    rn::WaterWeatherTier own = rn::WaterWeatherTier::Auto;
    const auto ocean_tier = view.settings.quality_ocean_tier != 255 ? static_cast<OceanTier>(view.settings.quality_ocean_tier) : oc != nullptr ? oc->tier : OceanTier::Auto;
    if (oc != nullptr && ocean_tier != OceanTier::Auto) own = static_cast<rn::WaterWeatherTier>(ocean_tier);
    else if (view.settings.quality_weather_tier != 255) own = static_cast<rn::WaterWeatherTier>(view.settings.quality_weather_tier);
    else if (we != nullptr) own = static_cast<rn::WaterWeatherTier>(we->tier);
    tier_ = rn::resolve_water_weather_tier(own, view.settings);
    // the surface detail (manual 37, "Surface detail"): the profile's key, else low at tier Low and full above it
    detail_ = rn::resolve_water_surface_detail(tier_, view.settings);
    const OceanTier tier = static_cast<OceanTier>(tier_);
    const TierShape& shape = shape_of(tier);
    // lakes and rivers alone keep their short waves above Low
    if (oc == nullptr && tier != OceanTier::Low) state.detail = next.detail = 1;
    // the cascades run on the ocean's clock; lakes and rivers alone evolve theirs on the water clock, so a paused replay holds them
    const double wave_seconds = oc == nullptr && (timed || evolving) ? std::max(0.0, evolving ? evolution : surface) : seconds;
    if (waves_ready) collect_waves(world, ocean, oc, world_cam, state, next, wave_seconds);
    flow_time_ = timed ? surface : seconds;
    flow_moves_ = moves;
    frame_.surface_time_set = timed;
    frame_.flow_time = flow_time_;
    {
        // a clock that jumped or a camera's first frame leaves the water's step out
        const std::uint32_t now = renderer_.frame_index();
        const auto [it, first] = clocks_.try_emplace(view.camera.entity);
        Clock& last = it->second;
        const bool known = !first && last.world == world.id() && now - last.used < 8;
        if (view.settings.reference_offset || (known && last.used == now && last.seconds == flow_time_)) {
            frame_.flow_step = known ? last.delta : 0.0f;
        } else {
            const double step = flow_time_ - last.seconds;
            frame_.flow_step = known && step > 0 && step < 0.25 ? static_cast<float>(step) : 0.0f;
            last = {flow_time_, world.id(), now, frame_.flow_step};
        }
        std::erase_if(clocks_, [now](const auto& kv) { return now - kv.second.used > 120; });
    }
    frame_.tier = static_cast<std::uint32_t>(tier_);
    frame_.surface_detail = static_cast<std::uint32_t>(detail_);
    frame_.choppiness = state.choppiness;
    // whitecaps where the surface compresses below this Jacobian: a windier sea's wider spread alone raises their share (manual 37)
    frame_.foam_bias = 0.8f;
    const float wd = state.wind_direction * 3.14159265f / 180.0f;
    frame_.wind[0] = std::sin(wd);
    frame_.wind[1] = std::cos(wd);
    frame_.wind_speed = state.wind_speed;
    frame_.level = ocean.level;
    frame_.render_distance = oc != nullptr ? std::max(100.0f, oc->render_distance) : 0.0f;
    std::vector<SurfPick> surf_bodies;
    const float drying = detail::bank_drying(world, we, weather_time);
    const float waves = growth_law_wave_height(state);
    const float ripples = std::min(0.06f, 0.05f * waves);
    // a wake source within the fine level's half extent of the camera: lakes take the wake's height in the tier's patch about the camera
    bool patched = false;
    const WakeShape wake_shape_now = wake_shape(static_cast<OceanTier>(wake_tier()));
    if (waves_ready && wake_.heights()) {
        const double wake_reach = 0.5 * static_cast<double>(wake_shape_now.fine.extent);
        for (const WakeTrack& tr : tracks)
            for (const WakeSample& ws : tr.samples) patched = patched || std::max(std::fabs(ws.x - world_cam.x), std::fabs(ws.z - world_cam.z)) <= wake_reach;
    }
    // where the lens is (manual 37, "Underwater"): out of the water nothing of it draws; its pre-pass is made ahead
    const bool inside = waves_ready && inside_capable();
    if (inside) lens_ = find_lens(world, ocean, view, camera, weather_time, wave_seconds, patched);
    const bool below_ocean = oc && (waves_ready ? lens_.at == rn::WaterLens::Under && lens_.body == ocean.entity.id()
                                                : inside_capable() && !view.camera.camera.orthographic && camera.y < ocean.level);
    kept_ = false;
    if (inside && !sided_build_.ready(renderer_.device(), [this] { (void)ensure_sided(); }) && lens_.at != rn::WaterLens::Air) {
        frame_.programs_pending = sided_build_.pending();
        ++early_frames_;
    }
    if (!sided_build_.done() || !sided_forms_.ready) lens_ = {};
    waits_ = lens_.at != rn::WaterLens::Air && !views_ready(lens_, view.settings);
    waiting_ = lens_.body;
    if (waits_) { lens_ = {}; ++early_frames_; }
    if (waves_ready && ocean.dry && (oc || ocean.dry->inland)) {
        dry_ = ocean.dry;
        dry_drawn_ = dry_in_view(*dry_, view, camera, ocean.level);
        const bool ready = dry_build_.ready(renderer_.device(), [this] { (void)ensure_dry(); });
        if (dry_drawn_ && !ready && !dry_build_.done()) {
            ++early_frames_;
            dry_drawn_ = false;
            frame_.programs_pending = true;
        }
        dry_drawn_ = dry_drawn_ && dry_build_.done() && dry_forms_.ready;
        if (dry_drawn_) upload_dry(*dry_);
    }
    // the ocean grid around the camera
    if (oc != nullptr) {
        const std::uint32_t ti = tier == OceanTier::Low ? 0u : tier == OceanTier::Medium ? 1u : 2u;
        Grid& grid = grids_[ti];
        if (grid.mesh == 0 || grid.radius != frame_.render_distance) {
            upload(ocean_grid(ocean_grid_shape(tier, frame_.render_distance)), grid.mesh, grid.vb, grid.ib, grid.index_type, grid.indices, "water/ocean-grid");
            grid.radius = frame_.render_distance;
            grid.spacing = shape.spacing;
        }
        frame_.grid_snap = grid.spacing;
        rn::WaterSurfaceProperties look;
        variant_look(look);
        look.kind = rn::WaterSurfaceKind::Ocean;
        look.deep_color = oc->deep_color;
        look.scatter_color = oc->scatter_color;
        look.roughness = oc->roughness;
        look.clarity = oc->clarity;
        look.foam = oc->foam;
        surf_look(*oc, shore_capable(), look);
        under_look(*oc, inside_capable(), look);
        add_surf_body(surf_bodies, ocean.entity.id(), look, exposure_ref(*oc), ocean.level, {-1e30, -1e30, 1e30, 1e30}, camera);
        if (sea_mark_id_ != ocean.entity.id()) { sea_marks_ = {}; sea_mark_id_ = ocean.entity.id(); }
        sea_marks_.update(world.id(), seconds, ocean.scene_zero.y + static_cast<double>(ocean.level), drying);
        auto& sea_bank = frame_.banks.emplace_back();
        sea_bank.hi[3] = -1;
        sea_bank.hi[1] = sea_bank.lo[1] = ocean.level - rnd.render_origin().y;
        sea_bank.lo[3] = detail::bank_height(0.25f * waves, 0);
        sea_marks_.write(sea_bank);
        detail::bank_frame_key(frame_.banks_key, ~std::uint64_t{0}, {0, sea_bank.hi[1], 0}, sea_bank);
        const std::uint32_t mat = surface_material(ocean.entity.id(), look);
        if (mat != 0xFFFFFFFFu) {
            const float d = frame_.render_distance;
            rn::ProceduralDraw dr;
            dr.mesh = grid.mesh;
            dr.material = mat;
            dr.bounds_min = {camera.x - d, ocean.level - 40, camera.z - d};
            dr.bounds_max = {camera.x + d, ocean.level + 40, camera.z + d};
            dr.layers = 1;
            dr.entity = ocean.entity.id();
            draw_underwater(dr.entity, look, dr, camera, view.settings, out);
            if (below_ocean && lens_.at == rn::WaterLens::Air) dr.flags |= rn::kInstanceWaterWindow;
            if (sides(dr.entity, view.settings) != Sides::Below) out.push_back(dr);
            if (waves_ready && told_apart(dr.entity, view.settings)) depth_draw(grid.vb, grid.ib, grid.index_type, grid.indices, 1, look, sides(dr.entity, view.settings) == Sides::Below);
            ++drawn_;
        }
    }
    // the tier's patch mesh is made with the first wake anywhere in the world, before a camera is near one
    const float patch_radius = wake_shape_now.patch;
    PatchMesh& patch_mesh = patches_[static_cast<std::size_t>(wake_tier()) % std::size(patches_)];
    if (waves_ready && !tracks.empty() && wake_.heights() && patch_radius > 0 && patch_mesh.mesh == 0) {
        const detail::LakePatchMesh made = detail::lake_patch_mesh(patch_radius);
        upload(made.mesh, patch_mesh.mesh, patch_mesh.vb, patch_mesh.ib, patch_mesh.index_type, patch_mesh.indices, "water/lake-patch");
        patch_mesh.levels = made.levels;
        patch_mesh.vertices = made.patch_vertices;
        ++wake_patch_builds_;
    }
    places_.clear();
    // lakes with their own look and drift
    std::vector<LakeHere> lakes;
    for (const auto i : index->lakes) {
        const auto& lake = index->rows[i];
        const std::uint64_t id = lake.entity.id();
        if (renderer_.is_entity_held(world.id(), id)) continue;
        const auto& outline = lake.outline;
        if (outline && !outline->error.empty()) continue;
        const Water& wa = lake.water;
        const scene::Transform& t = lake.transform;
        const std::uint32_t now = renderer_.frame_index();
        Body& b = bodies_[id];
        b.used = now;
        std::uint64_t h = core::xxh64(&t, sizeof t, 0x1A4E);
        h = core::xxh64(&wa.size, sizeof wa.size, h);
        if (outline) h = core::hash_combine(h, outline->key);
        std::uint32_t limit = 0;
        const bool surfed = wa.surf_height > 0 && std::isfinite(wa.surf_height) && shore_capable();
        if (surfed && t.rotation.x == 0 && t.rotation.z == 0 &&
            t.scale.x > 0 && t.scale.z > 0 && wa.size.x > 0 && wa.size.z > 0) {
            limit = tier_ == rn::WaterWeatherTier::Low ? 80u : tier_ == rn::WaterWeatherTier::Medium ? 128u : 192u;
        }
        h = core::xxh64(&limit, sizeof limit, h);
        const auto bank_flow = detail::bank_flow_key(lake.flow, wa.flow);
        const bool reshape = b.mesh == 0 || b.key != h;
        if (reshape || bank_flow != b.bank_flow) {
            b.bank_flow = bank_flow;
            const auto drift = scene::Mat4::rotation(t.rotation).transform_point({wa.flow.x, 0, wa.flow.y});
            if (outline) {
                detail::outline_banks(b.banks, t, wa, *outline, drift, lake.flow.data ? &lake : nullptr);
            } else if (lake.flow.data) {
                auto grid = lake_surface(t, wa, 0);
                for (auto& vertex : grid.vertices) { vertex.tx = drift.x; vertex.tz = drift.z; }
                b.banks.clear();
                detail::bank_reach(b.banks, grid, grid.indices, &lake);
            } else {
                detail::bank_lake(b.banks, lake_surface(t, wa, 0));
            }
            b.banks_key = detail::bank_key(b.banks);
        }
        if (reshape) {
            const GridGeometry g = outline ? detail::outlined_surface(t, wa, *outline, limit) : lake_surface(t, wa, limit);
            upload(g, b.mesh, b.vb, b.ib, b.index_type, b.indices, "water/lake");
            b.lo = {1e30f, 1e30f, 1e30f};
            b.hi = {-1e30f, -1e30f, -1e30f};
            for (const rn::GpuVertex& gv : g.vertices) {
                b.lo = {std::min(b.lo.x, gv.px), std::min(b.lo.y, gv.py), std::min(b.lo.z, gv.pz)};
                b.hi = {std::max(b.hi.x, gv.px), std::max(b.hi.y, gv.py), std::max(b.hi.z, gv.pz)};
            }
            b.key = h;
        }
        // near a wake the tier's patch mesh, placed about this view's camera, draws the lake. A surf grid takes none: it moves its own vertices
        detail::LakePatch lp;
        const bool low = std::fabs(static_cast<double>(camera.y) - static_cast<double>(b.hi.y)) <= static_cast<double>(kPatchHeight) * static_cast<double>(patch_radius);
        const bool placed = !outline && patched && low && !surfed && patch_mesh.mesh != 0 && detail::lake_patch(t, wa, static_cast<double>(camera.x), static_cast<double>(camera.z), patch_radius, lp);
        const std::uint32_t indices = placed ? detail::lake_patch_indices(patch_mesh.levels, lp) : b.indices;
        if (placed) { ++wake_patches_; wake_patch_vertices_ += patch_mesh.vertices; }
        rn::WaterSurfaceProperties look;
        variant_look(look);
        look.kind = rn::WaterSurfaceKind::Lake;
        look.deep_color = wa.deep_color;
        look.shallow_color = wa.shallow_color;
        look.scatter_color = wa.scatter_color;
        look.scatter = wa.scatter;
        look.clarity = wa.clarity;
        look.roughness = wa.roughness;
        look.foam = wa.foam;
        const scene::Mat4 rot = scene::Mat4::rotation(t.rotation);
        const schema::Vec3 drift = rot.transform_point({wa.flow.x, 0, wa.flow.y});
        look.flow = {drift.x, drift.z};
        look.flow_cycle = wa.flow_cycle;
        b.marks.update(world.id(), flow_time_, ocean.scene_zero.y + static_cast<double>(b.hi.y), drying);
        const float wet_height = detail::bank_height(ripples * std::clamp(wa.ripple_strength, 0.0f, 4.0f), lake.flow.data ? 0.0f : std::hypot(drift.x, drift.z));
        detail::append_banks(frame_, b.banks, b.banks_key, b.marks, rnd.render_origin(), wet_height);
        flow_look(id, world, lake.entity, wa, look, &lake.flow);
        drift_look(world.id(), id, {look.flow.x * look.flow_speed, look.flow.y * look.flow_speed}, look.flow_field != 0, look);
        look.ripple_half = {std::fabs(wa.size.x) / 2, std::fabs(wa.size.z) / 2};
        look.ripple_edge = std::clamp(wa.ripple_edge, 0.0f, std::min(look.ripple_half.x, look.ripple_half.y));
        if (!outline && look.ripple_edge > 0 && detail::own_ripples(wa)) {
            look.ripple_sides = kept_sides(world, lake.entity, neighbours_, b.ripples);
            keep_river_map(world, lake.entity, neighbours_, look.ripple_edge, b);
            if (b.map.texture.index != 0) { look.ripple_map = static_cast<std::int32_t>(b.map.texture.index); look.ripple_part = b.map.range; }
        }
        surf_look(wa, shore_capable(), look);
        under_look(wa, inside_capable(), look);
        const schema::Quat& turn = t.rotation;
        lakes.push_back({id, h, t.position, {std::fabs(wa.size.x * t.scale.x) / 2, wa.size.y * t.scale.y / 2, std::fabs(wa.size.z * t.scale.z) / 2},
                         b.lo, b.hi, scene::Mat4::rotation({-turn.x, -turn.y, -turn.z, turn.w}), look, outline});
        {
            const double r = static_cast<double>(std::isfinite(wa.surf_reach) ? std::clamp(wa.surf_reach, 0.0f, 200.0f) : 8.0f);
            const double lo_x = static_cast<double>(b.lo.x), lo_z = static_cast<double>(b.lo.z), hi_x = static_cast<double>(b.hi.x), hi_z = static_cast<double>(b.hi.z);
            add_surf_body(surf_bodies, id, look, exposure_ref(wa), b.hi.y, {lo_x - r, lo_z - r, hi_x + r, hi_z + r}, camera);
        }
        const std::uint32_t mat = surface_material(id, look);
        if (mat == 0xFFFFFFFFu) continue;
        rn::ProceduralDraw dr;
        dr.mesh = placed ? patch_mesh.mesh : b.mesh;
        dr.material = mat;
        const float pad = std::max(kWakeHeightBound, look.surf_height);
        dr.bounds_min = {b.lo.x, b.lo.y - pad, b.lo.z};
        dr.bounds_max = {b.hi.x, b.hi.y + pad, b.hi.z};
        dr.layers = 1;
        dr.entity = id;
        if (placed) {
            rn::ProceduralPlace& at = places_.emplace_back();
            at.world = rn::Mat4{{lp.x.x, lp.x.y, lp.x.z, 0, lp.up.x, lp.up.y, lp.up.z, 0, lp.z.x, lp.z.y, lp.z.z, 0, lp.centre.x, lp.centre.y, lp.centre.z, 1}};
            at.words = rn::Mat4{{lp.sides[0], lp.sides[1], lp.sides[2], lp.sides[3], lp.uv[0], lp.uv[1], lp.uv[2], lp.uv[3], lp.radius, 0, 0, 0, 0, 0, 0, 0}};
            dr.place = &at;
            dr.index_count = indices;
            dr.flags = rn::kInstanceWaterPatch;
        }
        draw_underwater(id, look, dr, camera, view.settings, out);
        if (sides(id, view.settings) != Sides::Below) out.push_back(dr);
        if (waves_ready && told_apart(id, view.settings)) depth_draw(placed ? patch_mesh.vb : b.vb, placed ? patch_mesh.ib : b.ib, placed ? patch_mesh.index_type : b.index_type, indices, 0, look, sides(id, view.settings) == Sides::Below, placed ? &lp : nullptr);
        ++drawn_;
    }
    // rivers: their sweep's ribbon, the flow along V
    for (const auto& here : rivers) {
        const auto& row = index->rows[here.box->row];
        const auto e = row.entity;
        const auto& falls = row.falls;
        const auto& wa = row.water;
        const auto& t = row.transform;
        const auto* ribbon = world.get_read<spline::SplineSweep>(e);
        if (!ribbon || !world.has<spline::Spline>(e)) continue;
        const spline::SplineSweep& sweep = *ribbon;
        Body& b = bodies_[e.id()];
        b.used = renderer_.frame_index();
        const auto h = here.box->mesh;
        const auto bank_flow = detail::bank_flow_key(row.flow, {wa.flow_speed, 0});
        // its points hold how far the lakes its banks meet are: a lake that moves beside it makes them anew
        const float edge = std::isfinite(wa.ripple_edge) ? std::clamp(wa.ripple_edge, 0.0f, 1000.0f) : 0.0f;
        std::vector<const LakeHere*> by;
        const auto key = [&] {
            std::uint64_t k = h;
            by.clear();
            for (const LakeHere& l : lakes) {
                if (!(edge > 0) || !beside(l, b.lo, b.hi)) continue;
                by.push_back(&l);
                const std::uint64_t part[3] = {l.id, l.place, std::bit_cast<std::uint32_t>(edge)};
                k = core::xxh64(part, sizeof part, k);
            }
            return k;
        };
        const bool reshape = b.mesh == 0 || b.key != key();
        if (reshape || bank_flow != b.bank_flow) {
            b.bank_flow = bank_flow;
            // the baked sheet, or the ribbon of its sweep; with falls one reach between each two of them
            std::vector<GridGeometry> parts;
            std::vector<std::uint32_t> across;
            if (row.sheet.data) {
                parts.push_back(river_sheet(row.sheet, falls.get(), t));
                across.push_back(2);
            } else if (falls == nullptr) {
                if (const auto mesh = spline::sweep_of(world, e)) {
                    parts.push_back(river_surface(t, *mesh, sweep.u_scale, sweep.v_scale));
                    across.push_back(mesh->ring_stride);
                }
            } else if (const spline::Curve* curve = spline::curve_of(world, e)) {
                const spline::SweepParams params = spline::sweep_params(sweep);
                for (const std::vector<spline::Frame>& frames : detail::river_reaches(*falls, t)) {
                    const spline::SweepMesh mesh = spline::sweep_rings(*curve, params, frames);
                    parts.push_back(river_surface(t, mesh, sweep.u_scale, sweep.v_scale));
                    across.push_back(mesh.ring_stride);
                }
            }
            schema::Vec3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
            for (const GridGeometry& part : parts) {
                for (const rn::GpuVertex& gv : part.vertices) {
                    lo = {std::min(lo.x, gv.px), std::min(lo.y, gv.py), std::min(lo.z, gv.pz)};
                    hi = {std::max(hi.x, gv.px), std::max(hi.y, gv.py), std::max(hi.z, gv.pz)};
                }
            }
            if (std::all_of(parts.begin(), parts.end(), [](const GridGeometry& p) { return p.indices.empty(); })) continue;
            b.lo = lo;
            b.hi = hi;
            b.key = key();
            b.lake = 0;
            GridGeometry g;
            for (std::size_t k = 0; k < parts.size(); ++k) {
                const std::uint64_t met = meet_banks(by, across[k], edge, parts[k]);
                if (b.lake == 0) b.lake = met;
                if (k == 0) { g = std::move(parts[k]); continue; }
                const auto first = static_cast<std::uint32_t>(g.vertices.size());
                g.vertices.insert(g.vertices.end(), parts[k].vertices.begin(), parts[k].vertices.end());
                for (const std::uint32_t i : parts[k].indices) g.indices.push_back(first + i);
            }
            b.banks.clear();
            detail::bank_reach(b.banks, g, g.indices, row.flow.data ? &row : nullptr);
            b.banks_key = detail::bank_key(b.banks);
            if (reshape) upload(g, b.mesh, b.vb, b.ib, b.index_type, b.indices, "water/river");
        }
        rn::WaterSurfaceProperties look;
        variant_look(look);
        look.kind = rn::WaterSurfaceKind::River;
        b.marks.update(world.id(), flow_time_, ocean.scene_zero.y + static_cast<double>(b.hi.y), drying);
        const float wet_height = detail::bank_height(ripples * std::clamp(wa.ripple_strength, 0.0f, 4.0f), row.flow.data ? 0.0f : wa.flow_speed);
        detail::append_banks(frame_, b.banks, b.banks_key, b.marks, rnd.render_origin(), wet_height);
        look.deep_color = wa.deep_color;
        look.shallow_color = wa.shallow_color;
        look.scatter_color = wa.scatter_color;
        look.scatter = wa.scatter;
        look.clarity = wa.clarity;
        look.roughness = wa.roughness;
        look.foam = wa.foam;
        look.flow_speed = wa.flow_speed;
        look.flow_cycle = wa.flow_cycle;
        flow_look(e.id(), world, e, wa, look, &row.flow);
        const bool fielded = look.flow_field != 0;
        for (const LakeHere* l : by)
            if (l->id == b.lake) meet_lake(l->look, look);
        drift_look(world.id(), e.id(), {0.0f, look.flow_speed}, fielded, look);
        under_look(wa, inside_capable(), look);
        const std::uint32_t mat = surface_material(e.id(), look);
        if (mat != 0xFFFFFFFFu) b.prepared = index;
        const rn::GpuMesh* reach = rnd.meshes().mesh(b.mesh);
        if (falls != nullptr && !falls->falls.empty() && reach != nullptr) falls_out_of_view(reach->layout);
        if (!here.draw) {
            if (reach != nullptr) rnd.world_holds(mat, reach->layout);
            if (fielded) --flow_fields_;
            continue;
        }
        if (mat == 0xFFFFFFFFu) continue;
        rn::ProceduralDraw dr;
        dr.mesh = b.mesh;
        dr.material = mat;
        dr.bounds_min = {b.lo.x, b.lo.y - 0.5f, b.lo.z};
        dr.bounds_max = {b.hi.x, b.hi.y + 0.5f, b.hi.z};
        dr.layers = 1;
        dr.entity = e.id();
        draw_underwater(dr.entity, look, dr, camera, view.settings, out);
        if (sides(dr.entity, view.settings) != Sides::Below) out.push_back(dr);
        if (waves_ready && told_apart(dr.entity, view.settings)) depth_draw(b.vb, b.ib, b.index_type, b.indices, 0, look, sides(dr.entity, view.settings) == Sides::Below);
        if (falls != nullptr) draw_falls(world, dr.entity, *falls, look, camera, view, out);
        ++drawn_;
    }
    // the shore field of the surf body nearest the camera (manual 37, "Shore surf")
    std::stable_sort(surf_bodies.begin(), surf_bodies.end(), [](const SurfPick& a, const SurfPick& b) { return a.distance < b.distance; });
    if (waves_ready) plan_shore(world, view, surf_bodies.empty() ? nullptr : &surf_bodies.front(), camera);
    if (std::exchange(river_foams_, false) && waves_ready && frame_.shore.foam_texture == 0 && foam_texture() != 0) {
        frame_.shore.foam_texture = shore_foam_;
        frame_.shore.foam_sampler = renderer_.device().bindless_index(wave_sampler_);
        frame_.shore.foam_sampler_flat = renderer_.device().bindless_index(flat_sampler_);
    }
    // the depth pre-pass target of this camera; at Medium and High (a perspective camera) the normal and the screen-space reflection
    if (!depth_draws_.empty()) {
        const bool screen = screen_reflection_ && lens_.at != rn::WaterLens::Under && tier_ != rn::WaterWeatherTier::Low && !view.camera.camera.orthographic && ensure_reflection() && reflection_program_ != nullptr && renderer_.program_ready_off_frame(*reflection_program_);
        march_ = screen ? kReflectionMarch[tier_ == rn::WaterWeatherTier::Medium ? 0 : 1] : ReflectionMarch{};
        front_ = &front(view.camera.entity, view.width, view.height, march_.span, renderer_.temporal_method(view.settings));
        frame_.front_depth = front_->color.index;
        frame_.front_normal_before = front_->follows ? front_->before.index : 0;
        frame_.front_sampler = renderer_.device().bindless_index(point_sampler_);
        if (frame_.under.lens == rn::WaterLens::AtSurface) {
            ensure_lens_map(*front_);
            frame_.under.map = front_->lens.index;
            frame_.under.map_half = lens_.half;
        }
        if (screen) {
            frame_.reflection_mode = march_.span == 2 ? rn::WaterReflection::ScreenHalf : rn::WaterReflection::ScreenFull;
            frame_.reflection = front_->reflection.index;
            frame_.reflection_sampler = renderer_.sampler_index(true, false);
            frame_.reflection_span = march_.span;
        }
    }
    if (waves_ready) {
        // the water under the camera: the ocean's level or the highest lake surface below the camera
        double water_y = static_cast<double>(ocean.level);
        bool lake = false;
        for (const auto& [id, b] : bodies_)
            if (const double top = static_cast<double>(b.hi.y); b.used == renderer_.frame_index() && b.hi.y <= camera.y && (!lake || top > water_y) && (!ocean.present || top > water_y)) { water_y = top; lake = true; }
        const double eye[3] = {world_cam.x, world_cam.y, world_cam.z};
        const double ahead[3] = {-static_cast<double>(view.camera.world.m[8]), -static_cast<double>(view.camera.world.m[9]), -static_cast<double>(view.camera.world.m[10])};
        wake_.collect(tracks, eye, ahead, water_y + ocean.scene_zero.y, view.cull_projection * view.view, world_origin, wake_tier(), frame_);
        wake_bound_ = frame_.wake[0] != 0;
    }
    if (!view.settings.water_wet_banks) { frame_.banks.clear(); frame_.banks_key = 0; }
    rnd.set_water_frame(frame_);
    release_unused();
}

void WaterSource::release_unused() {
    // what no camera drew for a while goes
    if ((renderer_.frame_index() & 63u) == 0) {
        const std::uint32_t now = renderer_.frame_index();
        std::erase_if(bodies_, [&](auto& kv) { if (now - kv.second.used < 120) return false; retire(kv.second.map); release(kv.second.mesh, kv.second.vb, kv.second.ib); return true; });
        std::erase_if(materials_, [&](auto& kv) { if (now - kv.second.used < 120) return false; (void)renderer_.destroy_material(kv.second.id); return true; });
        std::erase_if(falls_, [&](auto& kv) { if (now - kv.second.used < 120) return false; release_falls(kv.second); return true; });
        std::erase_if(fall_looks_, [&](auto& kv) { if (now - kv.second.used < 120) return false; (void)renderer_.materials().remove(kv.second.key); return true; });
        std::erase_if(view_ids_, [&](const auto& kv) { return !materials_.contains(kv.first ^ (std::uint64_t{0x5530} + static_cast<std::uint64_t>(rn::WaterView::Medium)) << 48); });
        std::erase_if(shores_, [&](auto& kv) { if (now - kv.second.used < 120) return false; release_shore(kv.second); return true; });
        std::erase_if(flows_, [&](auto& kv) { if (now - kv.second.used < 120) return false; if (kv.second.texture.texture.valid()) retired_flows_.push_back({kv.second.texture.texture, now}); return true; });
        std::erase_if(flow_tracks_, [&](const auto& kv) { return now - kv.second.used >= 120; });
    }
}

// The fragment form: per large cascade one pass sums the sampler's modes at the frame's time into mip 0, the smallest is cleared,
// then each level of every cascade is the box average of the one above (manual 37, "The cascades without compute").
void WaterSource::record_modes(rn::Renderer& rnd, rg::Graph& g, Sea& sea, std::string_view prefix) {
    JAGE_PROFILE_ZONE("water.render.modes", "water");
    const std::shared_ptr<const Sampler> sampler = sampler_for(sea.state);
    const std::shared_ptr<const std::vector<double>> phase = sampler->phase_at(time_);
    std::vector<std::uint32_t> records;
    std::uint32_t first[kCascades] = {}, count[kCascades] = {};
    for (std::uint32_t c = 0; c < Sampler::kSampledCascades; ++c) append_mode_records(*sampler, *phase, c, records, first[c], count[c]);
    if (records.empty()) records.assign(8, 0);
    const r::BufferHandle modes = rnd.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(records.data()), records.size() * 4), r::BufferUsage::Storage, "water-modes");
    const ModeSum* ms = &mode_sum_;
    for (std::uint32_t c = 0; c < kCascades; ++c) {
        const Tables& t = sea.set_of(c);
        const rg::TextureId td = g.import_texture(sea.displacement[c].texture, sea.displacement[c].state, "water-displacement");
        const rg::TextureId tg = g.import_texture(sea.derivatives[c].texture, sea.derivatives[c].state, "water-derivatives");
        const bool sampled = c < Sampler::kSampledCascades;
        for (std::uint32_t l = 0; l < t.levels && (sampled || !sea.zeroed[c]); ++l) {
            const std::uint32_t size = std::max(1u, t.n >> l);
            rg::PassDesc p;
            names_.push_back(std::string(prefix) + (!sampled ? "cascade-clear" : l == 0 ? "mode-sum" : "cascade-mip"));
            p.name = names_.back();
            p.side_effects = true;
            p.colors.resize(2);
            p.colors[0].texture = td;
            p.colors[1].texture = tg;
            for (rg::PassAttachment& a : p.colors) { a.mip = l; a.load = r::LoadOp::Clear; std::fill(std::begin(a.clear), std::end(a.clear), 0.0f); }
            if (sampled && l > 0) p.reads = {{td, rg::Access::ShaderRead, r::TextureRange{l - 1, 1}}, {tg, rg::Access::ShaderRead, r::TextureRange{l - 1, 1}}};
            ModeSumPush push;
            push.scale = kReferenceSize / std::min(t.n, kReferenceSize);
            push.first = first[c];
            push.count = sampled ? count[c] : 0;
            push.choppiness = sea.state.choppiness;
            if (l == 0 && push.count > 0) p.execute = [ms, modes, size, push](rg::PassContext& ctx) { draw_mode_sum(ctx.list, *ms, modes, size, push); };
            else if (sampled && l > 0) p.execute = [ms, td, tg, l, size](rg::PassContext& ctx) { draw_cascade_mip(ctx.list, *ms, ctx.texture(td), ctx.texture(tg), l, size); };
            (void)g.add_pass(std::move(p));
        }
        if (!sampled) sea.zeroed[c] = true;
        g.export_resource(td, r::ResourceState::ShaderRead);
        g.export_resource(tg, r::ResourceState::ShaderRead);
        sea.displacement[c].state = sea.derivatives[c].state = r::ResourceState::ShaderRead;
        sea.ids[c * 2] = td;
        sea.ids[c * 2 + 1] = tg;
    }
}

void WaterSource::record_waves(rn::Renderer& rnd, rg::Graph& g, Sea& sea, std::string_view prefix) {
    if (modes_) { record_modes(rnd, g, sea, prefix); return; }
    JAGE_PROFILE_ZONE("water.render.fft", "water");
    const float dt = static_cast<float>(std::clamp(time_ - last_time_, 0.0, 0.25));
    OceanPush common;
    common.time = evolve_time_;
    common.depth = std::max(0.1f, sea.state.depth);
    common.choppiness = sea.state.choppiness;
    common.dt = last_time_ < 0 ? 0.0f : dt;
    for (std::uint32_t c = 0; c < kCascades; ++c) common.tiles[c] = sea.state.tiles[c];
    common.tiles[3] = frame_.foam_bias;
    auto pass = [&](std::string name, std::vector<rg::ResourceUse> reads, std::vector<rg::ResourceUse> writes, rg::PassFn fn, r::QueueType queue = r::QueueType::Graphics) {
        rg::PassDesc p;
        names_.push_back(std::string(prefix) + name.substr(std::string_view("water-").size()));
        p.name = names_.back();
        p.queue = queue;
        p.reads = std::move(reads);
        p.writes = std::move(writes);
        p.side_effects = true;
        p.execute = std::move(fn);
        (void)g.add_pass(std::move(p));
    };
    auto push_of = [](rg::PassContext& ctx, const OceanPush& push) { ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push)); };
    // each set's cascades: the unpack writes mip 0 of the cascade textures, each downsample a mip from the one above (storage textures, manual 08)
    rg::TextureId td[kCascades], tg[kCascades];
    for (std::uint32_t c = 0; c < kCascades; ++c) {
        td[c] = g.import_texture(sea.displacement[c].texture, sea.displacement[c].state, "water-displacement");
        tg[c] = g.import_texture(sea.derivatives[c].texture, sea.derivatives[c].state, "water-derivatives");
    }
    struct Evolved { rg::BufferId spectrum, a, b, foam; };
    std::vector<Evolved> evolved;
    for (Tables& t : sea.sets) {
        OceanPush base = common;
        base.n = t.n;
        base.cascades = t.count;
        base.first = t.first;
        const std::uint32_t n = t.n, n2 = n * n, count = t.count;
        const rg::BufferId spectrum = g.import_buffer(t.spectrum.buffer, t.spectrum.state, "water-spectrum");
        const rg::BufferId a = g.import_buffer(t.fft_a.buffer, t.fft_a.state, "water-fft-a");
        const rg::BufferId b = g.import_buffer(t.fft_b.buffer, t.fft_b.state, "water-fft-b");
        const rg::BufferId foam = g.import_buffer(t.foam.buffer, t.foam.state, "water-foam");
        const Shader* ev = &evolve_;
        pass("water-evolve", {{spectrum, rg::Access::ShaderRead}}, {{a, rg::Access::ShaderWrite}}, [ev, base, spectrum, a, n2, count, push_of](rg::PassContext& ctx) {
            ctx.list.set_pipeline(ev->pipeline);
            push_of(ctx, base);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, ev->slot("gSpectrum"), ctx.buffer(spectrum), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, ev->slot("gFftOut"), ctx.buffer(a), 0);
            ctx.list.dispatch((n2 * count + 63) / 64, 1, 1);
        });
        // rows from `a` into `b`, then columns back: one dispatch each, a group's lines through every stage in groupshared memory
        const Shader* ff = &fft_;
        const auto log2n = static_cast<std::uint32_t>(std::countr_zero(n));
        const std::uint32_t groups = n2 * count * 4 / kFftLineCapacity;
        for (std::uint32_t vertical = 0; vertical < 2; ++vertical) {
            OceanPush push = base;
            // the stage report stops early: the rows run the first stages, the columns the rest
            const std::uint32_t done = vertical * log2n;
            push.ns = std::min(log2n, fft_stages_ > done ? fft_stages_ - done : 0u);
            push.vertical = vertical;
            const rg::BufferId from = vertical != 0 ? b : a, to = vertical != 0 ? a : b;
            pass(vertical != 0 ? "water-fft-columns" : "water-fft-rows", {{from, rg::Access::ShaderRead}}, {{to, rg::Access::ShaderWrite}}, [ff, push, from, to, groups, push_of](rg::PassContext& ctx) {
                ctx.list.set_pipeline(ff->pipeline);
                push_of(ctx, push);
                ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, ff->slot("gFftIn"), ctx.buffer(from), 0);
                ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, ff->slot("gFftOut"), ctx.buffer(to), 0);
                ctx.list.dispatch(groups, 1, 1);
            });
        }
        const rg::BufferId src = a;
        const Shader* un = &unpack_;
        const std::uint32_t first = t.first;
        std::vector<rg::ResourceUse> unpack_writes{{foam, rg::Access::ShaderWrite}};
        for (std::uint32_t k = 0; k < count; ++k) {
            unpack_writes.push_back({td[first + k], rg::Access::ShaderWrite, r::TextureRange{0, 1}});
            unpack_writes.push_back({tg[first + k], rg::Access::ShaderWrite, r::TextureRange{0, 1}});
        }
        const std::array<rg::TextureId, kCascades> tda{td[0], td[1], td[2]}, tga{tg[0], tg[1], tg[2]};
        pass("water-unpack", {{src, rg::Access::ShaderRead}}, std::move(unpack_writes), [un, base, src, foam, tda, tga, first, n2, count, push_of](rg::PassContext& ctx) {
            ctx.list.set_pipeline(un->pipeline);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, un->slot("gFftIn"), ctx.buffer(src), 0);
            ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, un->slot("gFoam"), ctx.buffer(foam), 0);
            for (std::uint32_t k = 0; k < count; ++k) {
                OceanPush push = base;
                push.cascade = k;
                push_of(ctx, push);
                ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, un->slot("gDisplacementOut"), ctx.texture(tda[first + k]), r::TextureRange{0, 1});
                ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, un->slot("gDerivativesOut"), ctx.texture(tga[first + k]), r::TextureRange{0, 1});
                ctx.list.dispatch((n2 + 63) / 64, 1, 1);
            }
        });
        const Shader* ds = &downsample_;
        for (std::uint32_t l = 1; l < t.levels; ++l) {
            OceanPush push = base;
            push.ns = std::max(1u, n >> l);
            const std::uint32_t threads = push.ns * push.ns;
            std::vector<rg::ResourceUse> reads, writes;
            for (std::uint32_t k = 0; k < count; ++k) {
                for (const rg::TextureId id : {td[first + k], tg[first + k]}) {
                    reads.push_back({id, rg::Access::ShaderRead, r::TextureRange{l - 1, 1}});
                    writes.push_back({id, rg::Access::ShaderWrite, r::TextureRange{l, 1}});
                }
            }
            pass("water-downsample", std::move(reads), std::move(writes), [ds, push, tda, tga, first, count, l, threads, push_of](rg::PassContext& ctx) {
                ctx.list.set_pipeline(ds->pipeline);
                push_of(ctx, push);
                for (std::uint32_t k = 0; k < count; ++k) {
                    const r::TextureHandle d = ctx.texture(tda[first + k]), gr = ctx.texture(tga[first + k]);
                    ctx.list.set_parameter_texture(r::BindingKind::Texture, ds->slot("gDisplacementIn"), d, r::TextureRange{l - 1, 1});
                    ctx.list.set_parameter_texture(r::BindingKind::Texture, ds->slot("gDerivativesIn"), gr, r::TextureRange{l - 1, 1});
                    ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, ds->slot("gDisplacementOut"), d, r::TextureRange{l, 1});
                    ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, ds->slot("gDerivativesOut"), gr, r::TextureRange{l, 1});
                    ctx.list.dispatch((threads + 63) / 64, 1, 1);
                }
            });
        }
        evolved.push_back(Evolved{spectrum, a, b, foam});
    }
    for (std::uint32_t c = 0; c < kCascades; ++c) {
        g.export_resource(td[c], r::ResourceState::ShaderRead);
        g.export_resource(tg[c], r::ResourceState::ShaderRead);
        sea.displacement[c].state = sea.derivatives[c].state = r::ResourceState::ShaderRead;
        sea.ids[c * 2] = td[c];
        sea.ids[c * 2 + 1] = tg[c];
    }
    for (std::size_t i = 0; i < evolved.size(); ++i) {
        const Evolved& ev = evolved[i];
        Tables& t = sea.sets[i];
        g.export_resource(ev.spectrum, r::ResourceState::ShaderRead);
        g.export_resource(ev.a, r::ResourceState::ShaderRead);
        g.export_resource(ev.b, r::ResourceState::ShaderWrite);
        g.export_resource(ev.foam, r::ResourceState::ShaderWrite);
        t.spectrum.state = r::ResourceState::ShaderRead;
        t.fft_a.state = r::ResourceState::ShaderRead;
        t.fft_b.state = r::ResourceState::ShaderWrite;
        t.foam.state = r::ResourceState::ShaderWrite;
    }
    (void)rnd;
}

void WaterSource::record(rn::Renderer& rnd, const rn::ProceduralView& view, std::vector<rg::ResourceUse>& reads) {
    JAGE_PROFILE_ZONE("water.render.record", "water");
    if (!pipelines() || view.graph == nullptr || !waves_) return;
    rg::Graph& g = *view.graph;
    // the cascades evolve once a frame (the world's sea, then the zones' in slot order); the frame's other cameras read them
    if (evolved_frame_ != view.frame || evolved_graph_ != &g || evolved_declaration_ != g.declaration()) {
        for (std::uint32_t k = 0; k < kMaxSeas; ++k) if (seas_[k].live) record_waves(rnd, g, seas_[k], k == 0 ? "water-" : "water-zone-");
        last_time_ = time_;
        evolved_frame_ = view.frame;
        evolved_graph_ = &g;
        evolved_declaration_ = g.declaration();
    }
    std::vector<rg::TextureId> cascades;
    for (const Sea& sea : seas_) if (sea.live) cascades.insert(cascades.end(), sea.ids, sea.ids + kCascades * 2);
    for (const rg::TextureId id : cascades) reads.push_back({id, rg::Access::ShaderRead});
    // the wake field before the pre-pass: the colour pass and the lake meshes read it
    wake_.record(g, reads);
    if (front_ == nullptr || depth_draws_.empty()) return;
    // the depth pre-pass: the nearest water surface per pixel, which the colour pass keeps alone
    PassFrame pf{};
    const scene::Mat4 vp = view.projection * view.view;
    std::memcpy(pf.view_projection, vp.m, 64);
    std::memcpy(pf.view, view.view.m, 64);
    pf.camera[0] = view.camera.world.m[12]; pf.camera[1] = view.camera.world.m[13]; pf.camera[2] = view.camera.world.m[14]; pf.camera[3] = 0;
    rn::shader_clock_split(flow_time_, pf.clock);
    const auto& ground = frame_.shore.ground;
    pf.origin[3] = frame_.shore.level - rnd.render_origin().y;
    pf.surf_ground[0] = static_cast<float>(ground.corner[0] - static_cast<double>(rnd.render_origin().x));
    pf.surf_ground[1] = static_cast<float>(ground.corner[1] - static_cast<double>(rnd.render_origin().z));
    pf.surf_ground[2] = ground.extent > 0 ? 1.0f / ground.extent : 0.0f;
    pf.surf_ground[3] = ground.cell;
    rn::shore_surf_place(frame_, pf.surf_phase, pf.surf_place);
    for (std::uint32_t c = 0; c < kCascades; ++c) { pf.displacement[c] = frame_.displacement[c]; pf.derivatives[c] = frame_.derivatives[c]; pf.tiles[c] = frame_.tiles[c]; }
    pf.displacement[3] = frame_.sampler;
    pf.derivatives[3] = frame_.cascades;
    pf.tiles[3] = frame_.grid_snap;
    pf.ocean[0] = frame_.level; pf.ocean[1] = frame_.render_distance; pf.ocean[2] = frame_.choppiness; pf.ocean[3] = frame_.foam_bias;
    for (std::uint32_t c = 0; c < kCascades; ++c) pf.slope_variance[c] = frame_.slope_variance[c];
    pf.slope_variance[3] = static_cast<float>(frame_.near_ripples);
    pf.texel[0] = 0.5f / static_cast<float>(std::max(1u, large_));
    pf.texel[1] = 0.5f / static_cast<float>(std::max(1u, small_));
    pixel_rays(view.camera.world, view.projection, view.camera.camera.orthographic, view.width, view.height, pf);
    pf.zone_info[0] = frame_.zone_count;
    pf.zone_info[1] = frame_.sea_sets;
    for (std::uint32_t k = 0; k < rn::kZoneSeaSets; ++k)
        for (std::uint32_t c = 0; c < kCascades; ++c) { pf.sea_displacement[k][c] = frame_.sea_displacement[k][c]; pf.sea_derivatives[k][c] = frame_.sea_derivatives[k][c]; }
    const core::Vec3d world_origin = rnd.world_origin_double();
    std::memcpy(pf.zones, frame_.zones, sizeof pf.zones);
    for (rn::WeatherZoneGpu& z : pf.zones) { z.centre[0] -= rnd.render_origin().x; z.centre[2] -= rnd.render_origin().z; }
    rn::water_wraps(frame_.tiles, frame_.phase_origin, pf.wrap);
    if (frame_.grid_snap > 1e-3f) {
        const double gs = static_cast<double>(frame_.grid_snap);
        pf.wrap[1][2] = static_cast<float>(world_origin.x - gs * std::floor(world_origin.x / gs));
        pf.wrap[1][3] = static_cast<float>(world_origin.z - gs * std::floor(world_origin.z / gs));
    }
    std::memcpy(pf.phase, frame_.phase_rotation, sizeof pf.phase);
    pf.origin[0] = rnd.render_origin().x; pf.origin[1] = rnd.render_origin().y; pf.origin[2] = rnd.render_origin().z;
    // the wake field's slots (water_wake.slang's wake_sample_slots): the levels' and sampler's indices and the tier, their rectangles, the origin and the height
    if (frame_.wake[0] != 0) {
        for (std::uint32_t k = 0; k < 3; ++k) std::memcpy(&pf.wake[0][k], &frame_.wake[k], 4);
        pf.wake[0][3] = static_cast<float>(static_cast<std::uint32_t>(wake_tier()));
        for (std::uint32_t l = 0; l < 2; ++l) {
            pf.wake[1 + l][0] = static_cast<float>(frame_.wake_centre[l][0] - world_origin.x);
            pf.wake[1 + l][1] = static_cast<float>(frame_.wake_centre[l][1] - world_origin.z);
            pf.wake[1 + l][2] = frame_.wake_extent[l] > 0 ? 1.0f / frame_.wake_extent[l] : 0.0f;
            pf.wake[1 + l][3] = frame_.wake_texel[l];
        }
        pf.wake[3][0] = rnd.render_origin().x;
        pf.wake[3][1] = rnd.render_origin().z;
        std::memcpy(&pf.wake[3][2], &frame_.wake[3], 4);
    }
    pf.world_origin[0] = static_cast<float>(world_origin.x);
    pf.world_origin[1] = static_cast<float>(world_origin.z);
    if (dry_drawn_) {
        std::copy(std::begin(frame_.dry.at), std::end(frame_.dry.at), pf.dry);
        frame_.dry.place(rnd.render_origin(), pf.dry_place);
    }
    const r::BufferHandle cb = rnd.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&pf), sizeof pf), r::BufferUsage::Constant, "water-pass-frame");
    const rg::TextureId color = g.import_texture(front_->color.texture, front_->color.state, "water-front-depth");
    const rg::TextureId zbuffer = g.import_texture(front_->depth.texture, front_->depth.state, "water-front-zbuffer");
    // at Medium and High the pre-pass writes the water's shading normal and roughness beside the depth (the reflection's ray)
    const bool normals = front_->span != 0;
    const rg::TextureId normal = normals ? g.import_texture(front_->normal.texture, front_->normal.state, "water-front-normal") : rg::TextureId{};
    rg::PassDesc p;
    names_.push_back(normals ? "water-depth-normal-prepass" : "water-depth-prepass");
    p.name = names_.back();
    for (const rg::TextureId id : cascades) p.reads.push_back({id, rg::Access::ShaderRead});
    for (const rg::TextureId id : wake_.ids()) p.reads.push_back({id, rg::Access::ShaderRead});
    if (const auto field = refresh_shore(view, vp); field.valid()) {
        p.reads.push_back({field, rg::Access::ShaderRead});
        reads.push_back({field, rg::Access::ShaderRead});
    }
    rg::PassAttachment att;
    att.texture = color;
    att.clear[0] = 1e30f;
    p.colors.push_back(att);
    if (normals) {
        rg::PassAttachment na;
        na.texture = normal;
        na.clear[1] = 1.0f;
        na.clear[3] = kNoWater;
        p.colors.push_back(na);
    }
    p.depth.texture = zbuffer;
    p.depth.clear_depth = rn::camera_depth(rnd.device()).clear();
    p.depth.store = r::StoreOp::DontCare;  // the depth test's own buffer: nothing reads it after the pass
    p.side_effects = true;
    const std::vector<DepthDraw> draws = depth_draws_;
    // at or in the water the pre-pass tells the side; the body over an immersed lens is seen from below whatever its waves turn
    const FrontForms* forms = lens_.at != rn::WaterLens::Air ? &sided_forms_ : dry_drawn_ ? &dry_forms_ : nullptr;
    const Shader* vs = normals ? &depth_normal_vs_ : forms != nullptr ? &forms->vs : &depth_vs_;
    const bool low = normals && detail_ == rn::WaterSurfaceDetail::Low;
    if (normals) front_low_ = low;
    const std::size_t form = !normals ? 0 : low ? 2 : 1;
    const Shader* fs = forms != nullptr ? &forms->fs[form] : !normals ? &depth_fs_ : low ? &depth_normal_low_fs_ : &depth_normal_fs_;
    const r::PipelineHandle pipe = forms != nullptr ? forms->pipelines[form] : normals ? (low ? depth_normal_low_pipeline_ : depth_normal_pipeline_) : depth_pipeline_;
    // devices with texture slots read the dry volumes from bound buffers
    struct Bound { std::uint32_t slot; r::BufferHandle buffer; };
    std::vector<Bound> bound;
    const r::BufferHandle dry_words = frame_.dry.index.valid() ? frame_.dry.index : depth_draws_.front().vb;  // without a volume nothing reads it
    if (forms != nullptr)
        for (const Bound& b : {Bound{forms->fs[form].slot("gDryIndex"), dry_words}, Bound{forms->fs[form].slot("gDryFields"), frame_.dry.fields.valid() ? frame_.dry.fields : dry_words}})
            if (b.slot != r::kNoParameterSlot) bound.push_back(b);
    OceanPush base;
    base.n = ground.index;
    base.cascade = low ? 1u : 0u;
    // the bodies' rows, 256 bytes each, the first for those with neither a patch nor a band nor a drift of their own
    constexpr std::size_t kBodyStride = 256;
    std::vector<std::uint8_t> rows(kBodyStride);
    std::vector<std::uint32_t> row_of(draws.size(), 0);
    for (std::size_t i = 0; i < draws.size(); ++i) {
        const BodyRow& b = draws[i].row;
        if (!(b.patch_centre[3] > 0) && !(normals && (b.sides[0] > 0 || b.sides[1] > 0 || b.sides[2] > 0 || b.sides[3] > 0 || b.drifting > 0 || b.lake_state > 0 || b.map > 0))) continue;
        row_of[i] = static_cast<std::uint32_t>(rows.size());
        rows.resize(rows.size() + kBodyStride);
        std::memcpy(rows.data() + row_of[i], &b, sizeof b);
    }
    const r::BufferHandle body_rows = rnd.upload_frame_buffer(rows, r::BufferUsage::Constant, "water-pass-bodies");
    const auto into = [bound, draws, body_rows, row_of](const Shader* vs, const Shader* fs, r::PipelineHandle pipe, r::BufferHandle cb, std::uint32_t w, std::uint32_t h, const OceanPush& base) {
        return [vs, pipe, cb, bound, draws, body_rows, row_of, slot = vs->slot("gWaterBody") != r::kNoParameterSlot ? vs->slot("gWaterBody") : fs->slot("gWaterBody"), w, h, base](rg::PassContext& ctx) {
            ctx.list.set_pipeline(pipe);
            ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
            ctx.list.set_scissor(r::Rect{0, 0, w, h});
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, vs->slot("gWaterPass"), cb, 0);
            for (const Bound& b : bound) ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, b.slot, b.buffer, 0);
            for (std::size_t i = 0; i < draws.size(); ++i) {
                const DepthDraw& d = draws[i];
                if (i == 0 || row_of[i] != row_of[i - 1]) ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, slot, body_rows, row_of[i]);
                OceanPush push = base;
                std::memcpy(push.tiles, d.surf, sizeof push.tiles);
                push.cascades = std::bit_cast<std::uint32_t>(d.reach);
                // The normal pass shares the FFT push space and packs its flags into first.
                push.ns = std::bit_cast<std::uint32_t>(d.flow_rotation.x);
                push.cascade = std::bit_cast<std::uint32_t>(d.flow_rotation.y);
                push.grid = std::bit_cast<std::uint32_t>(d.flow_rotation.z);
                push.displaced = d.displaced | d.surf_look << 8;
                std::memcpy(push.surface, d.surface, sizeof push.surface);
                std::memcpy(push.flow, d.flow, sizeof push.flow);
                push.roughness = d.roughness;
                push.field = d.field;
                std::memcpy(push.field_rect, d.field_rect, sizeof push.field_rect);
                std::memcpy(push.field_texel, d.field_texel, sizeof push.field_texel);
                push.flow_rotation_w = d.flow_rotation.w;
                push.streaks = d.streaks;
                push.dt = d.detail;
                push.time = d.ripple_edge;
                push.depth = d.ripple_half[0];
                push.choppiness = d.ripple_half[1];
                push.first = d.flags | (d.grid << 5) | (base.cascade << 6) | (static_cast<std::uint32_t>(d.ripple_scale) << 7);
                push.vertical = std::bit_cast<std::uint32_t>(d.wake_slope);
                ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&push), sizeof push));
                ctx.list.set_vertex_buffer(0, d.vb, 0);
                ctx.list.set_index_buffer(d.ib, d.index_type, 0);
                ctx.list.draw_indexed(d.indices, 1, 0, 0, 0);
            }
        };
    };
    p.execute = into(vs, fs, pipe, cb, view.width, view.height, base);
    (void)g.add_pass(std::move(p));
    reads.push_back({color, rg::Access::ShaderRead});
    // the lens map: the same surfaces from straight above, over the near plane alone
    if (frame_.under.map != 0) {
        scene::Mat4 down;
        down.m[5] = 0; down.m[10] = 0; down.m[6] = 1; down.m[9] = -1;
        down.m[12] = -pf.camera[0]; down.m[13] = pf.camera[2]; down.m[14] = -(pf.camera[1] + rn::kLensMapTop);
        const scene::Mat4 over = scene::Mat4::orthographic(lens_.half, lens_.half, 0.0f, 2.0f * rn::kLensMapTop) * down;
        std::memcpy(pf.view_projection, over.m, 64);
        std::memcpy(pf.view, down.m, 64);
        const r::BufferHandle above = rnd.upload_frame_buffer(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&pf), sizeof pf), r::BufferUsage::Constant, "water-lens-frame");
        const rg::TextureId map = g.import_texture(front_->lens.texture, front_->lens.state, "water-lens-map"), map_z = g.import_texture(front_->lens_depth.texture, front_->lens_depth.state, "water-lens-zbuffer");
        rg::PassDesc m;
        ++lens_passes_;
        names_.push_back("water-lens-map");
        m.name = names_.back();
        for (const rg::TextureId id : cascades) m.reads.push_back({id, rg::Access::ShaderRead});
        for (const rg::TextureId id : wake_.ids()) m.reads.push_back({id, rg::Access::ShaderRead});
        att.texture = map;
        m.colors.push_back(att);
        m.depth.texture = map_z;
        m.depth.store = r::StoreOp::DontCare;
        m.side_effects = true;
        base.cascade = 0;
        m.execute = into(&sided_forms_.vs, &sided_forms_.fs[0], lens_pipeline_.valid() ? lens_pipeline_ : sided_forms_.pipelines[0], above, kLensMap, kLensMap, base);
        (void)g.add_pass(std::move(m));
        reads.push_back({map, rg::Access::ShaderRead});
        g.export_resource(map, r::ResourceState::ShaderRead);
        front_->lens.state = r::ResourceState::ShaderRead;
        g.export_resource(map_z, r::ResourceState::DepthWrite);
        front_->lens_depth.state = r::ResourceState::DepthWrite;
    }
    g.export_resource(color, r::ResourceState::ShaderRead);
    front_->color.state = r::ResourceState::ShaderRead;
    g.export_resource(zbuffer, r::ResourceState::DepthWrite);
    front_->depth.state = r::ResourceState::DepthWrite;
    if (normals) {
        g.export_resource(normal, r::ResourceState::ShaderRead);
        front_->normal.state = r::ResourceState::ShaderRead;
        front_->drawn = true;
        if (front_->follows) {
            const rg::TextureId before = g.import_texture(front_->before.texture, front_->before.state, "water-front-normal-before");
            reads.push_back({before, rg::Access::ShaderRead});
            g.export_resource(before, r::ResourceState::ShaderRead);
            front_->before.state = r::ResourceState::ShaderRead;
        }
    }
    front_ids_[0] = color;
    front_ids_[1] = normal;
    front_graph_ = &g;
    front_declaration_ = g.declaration();
    while (names_.size() > 4096) names_.pop_front();
}

// The screen-space reflection (manual 37, "Reflection per tier"): after the scene copies, a texel per span x span pixels of the water
void WaterSource::before_transparents(rn::FeatureFrame& f, std::vector<rg::ResourceUse>& reads) {
    record_shore(f, reads);
    if (front_ == nullptr || frame_.reflection == 0 || front_graph_ != &f.graph || !front_ids_[1].valid() || !f.scene_depth.valid() || !f.scene_opaque.valid()) return;
    if (reflection_program_ == nullptr || !f.renderer.program_ready_off_frame(*reflection_program_)) return;
    JAGE_PROFILE_ZONE("water.render.reflection", "water");
    rg::Graph& g = f.graph;
    const rg::TextureId out = g.import_texture(front_->reflection.texture, front_->reflection.state, "water-reflection");
    // the copy at full size: a texel of a smaller one holds an object's edge and what stands behind it
    const rg::TextureId colour = f.scene_opaque_full.valid() ? f.scene_opaque_full : f.scene_opaque;
    ReflectionParams params{};
    const rn::Mat4& cw = f.camera.world;
    const auto unit = [](float x, float y, float z, float (&o)[4], float w) { const float l = std::sqrt(x * x + y * y + z * z); o[0] = x / l; o[1] = y / l; o[2] = z / l; o[3] = w; };
    unit(cw.m[0], cw.m[1], cw.m[2], params.right, f.projection.m[0]);
    unit(cw.m[4], cw.m[5], cw.m[6], params.up, f.projection.m[5]);
    unit(-cw.m[8], -cw.m[9], -cw.m[10], params.forward, f.camera.camera.far_plane);
    params.offset[0] = f.projection.m[8];
    params.offset[1] = f.projection.m[9];
    params.offset[2] = f.camera.camera.near_plane;
    reflection_sky(f, params);
    const bool sky = params.offset[3] > 0;
    const rg::TextureId sky_depth = sky ? f.linear_depth : rg::TextureId{};
    const rg::BufferId cb = f.renderer.frame_constants(g, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&params), sizeof params), "water-reflection-params");
    const std::uint32_t tw = (f.width + march_.span - 1) / march_.span, th = (f.height + march_.span - 1) / march_.span;
    ReflectionPush push{0, 0, 0, 0, f.renderer.sampler_index(false, false), f.renderer.sampler_index(true, false), march_.steps, march_.refine,
                        {static_cast<float>(f.width), static_cast<float>(f.height)}, static_cast<float>(march_.span), detail_ == rn::WaterSurfaceDetail::Low ? 0.0f : tier_ == rn::WaterWeatherTier::Medium ? 0.25f : 0.5f,
                        f.samples > 1 ? 1u : 0u, 0, f.trace_water ? 1u : 0u, 0};
    f.renderer.add_fullscreen_pass(g, "water-reflection", reflection_program_, {front_ids_[0], front_ids_[1], f.scene_depth, colour, sky_depth}, out, tw, th,
        [push, late = sky_depth.valid()](const std::uint32_t* idx, std::uint32_t, std::uint8_t* bytes) {
            ReflectionPush p = push;
            p.front = idx[0]; p.normal = idx[1]; p.depth = idx[2]; p.color = idx[3];
            p.sky_depth = late ? idx[4] : p.depth;
            std::memcpy(bytes, &p, sizeof p);
            return sizeof p;
        }, cb);
    if (f.trace_water) f.renderer.reflect_water(g, front_ids_[0], front_ids_[1], out, tw, th, march_.span);
    reads.push_back({out, rg::Access::ShaderRead});
    g.export_resource(out, r::ResourceState::ShaderRead);
    front_->reflection.state = r::ResourceState::ShaderRead;
    ++reflection_passes_;
}

std::mutex g_sources_mutex;
std::unordered_map<const rn::Renderer*, std::unique_ptr<WaterSource>> g_sources;

// the rain's impacts under water back up their fall onto it (manual 38, "Rain impacts"); waves hide a splash and swallow it
void rain_water(ecs::World& world, weather::RenderClock clock, Vec3 fall, std::span<weather::RainImpact> impacts) {
    constexpr float kWaves = 0.3f;  // metres of significant wave height
    const core::Vec3d along{static_cast<double>(fall.x), static_cast<double>(fall.y), static_cast<double>(fall.z)};
    std::vector<core::Vec3d> points;
    points.reserve(impacts.size());
    for (const weather::RainImpact& hit : impacts) points.push_back({hit.position[0], hit.position[1], hit.position[2]});
    std::vector<std::uint8_t> lifted(points.size(), std::uint8_t{0});
    detail::lift_onto_bodies(world, along, points, lifted);
    const OceanBinding sea = ocean_at(world, clock.step, clock.hz, false);
    const double level = static_cast<double>(sea.level), down = std::max(-along.y, 1e-3);
    const bool waves = sea.present && growth_law_wave_height(sea.state) > kWaves;
    for (std::size_t i = 0; i < impacts.size(); ++i) {
        weather::RainImpact& hit = impacts[i];
        core::Vec3d at = points[i];
        if (sea.present && !sea.refused && at.y < level) {
            const double s = (level - at.y) / down;
            const core::Vec3d top{at.x - along.x * s, level, at.z - along.z * s};
            if (!sea_kept_out(sea, Vec3{static_cast<float>(top.x), static_cast<float>(top.y), static_cast<float>(top.z)}, sea.level)) {
                at = top;
                lifted[i] = 1;
                hit.waves = waves;
            }
        }
        if (lifted[i] == 0) continue;
        hit.position[0] = at.x; hit.position[1] = at.y; hit.position[2] = at.z;
        hit.normal = {0, 1, 0};
        hit.water = true;
    }
}

}  // namespace

JAGE_FP_STRICT_BEGIN
std::vector<float> detail::flow_shear(const FlowField& f) {
    std::vector<float> out(f.cells.size() * 2, 0.0f);
    if (f.width < 2 || f.height < 2) return out;
    const double hx = static_cast<double>(f.max.x - f.min.x) / f.width, hz = static_cast<double>(f.max.y - f.min.y) / f.height;
    const auto cell = [&](std::uint32_t i, std::uint32_t j) -> const FlowCell& { return f.cells[std::size_t{j} * f.width + i]; };
    for (std::uint32_t j = 0; j < f.height; ++j)
        for (std::uint32_t i = 0; i < f.width; ++i) {
            const std::uint32_t i0 = i > 0 ? i - 1 : i, i1 = i + 1 < f.width ? i + 1 : i, j0 = j > 0 ? j - 1 : j, j1 = j + 1 < f.height ? j + 1 : j;
            const double sx = hx * (i1 - i0), sz = hz * (j1 - j0);
            const double ux = (static_cast<double>(cell(i1, j).vx) - static_cast<double>(cell(i0, j).vx)) / sx, uz = (static_cast<double>(cell(i, j1).vx) - static_cast<double>(cell(i, j0).vx)) / sz;
            const double wx = (static_cast<double>(cell(i1, j).vz) - static_cast<double>(cell(i0, j).vz)) / sx, wz = (static_cast<double>(cell(i, j1).vz) - static_cast<double>(cell(i, j0).vz)) / sz;
            out[(std::size_t{j} * f.width + i) * 2] = static_cast<float>(std::sqrt(ux * ux + uz * uz + wx * wx + wz * wz));
            out[(std::size_t{j} * f.width + i) * 2 + 1] = static_cast<float>(wx - uz);
        }
    return out;
}
JAGE_FP_STRICT_END

void attach_renderer(rn::Renderer& r) {
    weather::register_rain_water(&rain_water);
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    if (g_sources.contains(&r)) return;
    auto source = std::make_unique<WaterSource>(r);
    r.add_procedural_source(source.get());
    g_sources[&r] = std::move(source);
}

void detach_renderer(rn::Renderer& r) {
    std::unique_ptr<WaterSource> gone;
    {
        const std::lock_guard<std::mutex> lock(g_sources_mutex);
        const auto it = g_sources.find(&r);
        if (it == g_sources.end()) return;
        gone = std::move(it->second);
        g_sources.erase(it);
    }
    r.remove_procedural_source(gone.get());
}

OceanGridShape ocean_grid_shape(OceanTier tier, float render_distance) {
    const TierShape& t = shape_of(tier);
    OceanGridShape g{t.spacing, t.rings, t.segments, 0};
    // the growth whose rings reach the render distance
    const double d0 = static_cast<double>(t.spacing), far = std::max(static_cast<double>(render_distance), d0 * t.rings * 1.01);
    double lo = 1e-7, hi = 1.0;
    for (int i = 0; i < 80; ++i) {
        const double mid = (lo + hi) / 2;
        const double reach = d0 * (std::pow(1.0 + mid, static_cast<double>(t.rings)) - 1.0) / mid;
        (reach < far ? lo : hi) = mid;
    }
    g.growth = (lo + hi) / 2;
    return g;
}

double ocean_grid_ring_radius(const OceanGridShape& g, std::uint32_t ring) {
    return static_cast<double>(g.spacing) * (std::pow(1.0 + g.growth, static_cast<double>(ring)) - 1.0) / g.growth;
}

bool run_mode_sum_probe(r::Device& dev, const SeaState& state, double seconds, std::uint32_t n, std::vector<std::vector<float>>& displacement, std::string& error) {
    displacement.clear();
    if (n == 0 || n > kReferenceSize || (n & (n - 1)) != 0) { error = "the probe's table size is not a power of two up to 256"; return false; }
    if (!cascades_by_fragments(dev)) { error = "the device renders to no RGBA16Float texture"; return false; }
    ModeSum ms;
    if (!build_mode_sum(dev, ms, error)) { destroy_mode_sum(dev, ms); return false; }
    const std::shared_ptr<const Sampler> sampler = sampler_for(state);
    const std::vector<double> phase = sampler->phase(seconds);
    std::vector<std::uint32_t> records;
    std::uint32_t first[Sampler::kSampledCascades] = {}, count[Sampler::kSampledCascades] = {};
    for (std::uint32_t c = 0; c < Sampler::kSampledCascades; ++c) append_mode_records(*sampler, phase, c, records, first[c], count[c]);
    if (records.empty()) records.assign(8, 0);
    r::BufferDesc bd;
    bd.size = records.size() * 4;
    bd.usage = r::BufferUsage::Storage;
    bd.memory = r::MemoryKind::Upload;
    bd.name = "water-probe-modes";
    const r::BufferHandle modes = dev.create_buffer(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(records.data()), records.size() * 4));
    const std::uint32_t pitch = r::texture_copy_pitch(n * 8);
    r::BufferDesc rd;
    rd.size = std::uint64_t{pitch} * n * Sampler::kSampledCascades;
    rd.usage = r::BufferUsage::CopyDest;
    rd.memory = r::MemoryKind::Readback;
    rd.name = "water-probe-readback";
    const r::BufferHandle readback = dev.create_buffer(rd);
    std::vector<r::TextureHandle> textures;
    r::CommandList* cl = dev.create_command_list(r::QueueType::Graphics, "water-mode-sum-probe");
    cl->begin();
    for (std::uint32_t c = 0; c < Sampler::kSampledCascades; ++c) {
        r::TextureHandle pair[2];
        for (r::TextureHandle& t : pair) {
            r::TextureDesc td;
            td.format = r::Format::RGBA16Float;
            td.width = td.height = n;
            td.usage = r::TextureUsage::Sampled | r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
            td.name = "water-probe-cascade";
            t = dev.create_texture(td);
            textures.push_back(t);
        }
        const r::TextureBarrier to_target[] = {{pair[0], r::ResourceState::Undefined, r::ResourceState::RenderTarget}, {pair[1], r::ResourceState::Undefined, r::ResourceState::RenderTarget}};
        cl->barrier(to_target, {});
        r::RenderPassDesc rp;
        rp.name = "water-mode-sum-probe";
        rp.color_count = 2;
        for (std::uint32_t k = 0; k < 2; ++k) { rp.colors[k].texture = pair[k]; rp.colors[k].load = r::LoadOp::Clear; std::fill(std::begin(rp.colors[k].clear), std::end(rp.colors[k].clear), 0.0f); }
        cl->begin_render_pass(rp);
        ModeSumPush push;
        push.scale = kReferenceSize / n;
        push.first = first[c];
        push.count = count[c];
        push.choppiness = state.choppiness;
        if (push.count > 0) draw_mode_sum(*cl, ms, modes, n, push);
        cl->end_render_pass();
        const r::TextureBarrier to_copy{pair[0], r::ResourceState::RenderTarget, r::ResourceState::CopySource};
        cl->barrier(std::span<const r::TextureBarrier>(&to_copy, 1), {});
        r::TextureRegion region;
        region.width = region.height = n;
        cl->copy_texture_to_buffer(pair[0], region, readback, std::uint64_t{pitch} * n * c, pitch);
    }
    cl->end();
    r::CommandList* lists[] = {cl};
    dev.wait(r::QueueType::Graphics, dev.submit(r::QueueType::Graphics, lists));
    const auto* mapped = static_cast<const std::uint8_t*>(dev.map(readback));
    if (mapped != nullptr) {
        displacement.assign(Sampler::kSampledCascades, std::vector<float>(std::size_t{n} * n * 4));
        for (std::uint32_t c = 0; c < Sampler::kSampledCascades; ++c)
            for (std::uint32_t y = 0; y < n; ++y)
                for (std::uint32_t x = 0; x < n * 4; ++x) {
                    std::uint16_t h;
                    std::memcpy(&h, mapped + std::uint64_t{pitch} * (std::uint64_t{n} * c + y) + x * 2, 2);
                    displacement[c][std::size_t{y} * n * 4 + x] = half_to_float(h);
                }
    }
    dev.unmap(readback);
    dev.destroy_command_list(cl);
    for (const r::TextureHandle t : textures) dev.destroy(t);
    dev.destroy(modes);
    dev.destroy(readback);
    destroy_mode_sum(dev, ms);
    if (mapped == nullptr) { error = "the cascades did not read back"; return false; }
    if (const std::string gpu = r::gpu_error_text(dev); !gpu.empty()) { error = gpu; return false; }
    return true;
}

bool read_cascades(rn::Renderer& r, std::vector<std::vector<std::uint16_t>>& displacement, std::vector<std::uint32_t>& sizes, std::uint32_t sea) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    return it != g_sources.end() && it->second->read(displacement, sizes, sea);
}

bool past_early_frames(rn::Renderer& r, ecs::World& world, const rn::RenderSettings& settings, std::vector<std::uint8_t>& pixels, std::string& error) {
    std::uint32_t early = render_stats(r).early_frames;
    if (early == 0) return true;
    for (int k = 0; k < 8; ++k) {
        if (!r.render_to_image(world, settings, pixels, error)) return false;
        const std::uint32_t now = render_stats(r).early_frames;
        if (now == early) break;
        early = now;
    }
    r.reset_history();
    return r.render_to_image(world, settings, pixels, error);
}

bool read_front_depth(rn::Renderer& r, std::vector<float>& depth, std::uint32_t& width, std::uint32_t& height, bool sided) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it == g_sources.end() || !it->second->read_front(depth, width, height)) return false;
    if (!sided) for (float& d : depth) d = std::fabs(d);  // below 0 the pre-pass holds a surface seen from below
    return true;
}

bool read_ocean_buffer(rn::Renderer& r, OceanBuffer which, std::vector<float>& out, std::uint32_t set, std::uint32_t sea) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    return it != g_sources.end() && it->second->read_buffer(which, set, sea, out);
}

void set_ocean_fft_stages(rn::Renderer& r, std::uint32_t stages) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it != g_sources.end()) it->second->set_fft_stages(stages);
}

RenderStats render_stats(const rn::Renderer& r) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    RenderStats s;
    if (it == g_sources.end()) return s;
    s.surfaces = it->second->drawn();
    s.falls = it->second->falls_seen();
    s.fall_draws = it->second->fall_draws();
    s.table_size = it->second->large_size();
    s.small_table_size = it->second->small_size();
    it->second->table_bytes(s.table_gpu_bytes, s.table_cpu_bytes);
    s.pipelines = it->second->pipelines();
    s.zone_sea = it->second->zone_seas() > 0;
    s.zone_seas = it->second->zone_seas();
    s.zone_sea_zones = it->second->zone_sea_zones();
    s.zone_sea_builds = it->second->zone_sea_builds();
    s.zone_sea_jobs = it->second->zone_sea_jobs();
    s.sea_stairs = it->second->sea_stairs();
    s.sea_stairs_ahead = it->second->sea_stairs_ahead();
    s.epoch_uploads = it->second->epoch_uploads();
    s.epoch_uploads_ahead = it->second->epoch_uploads_ahead();
    s.tier = static_cast<std::uint8_t>(it->second->tier());
    s.surface_detail = static_cast<std::uint8_t>(it->second->surface_detail());
    s.front_low = it->second->front_low();
    s.reflection = static_cast<std::uint8_t>(it->second->reflection());
    s.reflection_width = it->second->reflection_width();
    s.reflection_height = it->second->reflection_height();
    s.reflection_steps = it->second->reflection_steps();
    s.reflection_passes = it->second->reflection_passes();
    s.flow_fields = it->second->flow_fields();
    s.shore_fields = it->second->shore_passes();
    s.dry_volumes = it->second->dry_volumes();
    s.lens = it->second->lens();
    s.lens_height = it->second->lens_height();
    it->second->under_stats(s);
    s.dry_bytes = it->second->dry_bytes();
    s.dry_uploads = it->second->dry_uploads();
    s.flow_uploads = it->second->flow_uploads();
    s.ripple_maps = it->second->ripple_maps();
    s.ripple_probes = it->second->ripple_probes();
    s.surface_time = it->second->surface_timed();
    s.wake_tracks = it->second->wake().tracks();
    s.wake_texels = it->second->wake().texels();
    s.wake_textures = it->second->wake().built();
    s.wake_passes = it->second->wake().passes();
    s.wake_levels = it->second->wake().levels();
    s.wake_build_ms = it->second->wake().build_ms();
    s.wake_buffers = it->second->wake().frame_buffers();
    s.wake_ring_buffers = it->second->wake().ring_buffers();
    s.wake_patch_builds = it->second->wake_patch_builds();
    s.wake_patches = it->second->wake_patches();
    s.wake_patch_vertices = it->second->wake_patch_vertices();
    return s;
}

void set_screen_reflection(rn::Renderer& r, bool on) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it != g_sources.end()) it->second->set_screen_reflection(on);
}

void set_fall_parts(rn::Renderer& r, std::uint32_t parts) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    if (it != g_sources.end()) it->second->set_fall_parts(parts);
}

bool read_wake(rn::Renderer& r, std::uint32_t level, WakeLevelRead& out, std::uint32_t mip) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    return it != g_sources.end() && it->second->wake().read(level, out, mip);
}

bool read_front_normal(rn::Renderer& r, std::vector<float>& rgba, std::uint32_t& width, std::uint32_t& height) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    return it != g_sources.end() && it->second->read_front_normal(rgba, width, height);
}

bool read_shore_field(rn::Renderer& r, std::uint64_t camera, bool ground, rn::ShoreSurfFrame::Field& area, std::vector<float>& rgba) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    return it != g_sources.end() && it->second->read_shore_field(camera, ground, area, rgba);
}

bool read_reflection(rn::Renderer& r, std::vector<float>& rgba, std::uint32_t& width, std::uint32_t& height) {
    const std::lock_guard<std::mutex> lock(g_sources_mutex);
    const auto it = g_sources.find(&r);
    return it != g_sources.end() && it->second->read_reflection(rgba, width, height);
}

}  // namespace jage::water

namespace jage::water {
namespace {
// every renderer draws water once it is ready (the jage executable and players link this object whole)
void extension(renderer::Renderer& r, bool attach) {
    if (attach) attach_renderer(r);
    else detach_renderer(r);
}
// a river's sweep is its water surface: this renderer draws it, the spline renderer leaves it out
bool claims_river(ecs::World& w, ecs::Entity e) { const Water* wa = w.get_read<Water>(e); return wa != nullptr && wa->kind == WaterKind::River; }

// the shader census: what the first frame with water builds, and the water material, which the census asks in every form it draws in
void census(renderer::Renderer& r) {
    std::string dummy_err;
    bool dummy_fail = false;
    const bool compute = ocean_compute_supported(r.device(), nullptr, dummy_err, dummy_fail, false);
    for (const OceanStage& s : kOceanStages) if (compute || s.stage != shaders::Stage::Compute) r.queue_census_shader(request(r.device(), s.entry, s.stage));
    // the view inside the water: not on texture slot devices
    const bool inside = r.device().capabilities().binding != r::BindingModel::TextureSlots;
    if (inside) for (const OceanStage& s : kSidedStages) r.queue_census_shader(request(r.device(), s.entry, s.stage));
    if (!compute) {
        r.queue_census_shader(request(r.device(), "vsModeSum", shaders::Stage::Vertex, "ocean_modes.slang"));
        r.queue_census_shader(request(r.device(), "fsModeSum", shaders::Stage::Fragment, "ocean_modes.slang"));
        for (const OceanStage& s : {OceanStage{"vsBox", shaders::Stage::Vertex}, OceanStage{"fsBox2", shaders::Stage::Fragment}, OceanStage{"fsBox", shaders::Stage::Fragment}})
            r.queue_census_shader(request(r.device(), s.entry, s.stage, "box_mips.slang"));
    }
    (void)r.ask_fullscreen("water_reflection.slang", "fsReflect");
    // the shore field's passes where the device reads it (manual 37, "Shore surf")
    if (r.device().capabilities().binding != r::BindingModel::TextureSlots)
        for (const char* entry : {"fsShoreHeight", "fsShoreFill", "fsShoreSeed", "fsShoreFlood", "fsShoreField", "fsShoreSmooth", "fsShoreExposure"}) (void)r.ask_fullscreen("water_shore.slang", entry);
    r.queue_census_shader(request(r.device(), "vsWake", shaders::Stage::Vertex, "wake.slang"));
    r.queue_census_shader(request(r.device(), "fsWake", shaders::Stage::Fragment, "wake.slang"));
    if (r.device().capabilities().compute && r.device().capabilities().storage_textures &&
        r.device().supports_format(r::Format::RGBA16Float, r::TextureUsage::Sampled | r::TextureUsage::Storage))
        r.queue_census_shader(request(r.device(), "csWakeMips", shaders::Stage::Compute, "wake_mips.slang"));
    else {
        r.queue_census_shader(request(r.device(), "vsBox", shaders::Stage::Vertex, "box_mips.slang"));
        r.queue_census_shader(request(r.device(), "fsBox", shaders::Stage::Fragment, "box_mips.slang"));
    }
    r.flush_census_shaders();
    WaterSource* attached = nullptr;
    {
        const std::lock_guard<std::mutex> lock(g_sources_mutex);
        const auto it = g_sources.find(&r);
        if (it != g_sources.end()) attached = it->second.get();
    }
    std::unique_ptr<WaterSource> local;
    WaterSource& src = attached != nullptr ? *attached : *(local = std::make_unique<WaterSource>(r));
    src.finish_builds();
    (void)src.ensure_ready();
    (void)src.ensure_reflection();
    (void)src.ensure_wake();
    (void)src.ensure_shore();
    if (inside) (void)src.ensure_sided();
    // the water material in each of its programs: flow field, wake field, low surface detail, and shore surf where the device reads its field
    if (src.shore_capable()) r.census_shore_surf();
    const std::uint32_t programs = src.shore_capable() ? 16u : 8u;
    for (std::uint32_t v = 0; v < programs; ++v) {
        renderer::WaterSurfaceProperties look;
        look.flow_field = (v & 1u) != 0 ? 1 : 0;
        look.wake_field = (v & 2u) != 0 ? 1 : 0;
        look.surface_detail = (v & 4u) != 0 ? 1 : 2;
        look.surf_height = (v & 8u) != 0 ? 1.0f : 0.0f;
        r.census_material(water_material(look));
    }
    if (!src.inside_capable()) return;
    // with caustics at full surface detail, and the views of a camera in the water
    for (std::uint32_t v = 0; v < programs / 2; ++v) {
        renderer::WaterSurfaceProperties look;
        look.flow_field = (v & 1u) != 0 ? 1 : 0;
        look.wake_field = (v & 2u) != 0 ? 1 : 0;
        look.surf_height = (v & 4u) != 0 ? 1.0f : 0.0f;
        look.caustics = 1;
        r.census_material(water_material(look));
    }
    for (const auto& [view, detail] : {std::pair{renderer::WaterView::Medium, 1}, std::pair{renderer::WaterView::Medium, 2}, std::pair{renderer::WaterView::Below, 1},
                                       std::pair{renderer::WaterView::Below, 2}, std::pair{renderer::WaterView::Line, 2}}) {
        renderer::WaterSurfaceProperties look;
        look.view = static_cast<std::int32_t>(view);
        look.surface_detail = detail;
        r.census_material(water_material(look));
    }
}

// a river's falls (manual 37, "Waterfalls"), which any river may have: content without a sweep and water lists none of their programs
void fall_census(renderer::Renderer& r) {
    for (std::uint32_t v = 0; v < 2 * renderer::kWaterFallParts; ++v)
        r.census_material(renderer::add_water_fall(r.materials(), "water/census-fall-" + std::to_string(v), static_cast<renderer::WaterFallPart>(v / 2), (v & 1u) != 0, {}, r.textures().clamp_sampler()));
}

// the ocean beside dry volumes (manual 37, "Dry volumes"): content with a volume alone lists its programs
void dry_census(renderer::Renderer& r) {
    const bool slots = r.device().capabilities().binding == r::BindingModel::TextureSlots;
    for (const OceanStage& s : kDryStages) r.queue_census_shader(request(r.device(), s.entry, s.stage));
    r.flush_census_shaders();
    if (!slots) (void)r.ask_fullscreen("water_shore.slang", "fsShoreHeightDry");
    std::unique_ptr<WaterSource> local;
    WaterSource* src = nullptr;
    {
        const std::lock_guard<std::mutex> lock(g_sources_mutex);
        const auto it = g_sources.find(&r);
        if (it != g_sources.end()) src = it->second.get();
    }
    if (src == nullptr) { local = std::make_unique<WaterSource>(r); src = local.get(); }
    src->finish_builds();
    if (src->ensure_ready()) (void)src->ensure_dry();
    const std::uint32_t programs = src->shore_capable() ? 8u : 4u;
    for (std::uint32_t v = 0; v < programs; ++v) {
        renderer::WaterSurfaceProperties look;
        look.kind = renderer::WaterSurfaceKind::Ocean;
        look.dry_volumes = 1;
        look.wake_field = (v & 1u) != 0 ? 1 : 0;
        look.surface_detail = (v & 2u) != 0 ? 1 : 2;
        look.surf_height = (v & 4u) != 0 ? 1.0f : 0.0f;
        r.census_material(water_material(look));
        look.dry_volumes = 2;
        r.census_material(water_material(look));
    }
    if (!src->inside_capable()) return;
    for (std::uint32_t v = 0; v < programs / 2; ++v) {
        renderer::WaterSurfaceProperties look;
        look.kind = renderer::WaterSurfaceKind::Ocean;
        look.dry_volumes = 1;
        look.wake_field = (v & 1u) != 0 ? 1 : 0;
        look.surf_height = (v & 2u) != 0 ? 1.0f : 0.0f;
        look.caustics = 1;
        r.census_material(water_material(look));
        look.dry_volumes = 2;
        r.census_material(water_material(look));
    }
}

void bank_census(renderer::Renderer& r) { if (const auto* s = r.census_settings(); s == nullptr || s->water_wet_banks) r.census_wet_surfaces(); }
[[maybe_unused]] const bool g_extension = (renderer::register_renderer_extension(&extension), renderer::register_form_census(&bank_census, {"Ocean", "Water"}), renderer::register_shader_census(&census, {"Ocean", "Water", "WakeEmitter"}), renderer::register_shader_census(&dry_census, {"WaterExcluder", "SplineMouth"}), renderer::register_shader_census(&fall_census, {"SplineSweep+Water"}), spline::claim_sweeps(&claims_river), true);
void ocean_tier_state(const renderer::QualityRequest&, const renderer::QualityResolution&, renderer::QualityState& s) {
    s.state = "auto";
    s.source = renderer::QualitySource::Component;
    s.reason = "per Ocean entity; auto takes Weather.tier, then the profile's water and weather tier";
}
bool ocean_tier_off(ecs::World& w, const renderer::RenderSettings& s) {
    bool changed = false;
    const weather::Weather* we = weather::find_weather(w);
    const auto own = we != nullptr ? static_cast<renderer::WaterWeatherTier>(we->tier) : renderer::WaterWeatherTier::Auto;
    const bool low = renderer::resolve_water_weather_tier(own, s) == renderer::WaterWeatherTier::Low;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<Ocean>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks())
        for (Ocean& x : v.get<Ocean>()) {
            if (x.tier == OceanTier::Low || (x.tier == OceanTier::Auto && low)) continue;
            x.tier = OceanTier::Low;
            changed = true;
        }
    return changed;
}
}  // namespace

JAGE_RENDER_FEATURE_KEY(.key = "water.ocean_tier", .subsystem = "water", .binding = "Ocean.tier over Weather.tier and the profile's water_weather_tier",
                        .states = "low|medium|high|auto", .off = "low", .sw = renderer::SwitchKind::Component, .cost = renderer::CostClass::PerPixel,
                        .status = renderer::OffStatus::Coherent, .off_image = "the low tier: the probe in place of the screen reflection, the small grid",
                        .evidence = "water.tiers.fallback, water.render.agreement", .cost_note = "manual 37 \"Cost per tier\"", .state = &ocean_tier_state, .set_off = &ocean_tier_off);
}  // namespace jage::water
