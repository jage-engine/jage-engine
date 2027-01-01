// The mist (manual 38, "Mist"): the maps from above, the volume a haze is read from, the march through a body of fog, its history and the composite.
#include "jage/renderer/camera_depth.hpp"
#include "mist.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#include <functional>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/weather/weather.hpp"

namespace jage::weather::detail {
namespace {
namespace r = rhi;
namespace rg = rendergraph;
namespace rn = renderer;

constexpr std::uint32_t kMapSize = 512;       // texels along the map's edge
constexpr float kMapTexel = 32.0f;            // metres
constexpr float kBodyTexels = 5.0f;           // the map's texels a swell of the body spans at least to be read from its own map
constexpr float kBodyDrift = 2.0f;            // m the wind carries the body before its map is drawn anew
constexpr float kMarchFar = 7000.0f;          // m, inside the map around the camera
constexpr std::uint32_t kSpan = 2;            // pixels per march texel along each axis
constexpr std::uint32_t kHistoryFrames = 32;  // the frames a pixel's history spans
constexpr std::size_t kWaters = 16, kSources = 16;  // mirror mist.slang
constexpr std::uint32_t kSlices = 64, kTiles = 8, kGroup = 8;  // the volume's, as jage_shafts.slang reads it
constexpr float kBankPace = 0.25f;            // the share of the wind at 10 m that carries the banks near the ground
constexpr float kDetailPace = 0.36f;          // and their detail, so a bank changes shape as it goes
constexpr float kDetailRise = 0.35f;          // m/s
constexpr std::uint32_t kBankTexels = 512, kBankCells = 16;      // the banks' noise tile along an edge; the cells mirror mist.slang
constexpr std::uint32_t kDetailTexels = 128, kDetailCells = 8;   // the detail's
constexpr float kSourceWind = 0.5f;           // the share of the wind at 10 m that carries a source's mist away
constexpr int kSampleOrder[4][2] = {{0, 0}, {1, 1}, {1, 0}, {0, 1}};

struct WaterBox { float place[4], level[4]; };
struct SourceBlock { float place[4], flow[4], body[4]; };
struct MistParams {
    float camera[4], right[4], up[4], forward[4], sun_dir[4], sun_irradiance[4], ambient_top[4], ambient_low[4], sky_sun[4];
    float air[4], air_heights[4], fog_layer[4], target[4], map[4], map_size[4], origin[4], shape[4], patches[4], drift[4], march[4];
    std::uint32_t noise[4];
    float prev_view_projection[16], projection[16], levels[4], history[4], frame[4], sample[4];
    rn::LightShaftsBlock shafts;
    float zones[4];
    rn::WeatherZoneGpu zone[rn::kWeatherZones];
    WaterBox water[kWaters];
    float zone_mist[rn::kWeatherZones][4];
    float sources[4];
    SourceBlock source[kSources];
};
static_assert(sizeof(MistParams) == 25 * 16 + 128 + 64 + 16 + 16 * sizeof(rn::WeatherZoneGpu) + 16 * 32 + 16 * 16 + 16 + 16 * 48, "MistParams mirrors mist.slang");
struct MistPush { std::uint32_t depth = 0, mist = 0, mist_depth = 0, sampler = 0, sky_view = 0, linear_sampler = 0, history = 0, history_aux = 0; float exposure = 1; std::uint32_t water = 0, water_side = 0, map = 0, volume = 0, media = 0, unused[2] = {}; };
static_assert(sizeof(MistPush) == 64, "MistPush mirrors mist.slang");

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

struct Stage {
    shaders::CompileResult result;
    std::vector<r::ShaderBinding> bindings;
    std::unique_ptr<r::ShaderObject> object;
    [[nodiscard]] std::uint32_t slot(std::string_view name = "gMist") const { for (const r::ShaderBinding& b : bindings) if (b.name == name) return b.slot; return r::kNoParameterSlot; }
};

constexpr std::string_view kVolumeKernel = "csVolume";
constexpr std::string_view kStages[] = {"vsMain", "fsGround", "fsPool", "fsMap", "fsBody", "fsMarch", "fsHistory", "fsComposite", "fsCompositeOverWater"};

shaders::CompileRequest request(r::Device& dev, std::string_view entry) {
    shaders::CompileRequest req;
    req.source_path = platform::join(platform::join(shaders::engine_library_path(), "weather"), "mist.slang");
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "rhi"));
    req.search_paths.push_back(platform::join(shaders::engine_library_path(), "renderer"));
    req.entry = std::string(entry);
    req.stage = entry == "vsMain" ? shaders::Stage::Vertex : entry == kVolumeKernel ? shaders::Stage::Compute : shaders::Stage::Fragment;
    req.target = r::shader_target(dev);
    req.site = "weather/mist.cpp";
    return req;
}

bool compile(r::Device& dev, std::string_view entry, Stage& out, std::string& error) {
    const shaders::UncheckedAnswers for_a_frame;
    out.result = shaders::compile(request(dev, entry));
    if (!out.result.ok) { error = "mist.slang " + std::string(entry) + ": " + out.result.diagnostics; return false; }
    for (const shaders::Binding& b : out.result.bindings) out.bindings.push_back(r::ShaderBinding{b.name, binding_kind(b.kind), b.set, b.slot, b.size, b.writable});
    r::ShaderDesc sd;
    sd.stage = entry == "vsMain" ? r::ShaderStage::Vertex : entry == kVolumeKernel ? r::ShaderStage::Compute : r::ShaderStage::Fragment;
    sd.code = out.result.code;
    sd.entry = shaders::entry_function_name(entry);
    sd.bindings = out.bindings;
    if (out.result.threadgroup.size() == 3) for (int i = 0; i < 3; ++i) sd.threadgroup[i] = out.result.threadgroup[static_cast<std::size_t>(i)];
    sd.code_hash = out.result.key;
    sd.name = "weather-mist";
    out.object = dev.create_shader(sd);
    if (out.object == nullptr) error = "create_shader failed for mist.slang " + std::string(entry);
    return out.object != nullptr;
}

void set4(float (&dst)[4], float x, float y, float z, float w) { dst[0] = x; dst[1] = y; dst[2] = z; dst[3] = w; }
float wrapped(double metres) { return static_cast<float>(std::fmod(metres, 1048576.0)); }

// The noise tiles: value noise on lattices that wrap, on the processor, so every backend reads the same banks.
std::uint32_t mixed(std::uint32_t x) {
    x ^= x >> 16u; x *= 0x7feb352du;
    x ^= x >> 15u; x *= 0x846ca68bu;
    return x ^ (x >> 16u);
}
struct Lattice {
    std::uint32_t low = 0, high = 0;
    float t = 0;
    Lattice(float v, std::uint32_t period) {
        const float at = std::floor(v), f = v - at;
        const std::int32_t n = static_cast<std::int32_t>(period), cell = static_cast<std::int32_t>(at);
        low = static_cast<std::uint32_t>((cell % n + n) % n);
        high = low + 1 == period ? 0 : low + 1;
        t = f * f * f * (f * (f * 6.0f - 15.0f) + 10.0f);
    }
};
float tiled(const Lattice& x, const Lattice& y, std::uint32_t seed) {
    const auto corner = [seed](std::uint32_t i, std::uint32_t j) { return static_cast<float>(mixed(i * 0x9e3779b1u + mixed(j * 0x85ebca77u + seed)) >> 8u) * (1.0f / 16777216.0f); };
    const float a = std::lerp(corner(x.low, y.low), corner(x.high, y.low), x.t), b = std::lerp(corner(x.low, y.high), corner(x.high, y.high), x.t);
    return std::lerp(a, b, y.t);
}
// a value from 0 to 1 as a half float
std::uint16_t half_of(float v) {
    if (!(v > 6.2e-5f)) return 0;
    int e = 0;
    const float m = std::frexp(std::min(v, 1.0f), &e);
    return static_cast<std::uint16_t>(static_cast<std::uint32_t>(e + 14) * 1024u + static_cast<std::uint32_t>((m * 2.0f - 1.0f) * 1024.0f + 0.5f));
}
// three octaves whose place slow eddies push about, spread so that every value from 0 to 1 covers the same area
std::vector<std::uint16_t> bank_tile() {
    std::vector<float> sums(std::size_t{kBankTexels} * kBankTexels);
    const float texel = static_cast<float>(kBankCells) / static_cast<float>(kBankTexels);
    for (std::uint32_t j = 0; j < kBankTexels; ++j)
        for (std::uint32_t i = 0; i < kBankTexels; ++i) {
            const float x = (static_cast<float>(i) + 0.5f) * texel, y = (static_cast<float>(j) + 0.5f) * texel;
            const Lattice ex(x * 2.0f + 0.3f, kBankCells * 2), ey(y * 2.0f + 0.7f, kBankCells * 2);
            const float qx = x + 0.3f * (tiled(ex, ey, 11) - 0.5f), qy = y + 0.3f * (tiled(ex, ey, 12) - 0.5f);
            float sum = 0, share = 1, scale = 1;
            for (std::uint32_t o = 0; o < 3; ++o, scale *= 2, share *= 0.4f) {
                const float off = static_cast<float>(o) * 0.37f;
                sum += share * tiled(Lattice(qx * scale + off, kBankCells << o), Lattice(qy * scale + off, kBankCells << o), 5 + o * 31);
            }
            sums[std::size_t{j} * kBankTexels + i] = sum;
        }
    std::vector<float> sorted = sums;
    std::sort(sorted.begin(), sorted.end());
    std::vector<std::uint16_t> out(sums.size());
    for (std::size_t k = 0; k < sums.size(); ++k) out[k] = half_of(static_cast<float>(std::lower_bound(sorted.begin(), sorted.end(), sums[k]) - sorted.begin()) / static_cast<float>(sums.size()));
    return out;
}
// per texel the sums of one to four octaves, the missing ones at their mean
std::vector<std::uint8_t> detail_tile() {
    constexpr std::uint32_t n = kDetailTexels;
    std::vector<std::uint8_t> out(std::size_t{n} * n * n * 4);
    std::vector<Lattice> at;
    std::vector<float> plane(std::size_t{n} * n * 2);
    std::vector<float> sums(std::size_t{n} * n * n, 0.5f);
    float share = 0.5f / 0.9375f;
    for (std::uint32_t o = 0; o < 4; ++o, share *= 0.5f) {
        const std::uint32_t period = kDetailCells << o;
        at.clear();
        for (std::uint32_t i = 0; i < n; ++i) at.emplace_back((static_cast<float>(i) + 0.5f) * static_cast<float>(period) / static_cast<float>(n) + static_cast<float>(o) * 0.37f, period);
        // two lattice planes at a time, each kept while the slices between them last
        std::uint32_t held[2] = {~0u, ~0u};
        for (std::uint32_t z = 0; z < n; ++z) {
            const std::uint32_t wanted[2] = {at[z].low, at[z].high};
            for (std::size_t k = 0; k < 2; ++k) {
                if (held[k] == wanted[k]) continue;
                held[k] = wanted[k];
                const std::uint32_t seed = mixed(wanted[k] * 0xc2b2ae3du + 97 + o * 31);
                for (std::uint32_t y = 0; y < n; ++y) for (std::uint32_t x = 0; x < n; ++x) plane[(k * n + y) * n + x] = tiled(at[x], at[y], seed);
            }
            for (std::size_t p = 0; p < std::size_t{n} * n; ++p) {
                float& sum = sums[std::size_t{z} * n * n + p];
                sum += share * (std::lerp(plane[p], plane[std::size_t{n} * n + p], at[z].t) - 0.5f);
                out[(std::size_t{z} * n * n + p) * 4 + o] = static_cast<std::uint8_t>(std::clamp(sum, 0.0f, 1.0f) * 255.0f + 0.5f);
            }
        }
    }
    return out;
}

// a device that writes the volume: without it the blended surfaces stay in front of the mist
bool volume_capable(const r::Device& device) {
    const r::Capabilities& caps = device.capabilities();
    return caps.compute && caps.compute_buffers && caps.storage_textures && caps.binding != r::BindingModel::TextureSlots &&
           device.supports_format(r::Format::RGBA16Float, r::TextureUsage::Storage | r::TextureUsage::Sampled | r::TextureUsage::SampledLinear);
}

// The sources nearest the eye for their size, with the wind in their way.
std::uint32_t place_sources(std::span<rn::AirSource> found, const float (&eye)[3], const MistFrame& m, const float (&forward)[4], SourceBlock (&out)[kSources]) {
    const auto apart = [&](const rn::AirSource& s) { const float x = s.x - eye[0], y = s.y - eye[1], z = s.z - eye[2]; return (x * x + y * y + z * z) / std::max(s.radius * s.radius, 1e-4f); };
    std::stable_sort(found.begin(), found.end(), [&](const rn::AirSource& a, const rn::AirSource& b) { return apart(a) < apart(b); });
    std::uint32_t count = 0;
    for (const rn::AirSource& s : found) {
        if (count == kSources) break;
        if (!(s.radius > 0) || !(s.amount > 0) || !(s.life > 0)) continue;
        const float v[3] = {s.velocity[0] + m.wind[0] * kSourceWind, s.velocity[1], s.velocity[2] + m.wind[1] * kSourceWind};
        const float speed = std::max(std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]), 0.05f), way = std::max(speed * s.life, s.radius);
        // nothing of one behind the eye is drawn
        const float middle[3] = {s.x + v[0] / speed * way * 0.5f - eye[0], s.y + v[1] / speed * way * 0.5f - eye[1], s.z + v[2] / speed * way * 0.5f - eye[2]};
        if (middle[0] * forward[0] + middle[1] * forward[1] + middle[2] * forward[2] < -(0.5f * way + s.radius + kMistSpread * way)) continue;
        SourceBlock& b = out[count++];
        set4(b.place, s.x, s.y, s.z, s.radius);
        set4(b.flow, v[0] / speed, v[1] / speed, v[2] / speed, way);
        // the profile (1 - q)^2 holds a third of a full disc
        const float mouth = 3.0f * s.amount / (3.14159265f * s.radius * s.radius * speed);
        set4(b.body, mouth / std::max(m.density, 1e-6f), wrapped(static_cast<double>(speed) * m.seconds), kMistSpread, 0);
    }
    return count;
}

class MistFeature final : public MistDraw {
public:
    explicit MistFeature(std::shared_ptr<MistFrame> frame) : frame_(std::move(frame)) { active = false; }
    ~MistFeature() override { release(); }
    [[nodiscard]] std::string_view name() const noexcept override { return kMistFeatureName; }
    [[nodiscard]] bool wanted_by(const rn::RenderSettings& settings) const noexcept override { return settings.effects.fog; }
    [[nodiscard]] rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingSkybox; }
    void record(rn::FeatureFrame& f) override;
    [[nodiscard]] bool composites_over_water(rn::FeatureFrame& f) override { return draws(f); }
    [[nodiscard]] rn::PassDraw record_over_water(rn::FeatureFrame& f) override;
    [[nodiscard]] std::uint32_t still_frames() const noexcept override { return marched_ ? kHistoryFrames + 4u : 1u; }
    void reset_history() noexcept override { ++resets_; }
    void rest() noexcept override { free_history(); free_volume(); free_maps(); }
    void retire_maps(std::uint32_t frame) override {
        std::erase_if(maps_, [&](const auto& m) {
            if (frame - m->used <= 2u) return false;
            destroy_maps(*m);
            return true;
        });
    }
    std::uint32_t volume(rn::Renderer& renderer) override;
    void warm(r::Device& dev, std::uint32_t samples) override {
        if (device_ == nullptr) {
            device_ = &dev;
            ok_ = make_programs(dev);
        }
        if (ok_) (void)composite_pipeline(dev, samples);
    }

private:
    [[nodiscard]] bool draws(rn::FeatureFrame& f) const { return frame_->on && ready_this_frame_ && !f.camera.camera.orthographic && f.renderer.water_frame().under.lens != rn::WaterLens::Under; }
    // a still waits for what a frame in play leaves out until the worker has it
    bool ready(rn::Renderer& renderer) {
        if (build_.done()) return ok_;
        r::Device& dev = renderer.device();
        const bool threaded = core::on_frame_thread() || r::lazy_pipelines_off_frame(dev);
        if (!build_.started()) {
            device_ = &dev;
            if (!build_.start_on_worker([this, d = &dev, threaded] {
                ok_ = make_programs(*d) && make_noise(*d);
                if (!ok_ || !threaded) return;
                for (const std::uint32_t s : {1u, 2u, 4u, 8u}) if (r::supported_samples(d->capabilities(), s) == s) (void)composite_pipeline(*d, s);
            })) return false;
        }
        if (core::on_frame_thread() || (threaded && !renderer.whole_frames())) {
            if (build_.ready(dev, {})) return ok_;
            frame_->waits = true;
            return false;
        }
        const core::LoadWait load_wait("the mist's pipelines and noise");
        build_.wait();
        return ok_;
    }
    void free_volume() {
        for (Volume& v : volumes_) {
            if (device_ != nullptr && v.texture.valid()) device_->destroy(v.texture);
            v = {};
        }
        made_[0] = made_[1] = 0;
    }
    struct Maps {
        r::TextureHandle map, body;
        std::uint64_t key = 0, body_key = 0, camera = 0;
        std::uint32_t used = 0;
        bool shared = false;
    };
    void destroy_maps(const Maps& m) {
        if (m.map.valid()) device_->destroy(m.map);
        if (m.body.valid()) device_->destroy(m.body);
    }
    void free_maps() {
        for (const auto& m : maps_) destroy_maps(*m);
        maps_.clear();
    }
    Maps& maps_for(std::uint64_t key, std::uint64_t camera, std::uint32_t frame) {
        Maps* own = nullptr;
        Maps* idle = nullptr;
        for (const auto& m : maps_) {
            if (m->key == key) {
                m->shared = m->used == frame;
                m->camera = camera;
                m->used = frame;
                return *m;
            }
            if (frame - m->used > 1u) idle = m.get();
            else if (!m->shared && m->camera == camera && m->used != frame) own = m.get();
        }
        // A camera leaving a shared corner must not overwrite the map of one that stays.
        if (!own) own = idle;
        if (!own) own = maps_.emplace_back(std::make_unique<Maps>()).get();
        own->shared = false;
        own->camera = camera;
        own->used = frame;
        return *own;
    }
    bool map_texture(r::TextureHandle& map, std::string_view name);
    // what the map is drawn from: its place, the waters, the light's way in steps of a tenth of a degree, the terrain's block
    static std::uint64_t map_key(const MistParams& p, std::uint64_t terrain) {
        std::int32_t light[3];
        for (int k = 0; k < 3; ++k) light[k] = core::saturate_cast<std::int32_t>(std::round(p.sun_dir[k] * 573.0f));
        std::uint64_t h = core::xxh64(light, sizeof light, terrain);
        h = core::xxh64(p.map, sizeof p.map, h);
        h = core::xxh64(p.origin, sizeof p.origin, h);
        h = core::xxh64(p.water, sizeof p.water, h);
        return std::max<std::uint64_t>(core::xxh64(&p.march[3], sizeof p.march[3], h), 1);
    }
    // what the body's map is drawn from beside that: its shape and size, and the wind's way
    static std::uint64_t body_key(const MistParams& p, std::uint64_t map) {
        const std::int32_t way[2] = {core::saturate_cast<std::int32_t>(std::floor(p.drift[0] / kBodyDrift)), core::saturate_cast<std::int32_t>(std::floor(p.drift[1] / kBodyDrift))};
        std::uint64_t h = core::xxh64(p.shape, sizeof p.shape, map);
        h = core::xxh64(p.patches, sizeof p.patches, h);
        return std::max<std::uint64_t>(core::xxh64(way, sizeof way, h), 1);
    }
    // the build's own thread runs this: the frame reads nothing it writes before build_ is done
    bool make_programs(r::Device& dev);
    bool make_noise(r::Device& dev);
    r::PipelineHandle fullscreen(r::Device& dev, const Stage& fs, std::string_view name, std::initializer_list<r::Format> formats);
    r::PipelineHandle composite_pipeline(r::Device& dev, std::uint32_t samples);
    r::PipelineHandle over_water_pipeline(rn::Renderer& renderer, const rn::PassTargets& targets);
    void free_history() {
        if (device_ == nullptr) return;
        for (int k = 0; k < 2; ++k) {
            if (history_[k].valid()) device_->destroy(history_[k]);
            if (aux_[k].valid()) device_->destroy(aux_[k]);
            history_[k] = aux_[k] = {};
        }
        if (march_.valid()) device_->destroy(march_);
        if (march_depth_.valid()) device_->destroy(march_depth_);
        march_ = march_depth_ = {};
        march_state_ = r::ResourceState::Common;
        frames_ = jitter_frame_ = 0;
        width_ = height_ = 0;
    }
    void release() {
        if (build_.pending()) {
            const core::LoadWait load_wait("the mist's pipelines and noise");
            build_.reset();
        }
        if (device_ == nullptr) return;
        for (r::PipelineHandle p : {ground_pipeline_, pool_pipeline_, map_pipeline_, body_pipeline_, march_pipeline_, history_pipeline_, volume_pipeline_}) if (p.valid()) device_->destroy(p);
        for (auto& [k, p] : composite_pipelines_) if (p.valid()) device_->destroy(p);
        for (auto& [k, p] : over_water_pipelines_) p->release();
        free_history();
        free_volume();
        free_maps();
        if (banks_.valid()) device_->destroy(banks_);
        if (detail_.valid()) device_->destroy(detail_);
        banks_ = detail_ = {};
    }
    // a pass over a whole target: the constants, what it reads and the push made from the reads' indices
    using Push = std::function<MistPush(rg::PassContext&)>;
    void pass(rn::FeatureFrame& f, std::string_view name, r::PipelineHandle pipe, const Stage& fs, std::vector<rg::PassAttachment> colors, std::vector<rg::TextureId> reads, std::uint32_t w, std::uint32_t h, Push push, const rn::SunLevels& sun = {});
    struct Composite {
        const rg::Graph* graph = nullptr;
        std::uint64_t declaration = 0;
        r::PipelineHandle over_water;
        rg::TextureId mist, depth, water, volume;
        std::uint32_t point = 0, linear = 0;
        float exposure = 1;
    };
    std::shared_ptr<MistFrame> frame_;
    r::Device* device_ = nullptr;  // the frame's: the build does not write it
    bool ok_ = false, ready_this_frame_ = false, marched_ = false;
    Stage vs_, ground_fs_, pool_fs_, map_fs_, body_fs_, march_fs_, history_fs_, composite_fs_, over_water_fs_, volume_cs_;
    // what the blended surfaces read, and the haze alone while there are sources too
    struct Volume { r::TextureHandle texture; r::ResourceState state = r::ResourceState::Undefined; };
    Volume volumes_[2];
    bool volume_texture(Volume& v, std::string_view name);
    std::vector<std::unique_ptr<Maps>> maps_;
    r::TextureHandle banks_, detail_;
    std::uint32_t made_[2] = {0, 0};
    r::PipelineHandle volume_pipeline_, ground_pipeline_, pool_pipeline_, map_pipeline_, body_pipeline_, march_pipeline_, history_pipeline_;
    std::unordered_map<std::uint32_t, r::PipelineHandle> composite_pipelines_;
    std::vector<std::pair<std::array<std::uint32_t, 6>, std::unique_ptr<r::LazyPipeline>>> over_water_pipelines_;
    std::deque<std::string> names_;
    rg::BufferId params_;
    r::TextureHandle history_[2], aux_[2];
    r::TextureHandle march_, march_depth_;
    r::ResourceState march_state_ = r::ResourceState::Common;
    r::ResourceState history_state_[2] = {r::ResourceState::Common, r::ResourceState::Common}, aux_state_[2] = {r::ResourceState::Common, r::ResourceState::Common};
    std::uint32_t width_ = 0, height_ = 0, current_ = 0, frames_ = 0, jitter_frame_ = 0, last_frame_ = 0, resets_ = 0, resets_seen_ = 0;
    float ev_ = 0, last_drift_[2] = {0, 0};
    Composite over_water_{};
    r::OffFrameBuild build_;  // last: destroyed first
};

r::PipelineHandle MistFeature::fullscreen(r::Device& dev, const Stage& fs, std::string_view name, std::initializer_list<r::Format> formats) {
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs_.object.get();
    pd.fragment = fs.object.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_count = static_cast<std::uint32_t>(formats.size());
    std::copy(formats.begin(), formats.end(), pd.color_formats);
    pd.name = name;
    return dev.create_graphics_pipeline(pd);
}

bool MistFeature::make_programs(r::Device& dev) {
    std::string error;
    Stage* const stages[] = {&vs_, &ground_fs_, &pool_fs_, &map_fs_, &body_fs_, &march_fs_, &history_fs_, &composite_fs_, &over_water_fs_};
    static_assert(std::size(stages) == std::size(kStages));
    for (std::size_t i = 0; i < std::size(kStages); ++i)
        if (!compile(dev, kStages[i], *stages[i], error)) { core::emit(core::Severity::Error, "weather", "the mist's shaders did not build: " + error); return false; }
    ground_pipeline_ = fullscreen(dev, ground_fs_, "weather-mist-ground", {r::Format::RG32Float});
    pool_pipeline_ = fullscreen(dev, pool_fs_, "weather-mist-pool", {r::Format::RGBA16Float});
    map_pipeline_ = fullscreen(dev, map_fs_, "weather-mist-map", {r::Format::RGBA16Float});
    body_pipeline_ = fullscreen(dev, body_fs_, "weather-mist-body", {r::Format::RGBA16Float});
    march_pipeline_ = fullscreen(dev, march_fs_, "weather-mist-march", {r::Format::RGBA16Float, r::Format::RG32Float});
    history_pipeline_ = fullscreen(dev, history_fs_, "weather-mist-history", {r::Format::RGBA16Float, r::Format::RG16Float});
    for (const r::PipelineHandle p : {ground_pipeline_, pool_pipeline_, map_pipeline_, body_pipeline_, march_pipeline_, history_pipeline_})
        if (!p.valid()) { core::emit(core::Severity::Error, "weather", "the mist's pipelines did not build"); return false; }
    if (volume_capable(dev)) {
        if (!compile(dev, kVolumeKernel, volume_cs_, error)) { core::emit(core::Severity::Error, "weather", "the mist's volume did not build: " + error); return false; }
        r::ComputePipelineDesc cd;
        cd.compute = volume_cs_.object.get();
        cd.name = "weather-mist-volume";
        volume_pipeline_ = dev.create_compute_pipeline(cd);
        if (!volume_pipeline_.valid()) { core::emit(core::Severity::Error, "weather", "the mist's volume pipeline did not build"); return false; }
    }
    return true;
}

bool MistFeature::make_noise(r::Device& dev) {
    const core::LoadWait load_wait("the mist's noise tiles");
    const std::vector<std::uint16_t> banks = bank_tile();
    r::TextureDesc td;
    td.width = td.height = kBankTexels;
    td.format = r::Format::R16Float;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopyDest;
    td.upload_state = r::ResourceState::ShaderRead;
    td.name = "weather-mist-banks";
    banks_ = dev.create_texture(td, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(banks.data()), banks.size() * sizeof banks[0]));
    if (!banks_.valid()) { core::emit(core::Severity::Error, "weather", "the mist's noise did not build"); return false; }
    td.type = r::TextureType::Texture3D;
    td.width = td.height = td.depth = kDetailTexels;
    td.format = r::Format::RGBA8Unorm;
    td.name = "weather-mist-detail";
    detail_ = dev.create_texture(td, detail_tile());
    if (!detail_.valid()) { core::emit(core::Severity::Error, "weather", "the mist's detail did not build"); return false; }
    return true;
}

bool MistFeature::volume_texture(Volume& v, std::string_view name) {
    if (v.texture.valid()) return true;
    r::TextureDesc td;
    td.width = made_[0] * kTiles; td.height = made_[1] * (kSlices / kTiles);
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::Storage | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    td.name = name;
    v = {device_->create_texture(td), r::ResourceState::Undefined};
    return v.texture.valid();
}
bool MistFeature::map_texture(r::TextureHandle& map, std::string_view name) {
    if (map.valid()) return true;
    r::TextureDesc td;
    td.width = td.height = kMapSize;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    td.name = name;
    map = device_->create_texture(td);
    return map.valid();
}

std::uint32_t MistFeature::volume(rn::Renderer& renderer) {
    ready_this_frame_ = frame_->on && ready(renderer);
    if (!ready_this_frame_ || !volume_pipeline_.valid()) return 0;
    r::Device& dev = renderer.device();
    const std::uint32_t w = frame_->froxels[0], h = frame_->froxels[1];
    if (w == 0 || h == 0) { free_volume(); return 0; }
    if (made_[0] != w || made_[1] != h) free_volume();
    made_[0] = w; made_[1] = h;
    return volume_texture(volumes_[0], "weather-mist-volume") ? dev.bindless_index(volumes_[0].texture) + 1u : 0u;
}

void blend_over(r::GraphicsPipelineDesc& pd) {
    pd.blend[0].enabled = true;
    pd.blend[0].src_color = r::BlendFactor::One;
    pd.blend[0].dst_color = r::BlendFactor::SrcAlpha;
    pd.blend[0].src_alpha = r::BlendFactor::Zero;
    pd.blend[0].dst_alpha = r::BlendFactor::One;
}

r::PipelineHandle MistFeature::composite_pipeline(r::Device& dev, std::uint32_t samples) {
    const auto [it, fresh] = composite_pipelines_.try_emplace(samples);
    if (fresh) {
        r::GraphicsPipelineDesc pd;
        pd.vertex = vs_.object.get();
        pd.fragment = composite_fs_.object.get();
        pd.raster.cull = r::CullMode::None;
        pd.color_count = 1;
        pd.color_formats[0] = r::Format::RGBA16Float;
        blend_over(pd);
        pd.samples = samples;
        pd.name = "weather-mist-composite";
        it->second = dev.create_graphics_pipeline(pd);
        if (!it->second.valid()) core::emit(core::Severity::Error, "weather", "the mist's composite pipeline did not build");
    }
    return it->second;
}

r::PipelineHandle MistFeature::over_water_pipeline(rn::Renderer& renderer, const rn::PassTargets& t) {
    if (t.count == 0 || t.count > 3) return {};
    const auto take = [&](const r::LazyPipeline& p) {
        if (renderer.whole_frames() || p.ready_off_frame()) return p.get();
        frame_->waits = frame_->waits || !p.failed();
        return r::PipelineHandle{};
    };
    const std::array<std::uint32_t, 6> key{t.samples, t.count, static_cast<std::uint32_t>(t.colors[0]), static_cast<std::uint32_t>(t.colors[1]), static_cast<std::uint32_t>(t.colors[2]), static_cast<std::uint32_t>(t.depth)};
    for (const auto& [k, p] : over_water_pipelines_) if (k == key) return take(*p);
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs_.object.get();
    pd.fragment = over_water_fs_.object.get();
    pd.raster.cull = r::CullMode::None;
    pd.color_count = t.count;
    for (std::uint32_t k = 0; k < t.count; ++k) pd.color_formats[k] = t.colors[k];
    blend_over(pd);
    for (std::uint32_t k = 1; k < t.count; ++k) pd.blend[k].write_mask = 0;
    pd.depth_format = t.depth;
    pd.depth.test = true;
    pd.depth.compare = rn::camera_depth(renderer.device()).nearer_equal();
    pd.depth.write = false;
    pd.samples = t.samples;
    pd.name = "weather-mist-over-water";
    r::LazyPipeline& p = *over_water_pipelines_.emplace_back(key, std::make_unique<r::LazyPipeline>()).second;
    p.describe(renderer.device(), pd);
    return take(p);
}

void MistFeature::pass(rn::FeatureFrame& f, std::string_view name, r::PipelineHandle pipe, const Stage& fs, std::vector<rg::PassAttachment> colors, std::vector<rg::TextureId> reads, std::uint32_t w, std::uint32_t h, Push push, const rn::SunLevels& sun) {
    names_.emplace_back(name);
    rg::PassDesc p;
    p.name = names_.back();
    p.colors = std::move(colors);
    p.reads = {rg::ResourceUse{params_, rg::Access::ShaderRead}};
    for (const rg::TextureId t : reads) if (t.valid()) p.reads.push_back(rg::ResourceUse{t, rg::Access::ShaderRead});
    if (sun.on) p.reads.push_back(rg::ResourceUse{sun.atlas, rg::Access::ShaderRead});
    p.execute = [pipe, slot = fs.slot(), camera = fs.slot("gCamera"), records = fs.slot("gShadows"), sun, params = params_, w, h, push = std::move(push)](rg::PassContext& ctx) {
        ctx.list.set_viewport(r::Viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1});
        ctx.list.set_scissor(r::Rect{0, 0, w, h});
        ctx.list.set_pipeline(pipe);
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, slot, ctx.buffer(params), 0);
        if (camera != r::kNoParameterSlot) ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, camera, sun.camera, 0);
        if (records != r::kNoParameterSlot) ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, records, sun.records, 0);
        const MistPush c = push(ctx);
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&c), sizeof c));
        ctx.list.draw(3, 1, 0, 0);
    };
    (void)f.graph.add_pass(std::move(p));
}

rg::PassAttachment into(rg::TextureId t, r::LoadOp load = r::LoadOp::DontCare) {
    rg::PassAttachment a;
    a.texture = t;
    a.load = load;
    a.store = r::StoreOp::Store;
    return a;
}

void MistFeature::record(rn::FeatureFrame& f) {
    over_water_ = Composite{};
    const MistFrame& m = *frame_;
    const bool draw = draws(f);
    const bool reference = f.history && !f.advance_history;
    if (!draw) {
        if (f.history && !reference) marched_ = false;
        return;
    }
    JAGE_PROFILE_ZONE("weather.render.mist", "weather");
    r::Device& dev = f.renderer.device();
    const r::PipelineHandle composite = composite_pipeline(dev, f.samples);
    if (!composite.valid()) return;
    while (names_.size() > 64) names_.pop_front();

    MistParams p{};
    const schema::Vec3& origin = f.renderer.render_origin();
    const rn::Mat4& world = f.camera.world;
    const float eye[3] = {world.m[12] + origin.x, world.m[13] + origin.y, world.m[14] + origin.z};
    const float tan_x = 1.0f / std::max(f.projection.m[0], 1e-4f), tan_y = 1.0f / std::max(f.projection.m[5], 1e-4f);
    const auto axis = [&](int c, float scale, float (&out)[4], float w) {
        const float* v = world.m + c * 4;
        const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]), k = l > 0 ? scale / l : 0.0f;
        set4(out, v[0] * k, v[1] * k, v[2] * k, w);
    };
    set4(p.camera, eye[0], eye[1], eye[2], f.camera.camera.near_plane);
    axis(0, tan_x, p.right, f.camera.camera.far_plane);
    axis(1, tan_y, p.up, static_cast<float>(f.samples));
    axis(2, -1.0f, p.forward, 0);
    set4(p.sun_dir, m.sun_direction[0], m.sun_direction[1], m.sun_direction[2], 0);
    set4(p.sun_irradiance, m.sun_irradiance[0], m.sun_irradiance[1], m.sun_irradiance[2], 0);
    set4(p.ambient_top, m.ambient_top[0], m.ambient_top[1], m.ambient_top[2], 0);
    set4(p.ambient_low, m.ambient_low[0], m.ambient_low[1], m.ambient_low[2], 0);
    set4(p.sky_sun, m.sky_sun[0], m.sky_sun[1], m.sky_sun[2], m.sky_horizon);
    std::copy(std::begin(m.air), std::end(m.air), p.air);
    set4(p.air_heights, m.air_heights[0], m.air_heights[1], 0, 0);
    set4(p.fog_layer, m.fog_layer[0], m.fog_layer[1], 0, 0);
    // the map keeps its texels in the world while the camera moves
    constexpr float edge = static_cast<float>(kMapSize) * kMapTexel;
    const core::Vec3d flat = f.renderer.scene_origin_flat();  // from the frame's coordinates to a Flat world's
    const auto corner = [&](float v, double to_world) {
        constexpr auto texel = static_cast<double>(kMapTexel);
        return static_cast<float>((std::floor((static_cast<double>(v) + to_world) / texel) - static_cast<double>(kMapSize / 2)) * texel - to_world);
    };
    set4(p.map, corner(eye[0], flat.x), corner(eye[2], flat.z), 1.0f / edge, 0);
    set4(p.map_size, static_cast<float>(kMapSize), kMapTexel, m.pace, m.layer_step);
    set4(p.origin, origin.x, origin.y, origin.z, static_cast<float>(flat.y));
    set4(p.shape, m.density, std::max(m.height, 0.5f), m.start, m.gather);
    set4(p.patches, m.patches, std::max(m.patch_size, 1.0f), m.softness, m.strength);
    // a feature moves along the wind: the noise is read at the world less the way the wind has gone
    const auto gone = [&](int side, float pace) { return wrapped((side == 0 ? flat.x : flat.z) - m.wind_path[side] * static_cast<double>(pace)) + static_cast<float>(mixed(m.seed * 2u + static_cast<std::uint32_t>(side)) >> 20u) * 16.0f; };
    set4(p.drift, gone(0, kBankPace), gone(1, kBankPace), gone(0, kDetailPace), gone(1, kDetailPace));
    std::vector<rn::StillWater> waters;
    f.renderer.still_waters(f.world, waters);
    const std::size_t count = std::min(waters.size(), kWaters);
    for (std::size_t i = 0; i < count; ++i) {
        const rn::StillWater& w = waters[i];
        p.water[i] = WaterBox{{w.x, w.z, w.half_x, w.half_z}, {w.axis_x, w.axis_z, w.level, w.everywhere ? 1.0f : 0.0f}};
    }
    std::vector<rn::AirSource> given = m.sources;
    set4(p.sources, static_cast<float>(place_sources(given, eye, m, p.forward, p.source)), 0, 0, 0);
    set4(p.target, static_cast<float>(made_[0]), static_cast<float>(made_[1]), 0, 0);
    set4(p.march, static_cast<float>(m.steps), std::min(kMarchFar, f.camera.camera.far_plane), wrapped(static_cast<double>(kDetailRise) * m.seconds - 1.7 * flat.y), static_cast<float>(count));
    p.noise[0] = dev.bindless_index(banks_);
    p.noise[1] = dev.bindless_index(detail_);
    p.noise[2] = f.renderer.sampler_index(true, true);
    std::memcpy(p.projection, f.projection.m, sizeof p.projection);
    const rn::Mat4 prev = origin.x == 0 && origin.y == 0 && origin.z == 0 ? f.prev_view_projection : f.prev_view_projection * rn::Mat4::translation(0.0f - origin.x, 0.0f - origin.y, 0.0f - origin.z);
    std::memcpy(p.prev_view_projection, prev.m, sizeof p.prev_view_projection);
    p.shafts = f.shafts;
    set4(p.zones, static_cast<float>(m.zone_count), m.zone_fog_base, 0, 0);
    for (std::uint32_t i = 0; i < m.zone_count; ++i) {
        p.zone[i] = m.zones[i];
        std::copy(m.zone_mist[i].begin(), m.zone_mist[i].end(), p.zone_mist[i]);
    }

    const std::uint64_t key = map_key(p, f.renderer.terrain_sample_key());
    Maps& maps = maps_for(key, f.camera.entity, f.frame_index);
    if (!map_texture(maps.map, "weather-mist-map") || !map_texture(maps.body, "weather-mist-body")) return;
    if (m.patch_size >= kBodyTexels * kMapTexel) p.noise[3] = dev.bindless_index(maps.body) + 1u;

    // a haze has no edge a pixel shows: it is read from the volume, and the march is left to a body of fog and to the sources
    const bool haze = m.softness >= 0.5f && volumes_[0].texture.valid(), sources = p.sources[0] > 0;
    const bool apart = haze && sources && volume_texture(volumes_[1], "weather-mist-haze"), march = !haze || sources;
    const std::uint32_t marched = apart ? 2u : 3u;
    if (f.history && !reference) {
        marched_ = march;
        if (!march) {
            frames_ = jitter_frame_ = 0;
            if (width_ != 0 && (width_ != f.width || height_ != f.height)) free_history();
        }
    }

    // the history: the frame camera's alone
    const bool temporal = march && f.history && (!reference || (marched_ && history_[0].valid() && width_ == f.width && height_ == f.height));
    const std::uint32_t w2 = (f.width + kSpan - 1) / kSpan, h2 = (f.height + kSpan - 1) / kSpan;
    bool keep = false;
    if (temporal) {
        keep = frames_ > 0 && width_ == f.width && height_ == f.height && ev_ == m.ev100 && resets_seen_ == resets_ + m.resets && (reference ? f.frame_index == last_frame_ : f.frame_index == last_frame_ + 1u);
        if (width_ != f.width || height_ != f.height) {
            free_history();
            r::TextureDesc hd;
            hd.width = width_ = f.width;
            hd.height = height_ = f.height;
            hd.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
            for (int k = 0; k < 2; ++k) {
                hd.format = r::Format::RGBA16Float;
                hd.name = "weather-mist-history";
                history_[k] = dev.create_texture(hd);
                hd.format = r::Format::RG16Float;
                hd.name = "weather-mist-history-aux";
                aux_[k] = dev.create_texture(hd);
                history_state_[k] = aux_state_[k] = r::ResourceState::Common;
            }
            hd.width = w2;
            hd.height = h2;
            hd.format = r::Format::RGBA16Float;
            hd.name = "weather-mist";
            march_ = dev.create_texture(hd);
            hd.format = r::Format::RG32Float;
            hd.name = "weather-mist-depth";
            march_depth_ = dev.create_texture(hd);
            if (!march_.valid() || !march_depth_.valid() || !history_[0].valid() || !history_[1].valid() || !aux_[0].valid() || !aux_[1].valid()) {
                free_history();
                return;
            }
        }
        if (!keep) frames_ = jitter_frame_ = 0;
        if (!reference) {
            current_ ^= 1u;
            ev_ = m.ev100;
            last_frame_ = f.frame_index;
            resets_seen_ = resets_ + m.resets;
        }
    }
    const std::uint32_t phase = temporal ? jitter_frame_ % (kSpan * kSpan) : 0u;
    const double jitter = static_cast<double>(jitter_frame_ / (kSpan * kSpan)) * 0.6180339887498949;
    // the march's light comes in the sky table's units: `units` to those the history holds, `exposure` from there to the frame's
    const float units = static_cast<float>(std::exp2(static_cast<double>(m.table_ev100) - static_cast<double>(m.ev100)));
    const float exposure = static_cast<float>(std::exp2(static_cast<double>(m.ev100) - rn::kReferenceEv100)) * f.renderer.frame_pre_exposure();
    set4(p.levels, static_cast<float>(f.sun_levels.entry), f.sun_levels.on ? 1.0f : 0.0f, 1.0f / std::max(units * exposure, 1e-20f), 0);
    // an origin move is in the last view projection
    const float way[2] = {wrapped(-m.wind_path[0] * static_cast<double>(kBankPace)), wrapped(-m.wind_path[1] * static_cast<double>(kBankPace))};
    set4(p.history, way[0] - last_drift_[0], 0, way[1] - last_drift_[1], keep ? 1.0f : 0.0f);
    set4(p.frame, static_cast<float>(jitter - std::floor(jitter)), 1.0f / static_cast<float>(kSpan), static_cast<float>(kHistoryFrames / (kSpan * kSpan) - 1), temporal ? 1.0f : 0.0f);
    set4(p.sample, static_cast<float>(kSampleOrder[phase][0]), static_cast<float>(kSampleOrder[phase][1]), 1.0f / static_cast<float>(f.width), 1.0f / static_cast<float>(f.height));
    if (temporal && !reference) {
        last_drift_[0] = way[0];
        last_drift_[1] = way[1];
        ++jitter_frame_;
        frames_ = std::min(frames_ + 1, kHistoryFrames);
    }
    params_ = f.renderer.frame_constants(f.graph, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&p), sizeof p), "weather-mist-params");

    r::Device* devp = &dev;
    const std::uint32_t point = f.renderer.sampler_index(false, false), linear = f.renderer.sampler_index(true, false);
    const std::uint32_t table = f.renderer.texture_index(m.sky_view), sky_view = table != 0 ? dev.bindless_alias(table, r::kBindlessGlobalWindow) : 0u;
    r::TextureDesc td;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    const auto target = [&](std::string_view name, r::Format format, std::uint32_t w, std::uint32_t h) {
        td.name = name; td.format = format; td.width = w; td.height = h;
        return f.graph.create_texture(td);
    };
    const auto state = maps.key == 0 ? r::ResourceState::Common : r::ResourceState::ShaderRead;
    const rg::TextureId map = f.graph.import_texture(maps.map, state, "weather-mist-map");
    if (key != maps.key) {
        // Only a graph that ran can supply another camera or frame.
        maps.body_key = 0;
        const rg::TextureId ground = target("weather-mist-ground", r::Format::RG32Float, kMapSize, kMapSize), pool = target("weather-mist-pool", r::Format::RGBA16Float, kMapSize, kMapSize);
        pass(f, "weather-mist-ground", ground_pipeline_, ground_fs_, {into(ground)}, {}, kMapSize, kMapSize, [block = f.renderer.terrain_sample_buffer()](rg::PassContext&) { MistPush c; c.map = block; return c; });
        pass(f, "weather-mist-pool", pool_pipeline_, pool_fs_, {into(pool)}, {ground}, kMapSize, kMapSize, [devp, ground](rg::PassContext& ctx) { MistPush c; c.map = devp->bindless_index(ctx.texture(ground)); return c; });
        pass(f, "weather-mist-map", map_pipeline_, map_fs_, {into(map)}, {pool}, kMapSize, kMapSize, [devp, pool, linear, &maps, key](rg::PassContext& ctx) {
            maps.key = key;
            MistPush c; c.map = devp->bindless_index(ctx.texture(pool)); c.linear_sampler = linear; return c;
        });
    }
    f.graph.export_resource(map, r::ResourceState::ShaderRead);
    const rg::TextureId body = f.graph.import_texture(maps.body, state, "weather-mist-body");
    if (const std::uint64_t shape = body_key(p, key); p.noise[3] != 0 && shape != maps.body_key) {
        pass(f, "weather-mist-body", body_pipeline_, body_fs_, {into(body)}, {map}, kMapSize, kMapSize, [devp, map, linear, &maps, shape](rg::PassContext& ctx) {
            maps.body_key = shape;
            MistPush c; c.map = devp->bindless_index(ctx.texture(map)); c.linear_sampler = linear; return c;
        });
    }
    f.graph.export_resource(body, r::ResourceState::ShaderRead);

    // the clouds' shadow map, which the camera block names
    const rn::Renderer::CloudShadow* shade = f.renderer.cloud_shadow();
    const rg::TextureId deck = shade != nullptr ? shade->id : rg::TextureId{};
    rg::TextureId clear{};
    const auto fill = [&](Volume& volume, std::string_view name, std::uint32_t media) {
        const rg::TextureId out = f.graph.import_texture(volume.texture, volume.state, name);
        rg::PassDesc v;
        v.name = name;
        v.queue = r::QueueType::Graphics;
        v.reads = {rg::ResourceUse{params_, rg::Access::ShaderRead}, rg::ResourceUse{map, rg::Access::ShaderRead}, rg::ResourceUse{body, rg::Access::ShaderRead}};
        for (const rg::TextureId t : {f.shaft_atlas, f.fog_light_atlas, deck}) if (t.valid()) v.reads.push_back(rg::ResourceUse{t, rg::Access::ShaderRead});
        if (f.sun_levels.on) v.reads.push_back(rg::ResourceUse{f.sun_levels.atlas, rg::Access::ShaderRead});
        v.writes = {rg::ResourceUse{out, rg::Access::ShaderWrite}};
        v.side_effects = true;
        v.execute = [this, devp, out, map, media, linear, sky_view, light = units * exposure, params = params_, sun = f.sun_levels, w = made_[0], h = made_[1]](rg::PassContext& ctx) {
            ctx.list.set_pipeline(volume_pipeline_);
            ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, volume_cs_.slot(), ctx.buffer(params), 0);
            if (const std::uint32_t s = volume_cs_.slot("gCamera"); s != r::kNoParameterSlot) ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, s, sun.camera, 0);
            if (const std::uint32_t s = volume_cs_.slot("gShadows"); s != r::kNoParameterSlot) ctx.list.set_parameter_buffer(r::BindingKind::StorageBuffer, s, sun.records, 0);
            ctx.list.set_parameter_texture(r::BindingKind::StorageTexture, volume_cs_.slot("gMistOut"), ctx.texture(out), r::TextureRange{});
            MistPush c;
            c.map = devp->bindless_index(ctx.texture(map)); c.linear_sampler = linear; c.sky_view = sky_view; c.exposure = light; c.media = media;
            ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&c), sizeof c));
            ctx.list.dispatch((w + kGroup - 1) / kGroup, (h + kGroup - 1) / kGroup, 1);
        };
        (void)f.graph.add_pass(std::move(v));
        f.graph.export_resource(out, r::ResourceState::ShaderRead);
        volume.state = r::ResourceState::ShaderRead;
        return out;
    };
    if (volumes_[0].texture.valid() && (haze || f.blended_reads != nullptr)) {
        const rg::TextureId all = fill(volumes_[0], "weather-mist-volume", 3);
        if (f.blended_reads != nullptr) f.blended_reads->push_back(rg::ResourceUse{all, rg::Access::ShaderRead});
        if (apart) clear = fill(volumes_[1], "weather-mist-haze", 1);
        else if (!march) clear = all;
    }

    const rg::TextureId scene = f.linear_depth;
    const r::PipelineHandle over = f.water_depth.valid() ? over_water_pipeline(f.renderer, f.water_targets) : r::PipelineHandle{};
    const rg::TextureId water = over.valid() ? f.water_depth : rg::TextureId{};
    const auto with_water = [devp, water](rg::PassContext& ctx, MistPush c) { if (water.valid()) { c.water = devp->bindless_index(ctx.texture(water)); c.water_side = 1; } return c; };
    rg::TextureId mist{}, depth{};
    if (march) {
        if (temporal) {
            mist = f.graph.import_texture(march_, march_state_, "weather-mist");
            depth = f.graph.import_texture(march_depth_, march_state_, "weather-mist-depth");
            march_state_ = r::ResourceState::ShaderRead;
            f.graph.export_resource(mist, march_state_);
            f.graph.export_resource(depth, march_state_);
        } else {
            mist = target("weather-mist", r::Format::RGBA16Float, w2, h2);
            depth = target("weather-mist-depth", r::Format::RG32Float, w2, h2);
        }
        pass(f, "weather-mist-march", march_pipeline_, march_fs_, {into(mist), into(depth)}, {scene, map, body, water, f.shaft_atlas, f.fog_light_atlas, deck}, w2, h2, [devp, scene, map, point, linear, sky_view, units, marched, with_water](rg::PassContext& ctx) {
            MistPush c;
            c.depth = devp->bindless_index(ctx.texture(scene)); c.map = devp->bindless_index(ctx.texture(map));
            c.sampler = point; c.linear_sampler = linear; c.sky_view = sky_view; c.exposure = units; c.media = marched;
            return with_water(ctx, c);
        }, f.sun_levels);
    }
    rg::TextureId now = mist;
    if (temporal) {
        const std::uint32_t last = reference ? current_ : current_ ^ 1u, own = last ^ 1u;
        const rg::TextureId then = f.graph.import_texture(history_[last], history_state_[last], "weather-mist-history-then"), then_aux = f.graph.import_texture(aux_[last], aux_state_[last], "weather-mist-aux-then");
        now = reference ? target("weather-mist-reference", r::Format::RGBA16Float, f.width, f.height) : f.graph.import_texture(history_[own], history_state_[own], "weather-mist-history-now");
        const rg::TextureId now_aux = reference ? target("weather-mist-reference-aux", r::Format::RG16Float, f.width, f.height) : f.graph.import_texture(aux_[own], aux_state_[own], "weather-mist-aux-now");
        pass(f, "weather-mist-history", history_pipeline_, history_fs_, {into(now), into(now_aux)}, {scene, mist, depth, then, then_aux, water}, f.width, f.height, [devp, scene, mist, depth, then, then_aux, point, linear, with_water](rg::PassContext& ctx) {
            MistPush c;
            c.depth = devp->bindless_index(ctx.texture(scene)); c.mist = devp->bindless_index(ctx.texture(mist)); c.mist_depth = devp->bindless_index(ctx.texture(depth));
            c.history = devp->bindless_index(ctx.texture(then)); c.history_aux = devp->bindless_index(ctx.texture(then_aux)); c.sampler = point; c.linear_sampler = linear;
            return with_water(ctx, c);
        });
        f.graph.export_resource(then, r::ResourceState::ShaderRead); history_state_[last] = r::ResourceState::ShaderRead;
        f.graph.export_resource(then_aux, r::ResourceState::ShaderRead); aux_state_[last] = r::ResourceState::ShaderRead;
        if (!reference) {
            f.graph.export_resource(now, r::ResourceState::ShaderRead); history_state_[own] = r::ResourceState::ShaderRead;
            f.graph.export_resource(now_aux, r::ResourceState::ShaderRead); aux_state_[own] = r::ResourceState::ShaderRead;
        }
    }
    // what both composites read: the march's picture, the haze's volume or the two
    const auto pictured = [devp, now, depth, clear, point, linear, exposure](rg::PassContext& ctx, MistPush c) {
        if (now.valid()) { c.mist = devp->bindless_index(ctx.texture(now)); c.mist_depth = devp->bindless_index(ctx.texture(depth)); c.media = 1; }
        if (clear.valid()) c.volume = devp->bindless_index(ctx.texture(clear)) + 1u;
        c.sampler = point; c.linear_sampler = linear; c.exposure = exposure;
        return c;
    };
    pass(f, "weather-mist-composite", composite, composite_fs_, {into(f.color, r::LoadOp::Load)}, {scene, now, depth, clear, water}, f.width, f.height, [devp, scene, pictured, with_water](rg::PassContext& ctx) {
        MistPush c;
        c.depth = devp->bindless_index(ctx.texture(scene));
        return with_water(ctx, pictured(ctx, c));
    });
    if (water.valid()) over_water_ = Composite{&f.graph, f.graph.declaration(), over, now, depth, water, clear, point, linear, exposure};
}

rn::PassDraw MistFeature::record_over_water(rn::FeatureFrame& f) {
    const Composite c = std::exchange(over_water_, Composite{});
    if (c.graph != &f.graph || c.declaration != f.graph.declaration() || !c.over_water.valid() || !f.scene_depth.valid()) return {};
    rn::PassDraw d;
    // the camera depth texture: forward-transparent renders into the frame's linear depth in a temporal frame
    const rg::TextureId scene = f.scene_depth;
    for (const rg::TextureId t : {scene, c.mist, c.depth, c.water, c.volume}) if (t.valid()) d.reads.push_back(rg::ResourceUse{t, rg::Access::ShaderRead});
    d.reads.push_back(rg::ResourceUse{params_, rg::Access::ShaderRead});
    d.draw = [dev = &f.renderer.device(), c, scene, params = params_, slot = over_water_fs_.slot()](rg::PassContext& ctx) {
        ctx.list.set_pipeline(c.over_water);
        ctx.list.set_parameter_buffer(r::BindingKind::ConstantBuffer, slot, ctx.buffer(params), 0);
        MistPush p;
        p.depth = dev->bindless_index(ctx.texture(scene));
        if (c.mist.valid()) { p.mist = dev->bindless_index(ctx.texture(c.mist)); p.mist_depth = dev->bindless_index(ctx.texture(c.depth)); p.media = 1; }
        if (c.volume.valid()) p.volume = dev->bindless_index(ctx.texture(c.volume)) + 1u;
        p.sampler = c.point; p.linear_sampler = c.linear; p.exposure = c.exposure; p.water = dev->bindless_index(ctx.texture(c.water)); p.water_side = 2;
        ctx.list.push_constants(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&p), sizeof p));
        ctx.list.draw(3, 1, 0, 0);
    };
    return d;
}

}  // namespace

std::unique_ptr<MistDraw> make_mist_feature(std::shared_ptr<MistFrame> frame) { return std::make_unique<MistFeature>(std::move(frame)); }

std::vector<shaders::CompileRequest> mist_stages(r::Device& device) {
    std::vector<shaders::CompileRequest> out;
    if (device.capabilities().binding == r::BindingModel::TextureSlots) return out;
    for (const std::string_view entry : kStages) out.push_back(request(device, entry));
    if (volume_capable(device)) out.push_back(request(device, kVolumeKernel));
    return out;
}

}  // namespace jage::weather::detail
